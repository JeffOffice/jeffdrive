# Builds JeffDrive-<version>-Setup.exe from a finished build folder, with Inno Setup (modeled on JeffOffice's build-installer.ps1).
#   packaging\windows\build-installer.ps1 -Build build -Out dist [-QtDir <Qt's mingw_64 folder>] [-Iscc <ISCC.exe>] [-SignCommand <command>]
# Run from the repository's top folder, with the compiler's bin folder on the PATH (objdump, and the runtime DLLs windeployqt copies). Qt is the
# folder -QtDir or JD_QT_DIR names, and it must be the version in packaging/windows/qt-version.txt (JeffDrive's own Qt, not JeffOffice's); there is no
# other place it is looked for. It
#  1. reads the version from CMakeLists.txt (the rule of packaging/version.sh: the project() line),
#  2. stages <Out>\stage: the program, what windeployqt adds (Qt's DLLs and plugins, the compiler's runtime DLLs), the icon, both license
#     files, and the license texts the About page's manifest names for Windows (resources/licenses/manifest.json),
#  3. checks that every DLL the staged files import is in the stage or is the system's own (so nothing is missing on a clean computer,
#     and no OpenSSL is needed: Windows builds use Schannel),
#  4. makes the license page, and runs ISCC. Output: <Out>\JeffDrive-<version>-Setup.exe. Nothing is signed (see SIGNING below).
param(
  [Parameter(Mandatory)][string]$Build,
  [Parameter(Mandatory)][string]$Out,
  [string]$QtDir = $env:JD_QT_DIR,
  [string]$Iscc,
  [string]$SignCommand
)
$ErrorActionPreference = 'Stop'
$root = (Get-Location).Path
if (-not (Test-Path (Join-Path $root 'CMakeLists.txt')) -or -not (Test-Path (Join-Path $root 'packaging/windows/jeffdrive.iss'))) { throw 'run this from the repository top folder' }

# 1. the version
$m = [regex]::Match((Get-Content -Raw (Join-Path $root 'CMakeLists.txt')), '(?m)^project\(JeffDrive VERSION ([0-9][0-9.]*)')
if (-not $m.Success) { throw 'no project(JeffDrive VERSION ...) in CMakeLists.txt' }
$version = $m.Groups[1].Value

# Qt: JeffDrive's own, at the version the project expects. No fallback to any other Qt on the machine.
$qtVersion = (Get-Content -Raw (Join-Path $root 'packaging/windows/qt-version.txt')).Trim()
if (-not $QtDir) { throw "Qt $qtVersion is not given: pass -QtDir or set JD_QT_DIR to its mingw_64 folder" }
$windeployqt = Join-Path $QtDir 'bin\windeployqt.exe'
$qtCore = Join-Path $QtDir 'bin\Qt6Core.dll'
if (-not (Test-Path $windeployqt) -or -not (Test-Path $qtCore)) { throw "Qt $qtVersion was not found at $QtDir (no windeployqt.exe or Qt6Core.dll in its bin folder)" }
$qtFound = [version](Get-Item $qtCore).VersionInfo.FileVersion
if ($qtFound.Major -ne ([version]$qtVersion).Major -or $qtFound.Minor -ne ([version]$qtVersion).Minor -or $qtFound.Build -ne ([version]$qtVersion).Build) { throw "$QtDir is Qt $qtFound, not Qt $qtVersion" }

$exe = Join-Path $Build 'jeffdrive.exe'
if (-not (Test-Path $exe)) { throw "$exe was not built" }
$Out = [System.IO.Path]::GetFullPath($Out)
$stage = Join-Path $Out 'stage'
$work = Join-Path $Out 'work'
foreach ($d in $stage, $work) { if (Test-Path $d) { Remove-Item -Recurse -Force $d }; New-Item -ItemType Directory -Force $d | Out-Null }
$setup = Join-Path $Out "JeffDrive-$version-Setup.exe"
if (Test-Path $setup) { Remove-Item -Force $setup }

# 2. the files. windeployqt copies the Qt DLLs the program uses, the plugins they need (platforms, styles, tls, imageformats, ...), and
# the compiler's runtime DLLs (libgcc, libstdc++, libwinpthread) beside the program.
Copy-Item $exe $stage
& $windeployqt --release --no-translations --no-system-d3d-compiler --no-opengl-sw (Join-Path $stage 'jeffdrive.exe')
if ($LASTEXITCODE -ne 0) { throw "windeployqt failed ($LASTEXITCODE)" }
# Only the DLLs of packaging/windows/allowed-dlls.txt stay: the plugins windeployqt added beyond the list are taken out (and an empty folder with
# them), and a missing one, or a DLL outside the list that is not in a plugin folder, stops the build.
$allowed = @(Get-Content (Join-Path $root 'packaging/windows/allowed-dlls.txt') | ForEach-Object { $_.Trim() } | Where-Object { $_ -and -not $_.StartsWith('#') })
$stageFull = (Resolve-Path $stage).Path.TrimEnd('\') + '\'
foreach ($f in Get-ChildItem $stage -Recurse -File -Filter *.dll) {
  $rel = $f.FullName.Substring($stageFull.Length)
  if ($allowed -contains $rel) { continue }   # (-contains ignores case)
  if ($rel -notlike '*\*') { throw "$rel is a DLL that packaging/windows/allowed-dlls.txt does not list" }
  Remove-Item -Force $f.FullName
}
foreach ($d in Get-ChildItem $stage -Directory) { if (-not (Get-ChildItem $d.FullName -Recurse -File)) { Remove-Item -Recurse -Force $d.FullName } }
foreach ($a in $allowed) { if (-not (Test-Path (Join-Path $stage $a))) { throw "$a (packaging/windows/allowed-dlls.txt) is not in the package" } }
Copy-Item (Join-Path $root 'resources/app.ico') (Join-Path $stage 'jeffdrive.ico')
Copy-Item (Join-Path $root 'LICENSE'), (Join-Path $root 'ADDITIONAL-TERMS.md') $stage
# The texts of the About page's manifest, for the components that are in a Windows package (a component with a "platforms" list that
# leaves Windows out is not): "A+B" is two files. The manifest goes with them.
$lic = Join-Path $stage 'licenses'
New-Item -ItemType Directory -Force $lic | Out-Null
$manifestFile = Join-Path $root 'resources/licenses/manifest.json'
$manifest = Get-Content -Raw $manifestFile | ConvertFrom-Json
$texts = @()
foreach ($c in $manifest.components) {
  if ($c.platforms -and ($c.platforms -notcontains 'windows')) { continue }
  foreach ($t in ($c.text -split '\+')) { if ($t -notin 'LICENSE', 'ADDITIONAL-TERMS.md') { $texts += $t } }
}
foreach ($t in ($texts | Sort-Object -Unique)) { Copy-Item (Join-Path $root "resources/licenses/$t") $lic }
Copy-Item $manifestFile $lic

# 3. every import is in the stage or the system's. (The system's: a DLL that is in System32 and is not one of the stage's own names.)
$names = @{}
Get-ChildItem $stage -Recurse -Filter *.dll | ForEach-Object { $names[$_.Name.ToLower()] = $true }
$sys = Join-Path $env:SystemRoot 'System32'
$bad = @()
$imports = @{}
foreach ($f in @(Get-Item (Join-Path $stage 'jeffdrive.exe')) + @(Get-ChildItem $stage -Recurse -Filter *.dll)) {
  foreach ($line in (objdump -p $f.FullName | Select-String '^\s*DLL Name:\s*(\S+)')) {
    $n = $line.Matches[0].Groups[1].Value.ToLower()
    $imports[$n] = $true
    if ($names.ContainsKey($n)) { continue }
    if ($n -like 'api-ms-win-*' -or $n -like 'ext-ms-win-*') { continue }   # (the system's own contract names)
    if (Test-Path (Join-Path $sys $n)) { continue }
    $bad += "$($f.Name) imports $n"
  }
}
if ($bad.Count) { throw ("DLLs that are neither in the package nor the system's:`n" + ($bad -join "`n")) }
if ($imports.Keys | Where-Object { $_ -like 'libssl*' -or $_ -like 'libcrypto*' -or $_ -like 'ssleay*' -or $_ -like 'libeay*' }) { throw 'the program imports OpenSSL: Windows builds use Schannel' }

# 4. the license page, and the installer
python tools/reflow_license.py --rtf LICENSE (Join-Path $work 'license.rtf') --append ADDITIONAL-TERMS.md
if ($LASTEXITCODE -ne 0) { throw 'reflowing the license failed' }
if (-not $Iscc) { $Iscc = if ($env:JD_ISCC) { $env:JD_ISCC } else { (Get-Command ISCC.exe -ErrorAction SilentlyContinue).Source } }
if (-not $Iscc -or -not (Test-Path $Iscc)) { throw "Inno Setup's ISCC.exe was not found (give -Iscc, set JD_ISCC, or put it on the PATH)" }
Write-Host "ISCC: $Iscc"
$defs = @("/Q", "/DVERSION=$version", "/DSTAGE_FILES=$stage", "/DLICENSE_RTF=$(Join-Path $work 'license.rtf')", "/DOUT=$Out")
# ---- SIGNING (job 11 of installer-plan.md): the one place. -SignCommand is a command that signs the file Inno gives it ($f; no spaces in
# its paths): Inno runs it on the uninstaller it builds in and on the installer. Without it nothing is signed (the programs inside, which
# job 11 signs before this script runs, are not signed here either).
if ($SignCommand) { $defs += '/DSIGN_UNINSTALLER'; $defs += "/Sjeffdrive=$SignCommand" }
& $Iscc @defs (Join-Path $root 'packaging/windows/jeffdrive.iss')
if ($LASTEXITCODE -ne 0) { throw "ISCC failed ($LASTEXITCODE)" }
if (-not (Test-Path $setup)) { throw "$setup was not made" }
$mb = [math]::Round((Get-Item $setup).Length / 1MB, 1)
Write-Host "installer: $setup ($mb MB), stage: $((Get-ChildItem $stage -Recurse -File | Measure-Object Length -Sum).Sum / 1MB -as [int]) MB in $((Get-ChildItem $stage -Recurse -File).Count) files"

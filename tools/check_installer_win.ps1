# Checks the finished Windows installer by really installing it, per user, into a folder of its own, starting the installed program, and
# uninstalling it. Prints one line, "installer-win: OK ..." or "installer-win: FAILED; what is wrong" (exit status 1 when wrong).
#   tools\check_installer_win.ps1 -Dist <build-installer.ps1's -Out folder> -Work <a folder named jd-..., which this script empties> [-QtDir <JeffDrive's Qt, mingw_64 folder>] [-Iscc <ISCC.exe>] [-Program <the built jeffdrive.exe>]
# Run from the repository's top folder. What it does, and never does:
#  - It REFUSES to start when this user already has a JeffDrive: an install (its uninstall entry JeffDrive_is1), a Run value named JeffDrive,
#    a Start menu or desktop shortcut of that name, or a running one of THIS account (its single-instance pipe, named from the home folder as app/singleinstance.cpp does; another
#    account's JeffDrive on the same computer does not stop the check). The installer's own uninstaller removes the
#    Run value named JeffDrive, so a real one would be lost.
#  - Install flags: /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP- /NOICONS /DIR=<Work>\app /LOG=<Work>\setup.log. /NOICONS leaves the Start menu
#    entry out and the desktop shortcut is a task that is not ticked, so the person's own Start menu and desktop are not touched. Uninstall:
#    unins000.exe /VERYSILENT /SUPPRESSMSGBOXES /NORESTART.
#  - The installed program runs offscreen with JP_SETTINGS_FOLDER (settings and data in <Work>\settings, never the person's registry
#    key or saved passwords), JD_DEMO_STATE (the real drive is not started: no network, no password store) and JD_QUIT_AFTER_MS. It is never
#    asked to turn on its start at sign-in (JD_SET_AUTOSTART). Its own Run value is proved by a second installer, built from the same files with a
#    test value name (JeffDrive-test-<random>) in place of JeffDrive; only that name and its off-switch entry are ever written, and removed again.
param(
  [Parameter(Mandatory)][string]$Dist,
  [Parameter(Mandatory)][string]$Work,
  [string]$QtDir = $env:JD_QT_DIR,
  [string]$Iscc,
  [string]$Program
)
$ErrorActionPreference = 'Stop'
$root = (Get-Location).Path
$bad = New-Object System.Collections.Generic.List[string]
$script:refused = $null
$script:okText = ''
function Fail([string]$m) { $bad.Add($m) }
$runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$approvedKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run'
$uninstKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\JeffDrive_is1'
$settingsKey = 'HKCU:\Software\JeffOffice\JeffDrive'
$settingsReg = 'HKCU\Software\JeffOffice\JeffDrive'
# The Qt the program is built with, in one place: packaging/windows/qt-version.txt (build-installer.ps1 and the workflow read it too).
$qtVersion = [version]((Get-Content -Raw (Join-Path (Get-Location).Path 'packaging/windows/qt-version.txt')).Trim())
# Every DLL the package may hold: the list build-installer.ps1 takes its files by.
$allowedDlls = @(Get-Content (Join-Path (Get-Location).Path 'packaging/windows/allowed-dlls.txt') | ForEach-Object { $_.Trim() } | Where-Object { $_ -and -not $_.StartsWith('#') })
function HasValue([string]$key, [string]$name) { (Test-Path $key) -and ((Get-Item $key).GetValueNames() -contains $name) }
# This account's single-instance pipe: "jeffdrive-" and the first 12 hex digits of the SHA-256 of the home folder as Qt writes it (QDir::homePath(): the
# profile folder with forward slashes), as in SingleInstance::defaultKey().
function OwnPipeName {
  $h = if ($env:USERPROFILE) { $env:USERPROFILE } else { [Environment]::GetFolderPath('UserProfile') }
  $h = $h.Replace('\', '/'); if ($h.Length -gt 3) { $h = $h.TrimEnd('/') }
  $sha = [System.Security.Cryptography.SHA256]::Create()
  'jeffdrive-' + ([BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($h))).Replace('-', '').ToLower().Substring(0, 12))
}
function PipeNames { $own = OwnPipeName; try { [System.IO.Directory]::GetFiles('\\.\pipe\') | Where-Object { (Split-Path -Leaf $_) -eq $own } } catch { @() } }
# A special folder or variable can be empty (a service account's profile may have no Desktop): then there is no path, and nothing to look at.
function InFolder([string]$folder, [string]$rest) { if ($folder) { Join-Path $folder $rest } else { '' } }
function Has([string]$path) { [bool]$path -and (Test-Path -LiteralPath $path) }
# The registry key as `reg export` writes it (its SHA-256, so that any change at all shows), or 'absent'.
function RegExport([string]$key, [string]$file) {
  if (Test-Path $file) { Remove-Item -Force $file }
  & reg.exe export $key $file /y *> $null
  if ($LASTEXITCODE -ne 0 -or -not (Test-Path $file)) { return 'absent' }
  $h = (Get-FileHash -Algorithm SHA256 $file).Hash; Remove-Item -Force $file; $h
}
function KeyDump([string]$key) {
  if (-not (Test-Path $key)) { return 'absent' }
  $k = Get-Item $key
  (($k.GetValueNames() | Sort-Object | ForEach-Object { "$_=" + [string]::Join(',', @($k.GetValue($_))) }) -join '|') + '#' + ((Get-ChildItem $key -Recurse -ErrorAction SilentlyContinue | Measure-Object).Count)
}
function Sha([string]$p) { if (Test-Path $p) { (Get-FileHash -Algorithm SHA256 $p).Hash } else { 'missing' } }


# A folder this script may empty: its own name starts with "jd-" and it is not at the top of a drive.
function SafeWork([string]$path) { (Split-Path -Leaf $path) -like 'jd-*' -and (Split-Path -Parent $path).Length -gt 3 }

# What an earlier run of this check may have left behind when it was stopped half way (the workflow is cancelled by a newer push): an install under
# $Work (it is uninstalled with its own uninstaller), and the test values JeffDrive-test-<32 hex> in the Run list. Nothing else is touched.
function CleanOwn {
  $loc = $null
  if (Test-Path $uninstKey) { $u = Get-ItemProperty $uninstKey; $loc = if ($u.InstallLocation) { $u.InstallLocation } else { $u.'Inno Setup: App Path' } }
  if ($loc -and $loc.TrimEnd('\').StartsWith($script:WorkFull.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) {
    $un = Join-Path $loc 'unins000.exe'
    if (Test-Path $un) {
      $p = Start-Process -FilePath $un -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART') -PassThru
      $p.WaitForExit(120000) | Out-Null
      for ($i = 0; $i -lt 150 -and (Test-Path $uninstKey); $i++) { Start-Sleep -Milliseconds 400 }
    }
  }
  foreach ($k in $runKey, $approvedKey) {
    if (Test-Path $k) { foreach ($n in (Get-Item $k).GetValueNames()) { if ($n -match '^JeffDrive-test-[0-9a-f]{32}(-other)?$') { Remove-ItemProperty -Path $k -Name $n } } }
  }
}

function Main {
# the version, by packaging/version.sh's rule
$m = [regex]::Match((Get-Content -Raw (Join-Path $root 'CMakeLists.txt')), '(?m)^project\(JeffDrive VERSION ([0-9][0-9.]*)')
if (-not $m.Success) { Fail 'no project(JeffDrive VERSION ...) in CMakeLists.txt'; return }
$version = $m.Groups[1].Value
$Dist = [System.IO.Path]::GetFullPath($Dist)
$Work = [System.IO.Path]::GetFullPath($Work)
$stage = Join-Path $Dist 'stage'
$setup = Join-Path $Dist "JeffDrive-$version-Setup.exe"
if (-not (Test-Path $setup)) { Fail "$setup was not made"; return }
$others = @(Get-ChildItem $Dist -Filter '*Setup*.exe' | Where-Object { $_.Name -ne "JeffDrive-$version-Setup.exe" })
if ($others.Count) { Fail "other installer files: $($others.Name -join ', ')" }

# nothing of the person's own may be there (see the top)
$startLnk = InFolder $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\JeffDrive.lnk'
$deskLnk = InFolder ([Environment]::GetFolderPath('Desktop')) 'JeffDrive.lnk'
$refuse = @()
if (Test-Path $uninstKey) { $refuse += 'an installed JeffDrive (uninstall entry JeffDrive_is1)' }
if (HasValue $runKey 'JeffDrive') { $refuse += 'a Run value named JeffDrive' }
if (HasValue $approvedKey 'JeffDrive') { $refuse += 'a StartupApproved value named JeffDrive' }
if (Has $startLnk) { $refuse += 'a Start menu shortcut JeffDrive' }
if (Has $deskLnk) { $refuse += 'a desktop shortcut JeffDrive' }
if (PipeNames) { $refuse += 'a running JeffDrive' }
if ($refuse.Count) { $script:refused = 'this user already has ' + ($refuse -join ', ') + ': nothing was run'; return }

if (Test-Path $Work) { Remove-Item -Recurse -Force $Work }
New-Item -ItemType Directory -Force $Work | Out-Null
$app = Join-Path $Work 'app'
$settingsBefore = KeyDump $settingsKey
$settingsExport = Join-Path $Work 'settings-key.reg'
$settingsRegBefore = RegExport $settingsReg $settingsExport
$runBefore = KeyDump $runKey
$sw = [Diagnostics.Stopwatch]::StartNew()

# ---- install
$p = Start-Process -FilePath $setup -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-', '/NOICONS', "/DIR=`"$app`"", "/LOG=`"$Work\setup.log`"") -PassThru
if (-not $p.WaitForExit(180000)) { $p.Kill(); Fail 'setup did not finish in 3 minutes' } elseif ($p.ExitCode -ne 0) { Fail "setup exited with $($p.ExitCode)" }

# ---- what was installed
foreach ($f in 'jeffdrive.exe', 'jeffdrive.ico', 'unins000.exe', 'Qt6Core.dll', 'Qt6Gui.dll', 'Qt6Widgets.dll', 'Qt6Network.dll', 'Qt6Svg.dll', 'Qt6PrintSupport.dll', 'libgcc_s_seh-1.dll', 'libstdc++-6.dll', 'libwinpthread-1.dll', 'platforms\qwindows.dll', 'styles\qmodernwindowsstyle.dll', 'tls\qschannelbackend.dll') {
  if (-not (Test-Path (Join-Path $app $f))) { Fail "$f is not installed" }
}
# JeffDrive's own Qt, at the version the project expects (not JeffOffice's)
$coreV = [version](Get-Item (Join-Path $app 'Qt6Core.dll')).VersionInfo.FileVersion
if ($coreV.Major -ne $qtVersion.Major -or $coreV.Minor -ne $qtVersion.Minor -or $coreV.Build -ne $qtVersion.Build) { Fail "the installed Qt6Core.dll is version $coreV, not $qtVersion" }
# no DLL, plugin or other, that is not on the list (qtiff, qwebp, qoffscreen, qminimal, qdirect2d, ...), and none of the list missing
$appFull = (Resolve-Path $app).Path.TrimEnd('\') + '\'
foreach ($d in Get-ChildItem $app -Recurse -File -Include *.dll, *.so, *.pyd) {
  $rel = $d.FullName.Substring($appFull.Length)
  if ($allowedDlls -notcontains $rel) { Fail "$rel is installed but is not on packaging/windows/allowed-dlls.txt" }
}
foreach ($a in $allowedDlls) { if (-not (Test-Path (Join-Path $app $a))) { Fail "$a (allowed-dlls.txt) is not installed" } }
if (Get-ChildItem $app -Recurse -Include 'libssl*\', 'libcrypto*' -ErrorAction SilentlyContinue) { Fail 'an OpenSSL library is installed' }
foreach ($f in 'LICENSE', 'ADDITIONAL-TERMS.md') { if ((Sha (Join-Path $app $f)) -ne (Sha (Join-Path $root $f))) { Fail "$f differs from the repository's or is missing" } }
$manifestFile = Join-Path $root 'resources/licenses/manifest.json'
if ((Sha (Join-Path $app 'licenses\manifest.json')) -ne (Sha $manifestFile)) { Fail 'licenses\manifest.json differs or is missing' }
$expect = @{}
foreach ($c in (Get-Content -Raw $manifestFile | ConvertFrom-Json).components) {
  if ($c.platforms -and ($c.platforms -notcontains 'windows')) { continue }
  foreach ($t in ($c.text -split '\+')) { if ($t -notin 'LICENSE', 'ADDITIONAL-TERMS.md') { $expect[$t] = $true } }
}
foreach ($t in $expect.Keys) {
  $want = Sha (Join-Path $root "resources/licenses/$t")
  if ($want -eq 'missing' -or (Sha (Join-Path $app "licenses\$t")) -ne $want) { Fail "license text $t differs or is missing" }
}
# Every installed DLL is covered by a manifest part that ships on Windows (packaging/windows/dll-owners.txt says which part covers which file), and that
# part's texts are installed: a new DLL with no part, or a part left out of the Windows list, fails here (the Debian check does the same for its libraries).
$onWindows = @{}
foreach ($c in (Get-Content -Raw $manifestFile | ConvertFrom-Json).components) { if (-not ($c.platforms -and ($c.platforms -notcontains 'windows'))) { $onWindows[$c.id] = $c } }
$dllOwners = @(Get-Content (Join-Path $root 'packaging/windows/dll-owners.txt') | ForEach-Object { $_.Trim() } | Where-Object { $_ -and -not $_.StartsWith('#') })
$nOwned = 0
foreach ($d in Get-ChildItem $app -Recurse -File -Filter *.dll) {
  $rel = $d.FullName.Substring($appFull.Length)
  $owner = $null
  foreach ($line in $dllOwners) { $pat, $id = $line -split '\|', 2; if ($rel -like $pat) { $owner = $id; break } }
  if (-not $owner) { Fail "$rel is installed but packaging/windows/dll-owners.txt names no manifest part for it"; continue }
  if (-not $onWindows.ContainsKey($owner)) { Fail "$rel is covered by '$owner', which is not a part of the manifest that ships on Windows"; continue }
  $nOwned++
  foreach ($t in ($onWindows[$owner].text -split '\+')) {
    if ($t -in 'LICENSE', 'ADDITIONAL-TERMS.md') { continue }
    if (-not (Test-Path (Join-Path $app "licenses\$t"))) { Fail "$rel is covered by '$owner' but licenses\$t is not installed" }
  }
}
if ($nOwned -lt $allowedDlls.Count) { Fail "only $nOwned of the $($allowedDlls.Count) DLLs on allowed-dlls.txt were found covered by a manifest part" }
if ($expect.Count -lt 1) { Fail 'no license texts in the manifest' }
# the owner-approved Qt notice (the same text and hash the Debian package check requires)
if ((Sha (Join-Path $app 'licenses\QT-NOTICE.txt')) -ne '649181886ACE8DAD211ACB839F243F60FE9E89D60378D39BC6FFD8AD1667B54B') { Fail 'licenses\QT-NOTICE.txt is not the approved text' }
if (-not $expect.ContainsKey('QT-NOTICE.txt')) { Fail 'the manifest does not name QT-NOTICE.txt' }
foreach ($f in Get-ChildItem (Join-Path $app 'licenses') -File) { if ($f.Name -ne 'manifest.json' -and -not $expect.ContainsKey($f.Name)) { Fail "licenses\$($f.Name) is named by no manifest component" } }
if ($Program -and (Sha (Join-Path $app 'jeffdrive.exe')) -ne (Sha $Program)) { Fail 'the installed program is not the built one' }
# the uninstall entry: per user, named, versioned
if (-not (Test-Path $uninstKey)) { Fail 'no uninstall entry under HKCU' } else {
  $u = Get-ItemProperty $uninstKey
  if ($u.DisplayName -ne 'JeffDrive') { Fail "DisplayName is '$($u.DisplayName)'" }
  if ($u.DisplayVersion -ne $version) { Fail "DisplayVersion is '$($u.DisplayVersion)', not $version" }
  if ($u.Publisher -ne 'JeffOffice LLC') { Fail "Publisher is '$($u.Publisher)'" }
}
# no shortcut was made in the person's Start menu or on the desktop, and nothing starts at sign-in
if (Has $startLnk) { Fail 'a Start menu shortcut was made despite /NOICONS'; Remove-Item -Force $startLnk }
if (Has $deskLnk) { Fail 'a desktop shortcut was made'; Remove-Item -Force $deskLnk }
if (HasValue $runKey 'JeffDrive') { Fail 'setup made a Run value'; Remove-ItemProperty -Path $runKey -Name 'JeffDrive' }

# the silent install did not start the program (the "Start JeffDrive now" box is skipped when silent): no jeffdrive.exe of the test folder, and no pipe
Start-Sleep -Seconds 3
if (Get-Process -Name jeffdrive -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path.StartsWith($appFull, [StringComparison]::OrdinalIgnoreCase) }) { Fail 'a silent install started the program' }
if (PipeNames) { Fail 'a JeffDrive is running right after the silent install' }

# ---- the installed program starts and ends cleanly (only the redirected settings, and only the demo state)
$exe = Join-Path $app 'jeffdrive.exe'
$run = Join-Path $Work 'run'
New-Item -ItemType Directory -Force $run, (Join-Path $Work 'settings') | Out-Null
$env:JP_SETTINGS_FOLDER = Join-Path $Work 'settings'
$env:JD_DEMO_STATE = 'uptodate'
$env:JD_QUIT_AFTER_MS = '8000'
$env:QT_QPA_PLATFORM = 'offscreen'
Remove-Item Env:JD_SET_AUTOSTART -ErrorAction SilentlyContinue
# The package carries only the platform plugin people use (windows). The check runs without a screen, on Qt's offscreen one, which it puts beside
# the installed one for the run and takes out again before it uninstalls (the uninstaller leaves a file it did not install).
$offscreen = Join-Path $app 'platforms\qoffscreen.dll'
$qtOffscreen = if ($QtDir) { Join-Path $QtDir 'plugins\platforms\qoffscreen.dll' } else { '' }
if (-not $QtDir) { Fail 'Qt is not given: pass -QtDir or set JD_QT_DIR (JeffDrive''s own Qt, mingw_64 folder)' }
elseif (-not (Test-Path $qtOffscreen)) { Fail "Qt's offscreen platform plugin was not found at $qtOffscreen" } else { Copy-Item $qtOffscreen $offscreen }
$first = Start-Process -FilePath $exe -WorkingDirectory $run -PassThru -RedirectStandardOutput (Join-Path $run 'out1.log') -RedirectStandardError (Join-Path $run 'err1.log')
$seen = $false
for ($i = 0; $i -lt 100 -and -not $seen -and -not $first.HasExited; $i++) { if (PipeNames) { $seen = $true } else { Start-Sleep -Milliseconds 200 } }
if (-not $seen) { Fail 'the single-instance pipe never appeared' } else {
  # a second copy hands over to the first and ends at once, with 0
  $second = Start-Process -FilePath $exe -WorkingDirectory $run -PassThru -RedirectStandardOutput (Join-Path $run 'out2.log') -RedirectStandardError (Join-Path $run 'err2.log')
  if (-not $second.WaitForExit(30000)) { $second.Kill(); Fail 'a second copy did not hand over and end' }
  elseif ($second.ExitCode -ne 0) { Fail "the second copy ended with $($second.ExitCode)" }
  if ($first.HasExited) { Fail 'the first copy ended before it was asked to' }
}
if (-not $first.WaitForExit(60000)) { $first.Kill(); Fail 'the program did not end by JD_QUIT_AFTER_MS' } elseif ($first.ExitCode -ne 0) { Fail "the program ended with $($first.ExitCode)" }
if (PipeNames) { Start-Sleep -Seconds 1; if (PipeNames) { Fail 'the single-instance pipe is still there after the program ended' } }
foreach ($v in 'JP_SETTINGS_FOLDER', 'JD_DEMO_STATE', 'JD_QUIT_AFTER_MS', 'QT_QPA_PLATFORM') { Remove-Item "Env:$v" -ErrorAction SilentlyContinue }
# kept apart: the run wrote its own settings file inside the folder it was given, and the registry key of the program's settings is as it was, byte for byte
if (-not (Get-ChildItem (Join-Path $Work 'settings') -Recurse -File -Include *.ini, *.conf -ErrorAction SilentlyContinue)) { Fail 'the program wrote no settings file in the settings folder it was given (it may have used the real ones)' }
if ((KeyDump $settingsKey) -ne $settingsBefore -or (RegExport $settingsReg $settingsExport) -ne $settingsRegBefore) { Fail 'the registry key of the program settings changed while the program ran' }
if ((KeyDump $runKey) -ne $runBefore) { Fail 'the Run list changed while the program ran' }

if (Test-Path $offscreen) { Remove-Item -Force $offscreen }

# ---- uninstall: the folder is gone, and so is the uninstall entry; nothing at sign-in is left
$un = Join-Path $app 'unins000.exe'
if (Test-Path $un) {
  $p = Start-Process -FilePath $un -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART') -PassThru
  $p.WaitForExit(120000) | Out-Null
  for ($i = 0; $i -lt 150 -and (Test-Path $app); $i++) { Start-Sleep -Milliseconds 400 }   # (the uninstaller finishes in a copy of itself, after this one ends)
}
if (Test-Path $app) { Fail "the program folder is still there: $((Get-ChildItem $app -Recurse -File | Select-Object -First 5 | ForEach-Object { $_.Name }) -join ', ')" }
if (Test-Path $uninstKey) { Fail 'the uninstall entry is still there' }
if (HasValue $runKey 'JeffDrive') { Fail 'a Run value named JeffDrive is there after uninstall' }
if (HasValue $approvedKey 'JeffDrive') { Fail 'a StartupApproved value named JeffDrive is there after uninstall' }
if ((KeyDump $settingsKey) -ne $settingsBefore -or (RegExport $settingsReg $settingsExport) -ne $settingsRegBefore) { Fail 'the registry key of the program settings changed (install or uninstall)' }
if (Has $startLnk) { Fail 'a Start menu shortcut is there after uninstall' }
$phase1 = [int]$sw.Elapsed.TotalSeconds

# ---- the uninstaller removes the sign-in value and the off switch: proved with an installer built from the same files, with a test value name
if (-not $Iscc) { $Iscc = if ($env:JD_ISCC) { $env:JD_ISCC } else { (Get-Command ISCC.exe -ErrorAction SilentlyContinue).Source } }
$rtf = Join-Path $Dist 'work\license.rtf'
if (-not $Iscc -or -not (Test-Path $Iscc)) { Fail "ISCC.exe was not found for the sign-in value check" }
elseif (-not (Test-Path $rtf)) { Fail "$rtf is missing" }
else {
  $name = 'JeffDrive-test-' + [guid]::NewGuid().ToString('N')
  $other = $name + '-other'
  $vdir = Join-Path $Work 'variant'
  $vapp = Join-Path $Work 'app2'
  New-Item -ItemType Directory -Force $vdir | Out-Null
  $out = & $Iscc /Q "/DRUN_VALUE=$name" "/DVERSION=$version" "/DSTAGE_FILES=$stage" "/DLICENSE_RTF=$rtf" "/DOUT=$vdir" (Join-Path $root 'packaging/windows/jeffdrive.iss') 2>&1
  $vsetup = Join-Path $vdir "JeffDrive-$version-Setup.exe"
  if (-not (Test-Path $vsetup)) { Fail "the test installer was not made: $($out | Select-Object -Last 2)" } else {
    try {
      $p = Start-Process -FilePath $vsetup -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-', '/NOICONS', "/DIR=`"$vapp`"", "/LOG=`"$Work\setup2.log`"") -PassThru
      if (-not $p.WaitForExit(180000)) { $p.Kill(); Fail 'the test setup did not finish' }
      # what the program itself writes (app/autostart.cpp), and a value of another name that must stay
      Set-ItemProperty -Path $runKey -Name $name -Value ('"' + $vapp + '\jeffdrive.exe" --background')
      Set-ItemProperty -Path $runKey -Name $other -Value '"C:\jd-test\other.exe"'
      if (-not (Test-Path $approvedKey)) { New-Item -Path $approvedKey -Force | Out-Null }
      Set-ItemProperty -Path $approvedKey -Name $name -Value ([byte[]](3, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8)) -Type Binary
      Set-ItemProperty -Path $approvedKey -Name $other -Value ([byte[]](2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)) -Type Binary
      $p = Start-Process -FilePath (Join-Path $vapp 'unins000.exe') -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART') -PassThru
      $p.WaitForExit(120000) | Out-Null
      for ($i = 0; $i -lt 150 -and (Test-Path $vapp); $i++) { Start-Sleep -Milliseconds 400 }
      if (Test-Path $vapp) { Fail 'the test install folder is still there after uninstall' }
      if (HasValue $runKey $name) { Fail 'uninstall left the Run value' }
      if (HasValue $approvedKey $name) { Fail 'uninstall left the StartupApproved value' }
      if (-not (HasValue $runKey $other)) { Fail 'uninstall removed a Run value that is not its own' }
      if (-not (HasValue $approvedKey $other)) { Fail 'uninstall removed a StartupApproved value that is not its own' }
    } finally {
      foreach ($n in $name, $other) {
        if (HasValue $runKey $n) { Remove-ItemProperty -Path $runKey -Name $n }
        if (HasValue $approvedKey $n) { Remove-ItemProperty -Path $approvedKey -Name $n }
      }
      if (Test-Path $uninstKey) { Fail 'the test uninstall entry is still there' }
    }
  }
}
if ((KeyDump $runKey) -ne $runBefore) { Fail 'the Run list is not as it was at the start' }
$sizeMb = [math]::Round((Get-Item $setup).Length / 1MB, 1)
$nfiles = (Get-ChildItem $stage -Recurse -File).Count
$script:okText = "$(Split-Path $setup -Leaf) ($sizeMb MB, $nfiles files): installed per user, license texts identical and every DLL covered by a part, program started and handed over to its first copy and ended 0, uninstalled clean, Run value removed, in $([int]$sw.Elapsed.TotalSeconds) s"

}

$script:WorkFull = [System.IO.Path]::GetFullPath($Work)
if (-not (SafeWork $script:WorkFull)) { Write-Host "installer-win: FAILED; -Work must be a folder named jd-... that is not at the top of a drive: $script:WorkFull"; exit 1 }
try {
  CleanOwn
  Main
} catch {
  Fail "the check itself stopped: $($_.Exception.Message) (line $($_.InvocationInfo.ScriptLineNumber))"
} finally {
  foreach ($v in 'JP_SETTINGS_FOLDER', 'JD_DEMO_STATE', 'JD_QUIT_AFTER_MS', 'QT_QPA_PLATFORM') { Remove-Item "Env:$v" -ErrorAction SilentlyContinue }
  if (-not $script:refused) { try { CleanOwn } catch { } ; if (Test-Path $script:WorkFull) { Remove-Item -Recurse -Force $script:WorkFull -ErrorAction SilentlyContinue } }
}
if ($script:refused) { Write-Host "installer-win: REFUSED; $script:refused"; exit 1 }
if ($bad.Count -eq 0) { Write-Host "installer-win: OK $script:okText"; exit 0 }
Write-Host ("installer-win: FAILED; " + ($bad -join '; '))
exit 1

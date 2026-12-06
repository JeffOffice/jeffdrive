; JeffDrive Windows installer (Inno Setup 6.6 or later), modeled on JeffOffice's. Built by build-installer.ps1:
;   ISCC.exe /DVERSION=0.0.1 /DSTAGE_FILES=<folder that is installed> /DLICENSE_RTF=<license.rtf> /DOUT=<folder for the installer> jeffdrive.iss
; LICENSE_RTF is the license page (tools\reflow_license.py makes it from LICENSE and ADDITIONAL-TERMS.md). Per user, no administrator
; rights needed; the file made is JeffDrive-<version>-Setup.exe.
#if Ver < EncodeVer(6, 6, 0)
  #error Inno Setup 6.6.0 or later is needed.
#endif
#ifndef VERSION
  #define VERSION "0.0.1"
#endif
#ifndef STAGE_FILES
  #error STAGE_FILES (the folder that is installed) was not given.
#endif
#ifndef LICENSE_RTF
  #error LICENSE_RTF (the license page's file) was not given.
#endif
#ifndef OUT
  #define OUT "."
#endif
#define Suite "JeffDrive"
#define RunningList "JeffDrive"
; The program's own Run value, and the person's off switch for it (see app/autostart.cpp): the uninstaller removes both.
#define RunKey "Software\Microsoft\Windows\CurrentVersion\Run"
#define ApprovedKey "Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run"
#ifndef RUN_VALUE
  #define RUN_VALUE "JeffDrive"
#endif
; (RUN_VALUE is given only by tools\check_installer_win.ps1, which builds one with a test name of its own to prove the uninstaller removes it.)

[Setup]
AppId=JeffDrive
AppName={#Suite}
AppVersion={#VERSION}
AppVerName={#Suite} {#VERSION}
AppPublisher=JeffOffice LLC
AppPublisherURL=https://github.com/JeffOffice/jeffdrive
AppCopyright=Copyright (c) 2026 JeffOffice LLC. Free software under the GNU GPL v3.
VersionInfoVersion={#VERSION}.0
VersionInfoProductVersion={#VERSION}
VersionInfoCompany=JeffOffice LLC
VersionInfoDescription={#Suite} installer
VersionInfoProductName={#Suite}
VersionInfoCopyright=Copyright (c) 2026 JeffOffice LLC. Free software under the GNU GPL v3.
; Per user, no administrator rights.
PrivilegesRequired=lowest
DefaultDirName={localappdata}\Programs\{#Suite}
DisableProgramGroupPage=yes
AllowNoIcons=yes
DisableReadyPage=yes
DisableWelcomePage=no
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; The program is never closed for the person: Setup asks them to (see ClosedFirst).
CloseApplications=no
RestartApplications=no
SetupMutex=JeffDriveSetup
OutputDir={#OUT}
OutputBaseFilename=JeffDrive-{#VERSION}-Setup
; ---- SIGNING goes here (job 11 of installer-plan.md): build-installer.ps1 -SignCommand defines SIGN_UNINSTALLER and the tool "jeffdrive",
; and Inno then signs the uninstaller it builds in and the installer itself. Nothing is signed until then.
#ifdef SIGN_UNINSTALLER
SignTool=jeffdrive
SignedUninstaller=yes
#endif
SetupIconFile={#STAGE_FILES}\jeffdrive.ico
UninstallDisplayIcon={app}\jeffdrive.ico
UninstallDisplayName={#Suite}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern dynamic
LicenseFile={#LICENSE_RTF}

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Messages]
WelcomeLabel1=Welcome to {#Suite}
WizardLicense=License
LicenseLabel=Please read the license.
LicenseLabel3={#Suite} is free software under the GNU General Public License v3.0, with Additional Terms under section 7 after it. To install {#Suite}, you must accept its terms.
LicenseAccepted=I &accept the terms of the GNU General Public License v3.0 and the Additional Terms
LicenseNotAccepted=I &do not accept the terms
FinishedHeadingLabel={#Suite} is ready
FinishedLabel={#Suite} {#VERSION} is installed.
FinishedLabelNoIcons={#Suite} {#VERSION} is installed.
UninstalledAll=%1 was removed from this computer.

[CustomMessages]
english.StartNow=Start JeffDrive now

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Dirs]
; The folder is removed with the program, when nothing else of the person's is in it.
Name: "{app}"; Flags: uninsalwaysuninstall

[Files]
Source: "{#STAGE_FILES}\*"; DestDir: "{app}"; Flags: recursesubdirs createallsubdirs ignoreversion

[Run]
; The last page's box (ticked): starts the installed program as a person starts it, with no --background, so that a first start opens its window.
; A silent install (the check, an updater) never starts it: skipifsilent.
Filename: "{app}\jeffdrive.exe"; Description: "{cm:StartNow}"; Flags: nowait postinstall skipifsilent

[Icons]
; (/NOICONS leaves the Start menu entry out: the package check uses it so that the person's own Start menu is not touched)
Name: "{userprograms}\{#Suite}"; Filename: "{app}\jeffdrive.exe"; IconFilename: "{app}\jeffdrive.ico"; Check: not WizardNoIcons
Name: "{userdesktop}\{#Suite}"; Filename: "{app}\jeffdrive.exe"; IconFilename: "{app}\jeffdrive.ico"; Tasks: desktopicon

[Code]
#define Pfx ""
#include "closedfirst.isi"
#undef Pfx
#define Pfx "Un"
#include "closedfirst.isi"
#undef Pfx

function InitializeSetup(): Boolean;
begin
  Result := ClosedFirst(ExpandConstant('{localappdata}\Programs\{#Suite}'), WizardSilent);
end;

function InitializeUninstall(): Boolean;
begin
  Result := UnClosedFirst(ExpandConstant('{app}'), UninstallSilent);
end;

// The folder is checked again for the folder the person chose.
function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := '';
  if AppsRunning(WizardDirValue) then
    Result := '{#RunningList} is running.' + #13#10#13#10 + 'To close it, right-click its icon near the clock and choose Quit JeffDrive. Then click Next to try again.';
end;

// Uninstall takes out the program's folder (Inno's own log of what it installed), and the program's start at sign-in: its Run value and
// the person's off switch for it. Never the person's settings (the registry key of JeffDrive's settings), the saved passwords, or the
// synced files.
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep <> usPostUninstall then
    Exit;
  RegDeleteValue(HKCU, '{#RunKey}', '{#RUN_VALUE}');
  RegDeleteValue(HKCU, '{#ApprovedKey}', '{#RUN_VALUE}');
end;

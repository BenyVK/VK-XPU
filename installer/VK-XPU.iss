; VK-XPU installer - compile with Inno Setup 6 (https://jrsoftware.org/isinfo.php)
; Output: installer\Output\Setup.exe
#define MyAppName    "VK-XPU"
#define MyAppVersion "2.0"
#define MyAppExe     "VK-XPU.exe"

[Setup]
AppId={{6C1F0E52-8B7A-4F5D-9A3E-2D7B41C9E0A8}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher=VK-XPU
DefaultDirName={autopf}\{#MyAppName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
OutputDir=Output
OutputBaseFilename=Setup
SetupIconFile=..\app.ico
UninstallDisplayIcon={app}\{#MyAppExe}
UninstallDisplayName={#MyAppName}
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
; VK-XPU needs administrator rights (frame-rate capture), so the installer does too
PrivilegesRequired=admin
ArchitecturesAllowed=x64
ArchitecturesInstallIn64BitMode=x64
; the running app holds this mutex: Setup asks the user to close it first
AppMutex=VK-XPU-SingleInstance
CloseApplications=yes

[Tasks]
Name: "desktopicon"; Description: "Create a &desktop shortcut"; GroupDescription: "Shortcuts:"
Name: "autostart"; Description: "Start {#MyAppName} when I sign in to Windows (overlay is ready in every game, no UAC prompt)"; GroupDescription: "Startup:"

[Files]
Source: "..\{#MyAppExe}"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\README.md"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExe}"
Name: "{group}\Uninstall {#MyAppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExe}"; Tasks: desktopicon

[Run]
; scheduled task "at logon, highest privileges": starts elevated without a UAC prompt
Filename: "schtasks.exe"; Parameters: "/Create /F /TN ""{#MyAppName}"" /TR ""\""{app}\{#MyAppExe}\"""" /SC ONLOGON /RL HIGHEST"; Flags: runhidden; Tasks: autostart
Filename: "{app}\{#MyAppExe}"; Description: "Launch {#MyAppName}"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "schtasks.exe"; Parameters: "/Delete /F /TN ""{#MyAppName}"""; Flags: runhidden; RunOnceId: "DelStartupTask"
Filename: "taskkill.exe"; Parameters: "/F /IM {#MyAppExe}"; Flags: runhidden; RunOnceId: "KillApp"

[Code]
// Offer to remove the saved settings (%APPDATA%\VK-XPU) when uninstalling
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usPostUninstall then
    if MsgBox('Also delete your VK-XPU settings (overlay layout and per-application choices)?',
              mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES then
      DelTree(ExpandConstant('{userappdata}\VK-XPU'), True, True, True);
end;

; PulseIsland Inno Setup Script

#define MyAppName "PulseIsland"
#define MyAppVersion "1.0.0"
#define MyAppPublisher "PulseIsland"
#define MyAppURL "https://github.com/OpticalChalk100/pulse-island"
#define MyAppExeName "PulseIsland.exe"

[Setup]
AppId={{3A7E91B4-45C2-4D88-90A1-87B312400002}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
AppUpdatesURL={#MyAppURL}
DefaultDirName={localappdata}\PulseIslandApp
DefaultGroupName=PulseIsland
AllowNoIcons=yes
DisableProgramGroupPage=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=lowest
AppMutex=Local\PulseIslandSingleInstance
CloseApplications=yes
LicenseFile=LICENSE
OutputDir=releases
OutputBaseFilename=PulseIsland-Setup-{#MyAppVersion}
SetupIconFile=src\pulseisland.ico
UninstallDisplayIcon={app}\{#MyAppExeName}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "build\PulseIsland.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "LICENSE"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\PulseIsland"; Filename: "{app}\{#MyAppExeName}"
Name: "{autoprograms}\Uninstall PulseIsland"; Filename: "{uninstallexe}"
Name: "{autodesktop}\PulseIsland"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#StringChange(MyAppName, '&', '&&')}}"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "schtasks.exe"; Parameters: "/Delete /TN ""PulseIsland"" /F"; Flags: runhidden

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueName: "PulseIsland"; Flags: deletevalue uninsdeletevalue
Root: HKCU; Subkey: "Software\PulseIsland"; Flags: uninsdeletekey

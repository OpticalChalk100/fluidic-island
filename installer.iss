; FluidicIsland Inno Setup Script

#define MyAppName "FluidicIsland"
#define MyAppVersion "1.0.0"
#define MyAppPublisher "FluidicIsland"
#define MyAppURL "https://github.com/OpticalChalk100/fluidic-island"
#define MyAppExeName "FluidicIsland.exe"

[Setup]
AppId={{9B4D18E6-21A7-4C95-83E4-5A6C912F0002}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
AppUpdatesURL={#MyAppURL}
DefaultDirName={localappdata}\FluidicIslandApp
DefaultGroupName=FluidicIsland
AllowNoIcons=yes
DisableProgramGroupPage=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=lowest
AppMutex=Local\FluidicIslandSingleInstance
CloseApplications=yes
LicenseFile=LICENSE
OutputDir=releases
OutputBaseFilename=FluidicIsland-Setup-{#MyAppVersion}
SetupIconFile=src\fluidicisland.ico
UninstallDisplayIcon={app}\{#MyAppExeName}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "build\FluidicIsland.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "LICENSE"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\FluidicIsland"; Filename: "{app}\{#MyAppExeName}"
Name: "{autoprograms}\Uninstall FluidicIsland"; Filename: "{uninstallexe}"
Name: "{autodesktop}\FluidicIsland"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#StringChange(MyAppName, '&', '&&')}}"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "schtasks.exe"; Parameters: "/Delete /TN ""FluidicIsland"" /F"; Flags: runhidden

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueName: "FluidicIsland"; Flags: deletevalue uninsdeletevalue
Root: HKCU; Subkey: "Software\FluidicIsland"; Flags: uninsdeletekey

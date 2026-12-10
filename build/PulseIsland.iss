; PulseIsland Inno Setup script
; Compile with: iscc PulseIsland.iss

#define MyAppName "PulseIsland"
#define MyAppVersion "1.0.0"
#define MyAppPublisher "PulseIsland"
#define MyAppURL "https://github.com/arjit/pulse-island"

[Setup]
AppId={{5A1B2C3D-4E5F-6A7B-8C9D-0E1F2A3B4C5D}}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
AppUpdatesURL={#MyAppURL}
DefaultDirName={pf}\PulseIsland
DefaultGroupName=PulseIsland
AllowNoIcons=yes
LicenseFile=../LICENSE
InfoBeforeFile=../README.md
OutputDir=release
OutputBaseFilename=PulseIsland-Setup-v{#MyAppVersion}
SetupIconFile=../src/pulseisland.ico
Compression=lzma
SolidCompression=yes
PrivilegesRequired=admin

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "PulseIsland.exe"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\PulseIsland"; Filename: "{app}\PulseIsland.exe"
Name: "{group}\Uninstall PulseIsland"; Filename: "{uninstallexe}"
Name: "{autodesktop}\PulseIsland"; Filename: "{app}\PulseIsland.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\PulseIsland.exe"; Description: "{cm:LaunchProgram,PulseIsland}"; Flags: nowait postinstall skipifsilent

[UninstallDelete]
Type: filesandordirs; Name: "{app}"
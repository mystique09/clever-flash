; CleverFlash Windows x64 Installer (Inno Setup 6)
; Build with:
;   ISCC.exe /DAppVersion=1.0.1 /DRepoRoot=. tools\installer\cleverflash.iss

#ifndef AppVersion
  #define AppVersion "1.1.0"
#endif
#ifndef RepoRoot
  #define RepoRoot "..\.."
#endif

[Setup]
AppId={{B8F4C7A2-6D13-4E9B-9A25-3F1E8C4D7B20}
AppName=CleverFlash
AppVersion={#AppVersion}
AppVerName=CleverFlash {#AppVersion}
AppPublisher=CleverFlash Contributors
AppPublisherURL=https://github.com/mystique09/clever-flash
AppSupportURL=https://github.com/mystique09/clever-flash/issues
AppUpdatesURL=https://github.com/mystique09/clever-flash/releases
DefaultDirName={autopf}\CleverFlash
DefaultGroupName=CleverFlash
AllowNoIcons=yes
LicenseFile={#RepoRoot}\LICENSE
SetupIconFile={#RepoRoot}\host\res\cleverflash.ico
UninstallDisplayIcon={app}\CleverFlash.exe
OutputDir={#RepoRoot}\dist
OutputBaseFilename=CleverFlash-windows-x64-setup
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
ChangesAssociations=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked
Name: "assocswf"; Description: "Associate .swf files with CleverFlash"; GroupDescription: "File Associations:"

[Files]
Source: "{#RepoRoot}\dist\CleverFlash.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#RepoRoot}\dist\wgpu_native.dll"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#RepoRoot}\dist\cf_tcp_bridge.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#RepoRoot}\host\shaders\flash.hlsl"; DestDir: "{app}\host\shaders"; Flags: ignoreversion
Source: "{#RepoRoot}\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#RepoRoot}\README.md"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\CleverFlash"; Filename: "{app}\CleverFlash.exe"
Name: "{group}\{cm:UninstallProgram,CleverFlash}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\CleverFlash"; Filename: "{app}\CleverFlash.exe"; Tasks: desktopicon

[Registry]
Root: HKA; Subkey: "Software\Classes\.swf"; ValueType: string; ValueName: ""; ValueData: "CleverFlash.SWF"; Flags: uninsdeletevalue; Tasks: assocswf
Root: HKA; Subkey: "Software\Classes\CleverFlash.SWF"; ValueType: string; ValueName: ""; ValueData: "Shockwave Flash Movie"; Flags: uninsdeletekey; Tasks: assocswf
Root: HKA; Subkey: "Software\Classes\CleverFlash.SWF\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: "{app}\CleverFlash.exe,0"; Tasks: assocswf
Root: HKA; Subkey: "Software\Classes\CleverFlash.SWF\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\CleverFlash.exe"" ""%1"""; Tasks: assocswf

[Run]
Filename: "{app}\CleverFlash.exe"; Description: "{cm:LaunchProgram,CleverFlash}"; Flags: nowait postinstall skipifsilent

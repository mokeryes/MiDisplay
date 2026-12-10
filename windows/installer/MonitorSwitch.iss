#ifndef AppVersion
  #define AppVersion "1.3.1"
#endif
#ifndef SourceDir
  #error SourceDir must point to the staged application directory.
#endif
#ifndef OutputDir
  #error OutputDir must point to the package output directory.
#endif

[Setup]
AppId={{8B2F1A24-6C5B-4B4E-9A3D-6E9D1C0B7A51}
AppName=MiDisplay
AppVersion={#AppVersion}
AppPublisher=MiDisplay contributors
AppPublisherURL=https://github.com/mokeryes/MiDisplay
AppSupportURL=https://github.com/mokeryes/MiDisplay/issues
AppUpdatesURL=https://github.com/mokeryes/MiDisplay/releases
DefaultDirName={localappdata}\Programs\MiDisplay
DefaultGroupName=MiDisplay
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
AppMutex=Local\MiDisplay.Tray.SingleInstance
UninstallDisplayIcon={app}\MiDisplay.exe
SetupIconFile=..\Assets\AppIcon.ico
LicenseFile=..\..\LICENSE
OutputDir={#OutputDir}
OutputBaseFilename=MiDisplay-{#AppVersion}-Windows-x64-Setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
CloseApplications=yes
RestartApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\MiDisplay"; Filename: "{app}\MiDisplay.exe"
Name: "{autodesktop}\MiDisplay"; Filename: "{app}\MiDisplay.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\MiDisplay.exe"; Description: "Launch MiDisplay"; Flags: nowait postinstall skipifsilent

[Code]
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  StartupCommand: String;
begin
  { Only remove the entry belonging to this installation, preserving portable copies. }
  if (CurUninstallStep = usUninstall) and
     RegQueryStringValue(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run',
       'MiDisplay', StartupCommand) and
     (CompareText(StartupCommand, '"' + ExpandConstant('{app}\MiDisplay.exe') + '"') = 0) then
    RegDeleteValue(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run', 'MiDisplay');
end;

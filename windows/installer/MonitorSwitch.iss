#ifndef AppVersion
  #define AppVersion "2.8.0"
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
UninstallDisplayIcon={app}\midisplayd.exe
SetupIconFile=..\Assets\AppIcon.ico
ChangesAssociations=yes
ChangesEnvironment=yes
LicenseFile=..\..\LICENSE
OutputDir={#OutputDir}
OutputBaseFilename=MiDisplay-{#AppVersion}-Windows-x64-Setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
CloseApplications=force
CloseApplicationsFilter=*.exe,*.dll
RestartApplications=no

[Languages]
Name: "zhcn"; MessagesFile: "compiler:Default.isl"

[Messages]
SetupAppTitle=安装 - MiDisplay
SetupWindowTitle=安装 - %1
UninstallAppTitle=卸载
UninstallAppFullTitle=%1 卸载
ButtonBack=< 上一步(&B)
ButtonNext=下一步(&N) >
ButtonInstall=安装(&I)
ButtonFinish=完成(&F)
ButtonCancel=取消
ButtonBrowse=浏览(&R)...
ClickNext=点击“下一步”继续，或点击“取消”退出安装程序。
ClickFinish=点击“完成”退出安装程序。
WelcomeLabel1=欢迎使用 [name] 安装向导
WelcomeLabel2=本程序将在您的计算机上安装 [name/ver]。%n%n支持直接覆盖升级，原有配置与开机自启设置将自动保留。
WizardLicense=许可协议
LicenseLabel=请在继续安装前阅读以下重要信息。
LicenseLabel3=请阅读以下许可协议。在继续安装之前，您必须接受此协议的条款。
LicenseAccepted=我同意此协议(&A)
LicenseNotAccepted=我不同意此协议(&D)
WizardSelectDir=选择目标位置
SelectDirDesc=您想将 [name] 安装在什么地方？
SelectDirLabel3=安装程序将把 [name] 安装到下列文件夹中。
SelectDirBrowseLabel=继续请点击“下一步”。如果您想选择其他文件夹，请点击“浏览”。
WizardSelectTasks=选择附加任务
SelectTasksDesc=您想要安装程序执行哪些附加任务？
SelectTasksLabel2=选择在安装 [name] 期间您想要安装程序执行的附加任务，然后点击“下一步”。
WizardReady=准备安装
ReadyLabel1=安装程序已准备好开始在您的计算机上安装 [name]。
ReadyLabel2a=点击“安装”继续此安装程序，如果您想回顾或更改任何设置，请点击“上一步”。
WizardInstalling=正在安装
InstallingLabel=安装程序正在您的计算机上安装 [name]，请稍候。
FinishedHeadingLabel=[name] 安装完成
FinishedLabelNoIcons=安装程序已在您的计算机上完成了 [name] 的安装。
FinishedLabel=安装程序已在您的计算机上完成了 [name] 的安装。您可以通过选择已安装的快捷方式来运行此应用程序。
ExitSetupTitle=退出安装程序
ExitSetupMessage=安装尚未完成。如果现在退出，将不会安装此程序。%n%n您可以稍后再次运行安装程序以完成安装。%n%n确定要退出安装程序吗？
ConfirmUninstall=您确定要完全卸载 %1 及其所有组件吗？
UninstallStatusLabel=正在从您的计算机中卸载 %1，请稍候...
UninstalledAll=已成功从您的计算机中卸载 %1。

[CustomMessages]
CreateDesktopIcon=创建桌面快捷方式
AdditionalIcons=附加快捷方式：
LaunchProgram=运行 %1
InputServiceUpdate=Update the input service in MiDisplay under Settings → Permissions and diagnostics → System input service.
zhcn.InputServiceUpdate=请在 MiDisplay 中更新旧版输入服务。%n设置 → 权限与诊断 → 系统输入服务 → 更新服务

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[InstallDelete]
; Phase 3 (§1.2.2): remove legacy root engine executable and root tool copies now isolated under {app}\tools\
; so adding {app} to HKCU\Environment\Path NEVER shadows a user's system Android SDK adb.exe.
Type: files; Name: "{app}\MiDisplay.exe"
Type: files; Name: "{app}\adb.exe"
Type: files; Name: "{app}\AdbWinApi.dll"
Type: files; Name: "{app}\AdbWinUsbApi.dll"
Type: files; Name: "{app}\NOTICE-adb.txt"
Type: files; Name: "{app}\MtkDirectTool.jar"
Type: files; Name: "{app}\VolDirectTool.jar"
Type: files; Name: "{app}\HpdDirectTool.jar"
Type: files; Name: "{app}\Microsoft.ui.xaml*.dll"
Type: files; Name: "{app}\Microsoft.UI.*.dll"
Type: files; Name: "{app}\Microsoft.WindowsAppRuntime*.dll"
Type: files; Name: "{app}\Microsoft.Windows.ApplicationModel*.dll"
Type: files; Name: "{app}\Microsoft.Graphics.*.dll"
Type: files; Name: "{app}\Microsoft.InputStateManager.dll"
Type: files; Name: "{app}\Microsoft.DirectManipulation.dll"
Type: files; Name: "{app}\Microsoft.Internal.FrameworkUdk.dll"
Type: files; Name: "{app}\Microsoft.Web.WebView2.*.dll"
Type: files; Name: "{app}\WebView2Loader.dll"
Type: files; Name: "{app}\dcompi.dll"
Type: files; Name: "{app}\dwmcorei.dll"
Type: files; Name: "{app}\wuceffectsi.dll"
Type: files; Name: "{app}\CoreMessagingXP.dll"
Type: files; Name: "{app}\MRM.dll"
Type: files; Name: "{app}\marshal.dll"
Type: files; Name: "{app}\PushNotificationsLongRunningTask.*.dll"
Type: files; Name: "{app}\*.pri"
Type: files; Name: "{app}\*.xbf"
Type: filesandordirs; Name: "{app}\Microsoft.UI.Xaml"
Type: filesandordirs; Name: "{app}\Microsoft.WindowsAppRuntime"

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\MiDisplay"; Filename: "{app}\midisplayd.exe"
Name: "{autodesktop}\MiDisplay"; Filename: "{app}\midisplayd.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\midisplayd.exe"; Description: "{cm:LaunchProgram,MiDisplay}"; Flags: nowait postinstall skipifsilent

[Code]
const
  TraySingleInstanceMutex = 'Local\MiDisplay.Tray.SingleInstance';
  RunRegSubKey = 'Software\Microsoft\Windows\CurrentVersion\Run';
  UserEnvRegSubKey = 'Environment';

var
  WasRunningBeforeInstall: Boolean;
  RelaunchHeadlessAfterInstall: Boolean;

function HasCmdLineFlag(const FlagName: String): Boolean;
var
  I: Integer;
begin
  Result := False;
  for I := 1 to ParamCount do
  begin
    if CompareText(ParamStr(I), FlagName) = 0 then
    begin
      Result := True;
      Exit;
    end;
  end;
end;

function NormalizePathEntry(const Entry: String): String;
var
  S: String;
begin
  S := Trim(Entry);
  if (Length(S) >= 2) and (S[1] = '"') and (S[Length(S)] = '"') then
    S := Trim(Copy(S, 2, Length(S) - 2));
  if S <> '' then
    S := RemoveBackslashUnlessRoot(S);
  Result := S;
end;

procedure AddAppDirToUserPath;
var
  AppDir, NormAppDir: String;
  CurrentPath, Remaining, Entry, NormEntry, NewPath: String;
  SepPos: Integer;
begin
  AppDir := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  NormAppDir := NormalizePathEntry(AppDir);
  if NormAppDir = '' then
    Exit;

  CurrentPath := '';
  RegQueryStringValue(HKCU, UserEnvRegSubKey, 'Path', CurrentPath);

  Remaining := CurrentPath;
  while Remaining <> '' do
  begin
    SepPos := Pos(';', Remaining);
    if SepPos > 0 then
    begin
      Entry := Copy(Remaining, 1, SepPos - 1);
      Delete(Remaining, 1, SepPos);
    end
    else
    begin
      Entry := Remaining;
      Remaining := '';
    end;

    NormEntry := NormalizePathEntry(Entry);
    if (NormEntry <> '') and (CompareText(NormEntry, NormAppDir) = 0) then
      Exit;
  end;

  NewPath := Trim(CurrentPath);
  if NewPath = '' then
    NewPath := AppDir
  else if NewPath[Length(NewPath)] = ';' then
    NewPath := NewPath + AppDir
  else
    NewPath := NewPath + ';' + AppDir;

  RegWriteExpandStringValue(HKCU, UserEnvRegSubKey, 'Path', NewPath);
end;

procedure RemoveAppDirFromUserPath;
var
  AppDir, NormAppDir: String;
  CurrentPath, Remaining, Entry, NormEntry, NewPath: String;
  SepPos: Integer;
  Removed: Boolean;
begin
  AppDir := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  NormAppDir := NormalizePathEntry(AppDir);
  if NormAppDir = '' then
    Exit;

  if not RegQueryStringValue(HKCU, UserEnvRegSubKey, 'Path', CurrentPath) then
    Exit;

  Remaining := CurrentPath;
  NewPath := '';
  Removed := False;
  while Remaining <> '' do
  begin
    SepPos := Pos(';', Remaining);
    if SepPos > 0 then
    begin
      Entry := Copy(Remaining, 1, SepPos - 1);
      Delete(Remaining, 1, SepPos);
    end
    else
    begin
      Entry := Remaining;
      Remaining := '';
    end;

    NormEntry := NormalizePathEntry(Entry);
    if NormEntry = '' then
      Continue;

    if CompareText(NormEntry, NormAppDir) = 0 then
    begin
      Removed := True;
      Continue;
    end;

    if NewPath = '' then
      NewPath := Trim(Entry)
    else
      NewPath := NewPath + ';' + Trim(Entry);
  end;

  if Removed then
    RegWriteExpandStringValue(HKCU, UserEnvRegSubKey, 'Path', NewPath);
end;

function MatchesStartupExeCommand(const StartupCommand, ExePath: String): Boolean;
begin
  Result :=
    (CompareText(StartupCommand, '"' + ExePath + '"') = 0) or
    (CompareText(StartupCommand, '"' + ExePath + '" --login') = 0) or
    (CompareText(StartupCommand, ExePath) = 0) or
    (CompareText(StartupCommand, ExePath + ' --login') = 0);
end;

procedure MigrateLegacyStartupRunEntry;
var
  StartupCommand, LegacyExe, NewExe, NewCommand: String;
begin
  if not RegQueryStringValue(HKCU, RunRegSubKey, 'MiDisplay', StartupCommand) then
    Exit;

  StartupCommand := Trim(StartupCommand);
  LegacyExe := ExpandConstant('{app}\MiDisplay.exe');
  NewExe := ExpandConstant('{app}\midisplayd.exe');
  NewCommand := '"' + NewExe + '" --login';

  if MatchesStartupExeCommand(StartupCommand, LegacyExe) or
     MatchesStartupExeCommand(StartupCommand, NewExe) then
  begin
    if CompareText(StartupCommand, NewCommand) <> 0 then
      RegWriteStringValue(HKCU, RunRegSubKey, 'MiDisplay', NewCommand);
  end;
end;

procedure StopBundledAdbAtPath(const AdbPath: String);
var
  ResultCode: Integer;
begin
  if FileExists(AdbPath) then
  begin
    // Use temporary directory as working dir so adb does not hold a handle on the app directory.
    Exec(AdbPath, 'kill-server', ExpandConstant('{tmp}'), SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Sleep(250);
  end;
end;

procedure StopBundledAdbInAppDir;
var
  AppDir: String;
begin
  AppDir := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  StopBundledAdbAtPath(AppDir + '\tools\adb.exe');
  StopBundledAdbAtPath(AppDir + '\adb.exe');
end;

procedure GracefulCloseRunningMiDisplay;
var
  TrayWnd, UiWnd: HWND;
  Attempt: Integer;
begin
  { Both midisplayd.exe (tray and --daemon) and legacy MiDisplay.exe host MiDisplayTrayWindow.
    WM_CLOSE tells the engine to send ui.quit to connected MiDisplayUI.exe, restore displays,
    and release the single-instance mutex cleanly. }
  TrayWnd := FindWindowByClassName('MiDisplayTrayWindow');
  if TrayWnd <> 0 then
    PostMessage(TrayWnd, $0010, 0, 0);

  for Attempt := 1 to 50 do
  begin
    if (FindWindowByClassName('MiDisplayTrayWindow') = 0) and
       (not CheckForMutexes(TraySingleInstanceMutex)) and
       (FindWindowByClassName('MiDisplayGpuiEndpoint') = 0) then
      Break;
    Sleep(100);
  end;

  { Politely close any standalone MiDisplayUI.exe windows still open before Restart Manager runs. }
  UiWnd := FindWindowByWindowName('MiDisplay');
  if UiWnd <> 0 then
    PostMessage(UiWnd, $0010, 0, 0);
  UiWnd := FindWindowByWindowName('MiDisplay Panel');
  if UiWnd <> 0 then
    PostMessage(UiWnd, $0010, 0, 0);
  UiWnd := FindWindowByClassName('MiDisplayGpuiEndpoint');
  if UiWnd <> 0 then
  begin
    PostMessage(UiWnd, $0010, 0, 0);
    Sleep(200);
  end;

  StopBundledAdbInAppDir;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  TrayWnd: HWND;
begin
  Result := '';
  TrayWnd := FindWindowByClassName('MiDisplayTrayWindow');
  RelaunchHeadlessAfterInstall := HasCmdLineFlag('/HEADLESSAFTERINSTALL');
  WasRunningBeforeInstall :=
    (TrayWnd <> 0) or
    CheckForMutexes(TraySingleInstanceMutex) or
    HasCmdLineFlag('/LAUNCHAFTERINSTALL') or
    RelaunchHeadlessAfterInstall;
  GracefulCloseRunningMiDisplay;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  ResultCode: Integer;
begin
  if CurStep = ssPostInstall then
  begin
    AddAppDirToUserPath;
    MigrateLegacyStartupRunEntry;
    if WizardSilent() and WasRunningBeforeInstall then
    begin
      if RelaunchHeadlessAfterInstall then
        Exec(ExpandConstant('{app}\midisplayd.exe'), '--daemon', ExpandConstant('{app}'),
          SW_SHOWNORMAL, ewNoWait, ResultCode)
      else
        Exec(ExpandConstant('{app}\midisplayd.exe'), '', ExpandConstant('{app}'),
          SW_SHOWNORMAL, ewNoWait, ResultCode);
    end;
  end;
end;

procedure CurPageChanged(CurPageID: Integer);
const
  ServiceKey = 'SOFTWARE\MiDisplay\InputService';
var
  ProtocolVersion, StartMode: Cardinal;
  TrustedClient: String;
  NeedsUpgrade: Boolean;
  ExtraHeight: Integer;
begin
  if (CurPageID <> wpFinished) or WizardSilent() or not WizardForm.RunList.Visible then
    Exit;

  { A v1 service or pre-Phase-3 service trusting legacy MiDisplay.exe needs explicit consent to upgrade.
    Keep elevation inside the app, and leave disabled services and services owned by other installations alone. }
  if not RegQueryDWordValue(HKLM, ServiceKey, 'ProtocolVersion', ProtocolVersion) or
     not RegQueryDWordValue(HKLM, 'SYSTEM\CurrentControlSet\Services\MiDisplayInputService', 'Start', StartMode) or
     (StartMode = 4) or
     not RegQueryStringValue(HKLM, ServiceKey, 'TrustedClientExe', TrustedClient) then
    Exit;

  NeedsUpgrade :=
    (CompareText(TrustedClient, ExpandConstant('{app}\MiDisplay.exe')) = 0) or
    ((ProtocolVersion = 1) and (CompareText(TrustedClient, ExpandConstant('{app}\midisplayd.exe')) = 0));
  if not NeedsUpgrade then
    Exit;

  WizardForm.FinishedLabel.Caption := WizardForm.FinishedLabel.Caption + #13#10#13#10 +
    ExpandConstant('{cm:InputServiceUpdate}');
  ExtraHeight := WizardForm.AdjustLabelHeight(WizardForm.FinishedLabel);
  if ExtraHeight > 0 then
    WizardForm.IncTopDecHeight(WizardForm.RunList, ExtraHeight);
end;

procedure UninstallInputServiceIfPresent;
var
  ServiceExe: String;
  ResultCode: Integer;
begin
  if not RegKeyExists(HKLM, 'SOFTWARE\MiDisplay\InputService') then
    Exit;
  ServiceExe := ExpandConstant('{commonpf}\MiDisplayService\MiDisplayInputService.exe');
  if not FileExists(ServiceExe) then
    Exit;
  { Best-effort uninstall; GUI subsystem has no console window, avoid SW_HIDE heuristic on runas. }
  ShellExec('runas', ServiceExe, '--uninstall-service', ExpandConstant('{tmp}'),
    SW_SHOWNORMAL, ewWaitUntilTerminated, ResultCode);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  StartupCommand: String;
begin
  if CurUninstallStep = usUninstall then
  begin
    GracefulCloseRunningMiDisplay;
    UninstallInputServiceIfPresent;
    { Only remove the entry belonging to this installation, preserving portable copies. }
    if RegQueryStringValue(HKCU, RunRegSubKey, 'MiDisplay', StartupCommand) then
    begin
      StartupCommand := Trim(StartupCommand);
      if MatchesStartupExeCommand(StartupCommand, ExpandConstant('{app}\midisplayd.exe')) or
         MatchesStartupExeCommand(StartupCommand, ExpandConstant('{app}\MiDisplay.exe')) then
        RegDeleteValue(HKCU, RunRegSubKey, 'MiDisplay');
    end;
  end
  else if CurUninstallStep = usPostUninstall then
  begin
    RemoveAppDirFromUserPath;
  end;
end;

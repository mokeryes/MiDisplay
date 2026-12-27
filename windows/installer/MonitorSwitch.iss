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
UninstallDisplayIcon={app}\MiDisplay.exe
SetupIconFile=..\Assets\AppIcon.ico
ChangesAssociations=yes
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
Name: "{autoprograms}\MiDisplay"; Filename: "{app}\MiDisplay.exe"
Name: "{autodesktop}\MiDisplay"; Filename: "{app}\MiDisplay.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\MiDisplay.exe"; Description: "{cm:LaunchProgram,MiDisplay}"; Flags: nowait postinstall skipifsilent

[Code]
const
  TraySingleInstanceMutex = 'Local\MiDisplay.Tray.SingleInstance';

var
  WasRunningBeforeInstall: Boolean;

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

procedure StopBundledAdbInAppDir;
var
  AppDir: String;
  AdbPath: String;
  ResultCode: Integer;
begin
  AppDir := ExpandConstant('{app}');
  AdbPath := AppDir + '\adb.exe';
  if FileExists(AdbPath) then
  begin
    // Use temporary directory as working dir so adb does not hold a handle on the app directory.
    Exec(AdbPath, 'kill-server', ExpandConstant('{tmp}'), SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Sleep(250);
  end;
end;

procedure GracefulCloseRunningMiDisplay;
var
  TrayWnd: HWND;
  Attempt: Integer;
begin
  TrayWnd := FindWindowByClassName('MiDisplayTrayWindow');
  if TrayWnd <> 0 then
  begin
    PostMessage(TrayWnd, $0010, 0, 0);
  end;
  // Wait for both tray window teardown and single-instance mutex release.
  for Attempt := 1 to 50 do
  begin
    if (FindWindowByClassName('MiDisplayTrayWindow') = 0) and
       (not CheckForMutexes(TraySingleInstanceMutex)) then
      Break;
    Sleep(100);
  end;
  StopBundledAdbInAppDir;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  TrayWnd: HWND;
begin
  Result := '';
  TrayWnd := FindWindowByClassName('MiDisplayTrayWindow');
  WasRunningBeforeInstall :=
    (TrayWnd <> 0) or
    CheckForMutexes(TraySingleInstanceMutex) or
    HasCmdLineFlag('/LAUNCHAFTERINSTALL');
  GracefulCloseRunningMiDisplay;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  ResultCode: Integer;
begin
  if (CurStep = ssPostInstall) and WizardSilent() and WasRunningBeforeInstall then
  begin
    Exec(ExpandConstant('{app}\MiDisplay.exe'), '', ExpandConstant('{app}'),
      SW_SHOWNORMAL, ewNoWait, ResultCode);
  end;
end;

procedure CurPageChanged(CurPageID: Integer);
const
  ServiceKey = 'SOFTWARE\MiDisplay\InputService';
var
  ProtocolVersion, StartMode: Cardinal;
  TrustedClient: String;
  ExtraHeight: Integer;
begin
  if (CurPageID <> wpFinished) or WizardSilent() or not WizardForm.RunList.Visible then
    Exit;

  { A v1 service needs explicit consent to upgrade. Keep elevation inside the app,
    and leave disabled services and services owned by other installations alone. }
  if not RegQueryDWordValue(HKLM, ServiceKey, 'ProtocolVersion', ProtocolVersion) or
     (ProtocolVersion <> 1) or
     not RegQueryDWordValue(HKLM, 'SYSTEM\CurrentControlSet\Services\MiDisplayInputService', 'Start', StartMode) or
     (StartMode = 4) or
     not RegQueryStringValue(HKLM, ServiceKey, 'TrustedClientExe', TrustedClient) or
     (CompareText(TrustedClient, ExpandConstant('{app}\MiDisplay.exe')) <> 0) then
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
    if RegQueryStringValue(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run',
         'MiDisplay', StartupCommand) and
       (CompareText(StartupCommand, '"' + ExpandConstant('{app}\MiDisplay.exe') + '"') = 0) then
      RegDeleteValue(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run', 'MiDisplay');
  end;
end;

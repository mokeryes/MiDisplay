# MiDisplay for Windows

原生 Windows 客户端，常驻系统托盘（内存 < 10 MB），带来与 macOS 一致的多屏校准与跨设备协作体验。

<p align="center">
  <img src="../docs/images/windows-panel.png" alt="MiDisplay Windows 控制面板" height="360">
  &nbsp;&nbsp;&nbsp;
  <img src="../docs/images/windows-settings.png" alt="MiDisplay Windows 设置界面" height="360">
</p>

---

## 核心功能

- **屏幕校准**：全屏光学标尺与激光参考线直接沿物理屏边对齐，单机多屏与跨机桌面通用，重启或解绑不丢排列。
- **键鼠共用**：按住 `Ctrl+Alt` 滑过校准边缘即控对端电脑（支持 `Win ↔ Mac`、`Win ↔ Win`）；遇 UAC 弹窗自动安全归位，本机点按拖拽零误触。
- **剪贴板共用**：文字、图片、文件与文件夹，一端复制、另一端直接粘贴，局域网即时直达。
- **文件拖拽**：拖住文件或文件夹跨屏松手直传目标目录，支持多任务并行、单任务暂停或取消，同名自动编号防覆盖。
- **外接显示器控制**：开箱调节任意外接屏亮度、音量与信号源，双主机共享屏幕自动防鼠标跑丢；完整支持 Redmi 显示器 G Pro 27U 蓝牙断网直连与控光。

---

## 安装与升级

要求 `Windows 10 1809+` / `Windows 11`（`x64`），开箱零外部依赖：

- **安装程序**：从 [Releases](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplay-*-Windows-x64-Setup.exe`，双击安装或覆盖升级（无需管理员权限，自动保留原有配置，并将 `midisplay` CLI 加入当前用户 `PATH`）。
- **便携版**：下载 `MiDisplay-*-Windows-x64.zip` 解压运行 `midisplayd.exe`（无头服务引擎 + 轻量托盘）或 `midisplay.exe`（命令行工具）即可。
- **应用内更新**：在 **设置 → 通用与快捷键 → 软件更新** 或终端执行 `midisplay update install --yes` 一键原地升级。

> 多机协同请保持局域网互通并放行专用网络防火墙；如需跨屏操作管理员权限窗口，请在设置中开启「以管理员权限自启」。

---

<details>
<summary>从源码构建与打包</summary>

需要 Visual Studio 2022（C++ 桌面开发）与 Windows 11 SDK `10.0.22621`。

```powershell
cd windows
.\build.ps1                    # Release x64（windows\build\Release\）
.\package.ps1                  # 安装程序与便携 ZIP（需 PowerShell 7 + Inno Setup 6.3+）
```

底层架构详情请参阅 [技术文档](../docs/TECHNICAL.md)。

</details>

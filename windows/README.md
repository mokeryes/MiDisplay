# MiDisplay for Windows

MiDisplay 的原生 Windows 客户端，常驻桌面右下角系统托盘，提供与 macOS 一致的简洁光学界面与三大核心能力：**实景光学屏幕校准（单机 / 跨机通用）**、**多机跨屏键鼠与并行拖拽传文件**，以及 **任意外接显示器控制**（完整保留 Redmi 显示器 G Pro 27U 无线深度控制）。

<p align="center">
  <img src="../docs/images/windows-panel.png" alt="MiDisplay Windows 控制面板" height="360">
  &nbsp;&nbsp;&nbsp;
  <img src="../docs/images/windows-settings.png" alt="MiDisplay Windows 设置界面" height="360">
</p>

---

## 核心体验一览

| 使用场景 | Windows 版体验 |
|---|---|
| **实景光学屏幕校准** | 全屏光学标尺与激光参考线直接沿屏边对齐，单机多屏与跨机桌面通用；解绑、重启或休眠唤醒后完整保留本机排列 |
| **跨设备键鼠穿越** | 按住 `Ctrl+Alt` 滑过校准边缘即控对端电脑（支持 `Win ↔ Mac`、`Win ↔ Win`）；自动应对系统 UAC 弹窗避免光标卡死，本机点击/拖拽零误触 |
| **跨设备并行传文件** | 拖拽文件/文件夹跨屏松手直传目标目录，也支持复制粘贴；多任务并行不互卡，悬浮进度胶囊支持单任务暂停/继续/取消，同名文件自动编号防覆盖 |
| **通用外接屏控制** | 开箱调节任意支持 DDC/CI 的外接显示器亮度、音量与信号源；键盘音量键连按加速并随鼠标屏幕生效 |
| **异机分屏自动避让** | 双电脑共用屏幕时，切给对端的屏幕自动暂时从本机收起，杜绝鼠标滑进看不见的幽灵屏，退出或切回后自动恢复 |
| **Redmi G Pro 27U 无线增强** | 开箱内置全部组件，支持蓝牙断网直连 + Wi-Fi 双通道、画面模式、MiniLED 控光与接口桌面剪影标识 |
| **轻量驻留与一键升级** | 平时仅驻留轻量托盘进程（内存占用 < 10 MB），点击即开界面、关闭自动回收；支持应用内一键原地升级 |

---

## 运行环境

- `Windows 10 1809` 或更高 / `Windows 11`（64 位 `x64`）
- **通用控屏与单机校准**：开箱即用，无需额外依赖。
- **多机协同**：两台电脑处于同一局域网（建议放行专用网络防火墙）；如需跨屏操作管理员权限窗口（如任务管理器），可在设置中开启「以管理员权限自启」。
- **Redmi G Pro 27U 无线控制**：蓝牙直连需具备蓝牙适配器，Wi-Fi 通道需显示器开启「ADB 调试」并与电脑同局域网。

---

## 下载、安装与升级

- **推荐（安装程序）**：从 [GitHub Releases](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplay-*-Windows-x64-Setup.exe`，双击直接安装或覆盖升级——安装到当前用户目录，**无需管理员权限**，自动保留原有配置与开机自启设置。
- **便携版**：下载 `MiDisplay-*-Windows-x64.zip` 解压后运行 `MiDisplay.exe` 即可。安装包与便携包均已内置全部运行库与配套工具，无需额外安装任何环境。
- **应用内升级**：已安装版本可在 **「设置 → 通用与快捷键 → 软件更新」** 中一键原地升级。

---

<details>
<summary>开发者：从源码构建与打包</summary>

需要 Visual Studio 2022（「使用 C++ 的桌面开发」工作负载）与 Windows 11 SDK `10.0.22621`。首次构建会自动还原 Windows App SDK 依赖（仅首次需要）。

```powershell
cd windows
.\build.ps1                    # 构建 Release x64（产物在 windows\build\Release\）
.\build.ps1 -Configuration Debug
```

生成安装包与便携 ZIP（需安装 Inno Setup 6.3+ 并使用 PowerShell 7）：

```powershell
.\package.ps1                  # 自动读取根目录 VERSION.txt 版本号，输出至 windows\dist\
```

如需在修改矢量源码后重新生成 Windows 图标：

```powershell
python tools\make_icon.py
```

底层双进程架构、Soft KVM 引擎、文件流调度与混合云端发布详情请参阅 [技术文档（docs/TECHNICAL.md）](../docs/TECHNICAL.md)。

</details>

# 桌面端并行开发

本轮桌面整合从 `dev` 的 `8733b17` 开始，先合入业务快照 `e37792f`，再合入 Rust / GPUI 界面 `156c680`，得到首个共用基线 `50b6f47`。界面和操作路径见 [玻璃界面与物理工作台](LIQUID-GLASS.md)。早期 G0–G9 文档里的分支名仅用于追溯历史。

| 分支 | 工作范围 | 验收重点 |
| --- | --- | --- |
| `codex/desktop/integration` | 共用 Rust 视图、状态、协议和跨端合并 | 共享回归测试、双端构建、同一提交的验收记录 |
| `codex/desktop/macos` | AppKit 窗口、菜单栏、Metal、macOS 宿主 | 本地双架构、稳定签名、权限与覆盖安装 |
| `codex/desktop/windows` | Windows 宿主、托盘、Direct3D、打包 | MSVC、着色器、安装与驻留测试 |

## 合入顺序

1. 在对应工作树开发。两个平台共用的改动先提交到 integration。平台改动在平台分支验证后合入 integration，随后两个平台快进到已整合的提交。如有未合入开发，先检查差异，保留平台提交。
2. 另一开发线独立推进。按需求审查新修复及其依赖，单独移植并记录来源。涉及协议、命令、构建脚本和宿主桥接的变化要同时检查两端。
3. 验收时核对三个分支的提交和 CI 的 head SHA。确认通过后才将 integration 送回 `dev`。正式发布沿用仓库的发布流程。设计归档留在本地。

## 验证

### 工作台与跨机识别

- 控制中心标题栏不显示刷新和快捷面板按钮。检查窗口拖动、检查器、系统托盘入口及刷新快捷键仍可用。桌面总览不显示识别按钮，Windows 总览也不显示「全部开启」。macOS 仍可在存在已关闭的物理屏时全部开启。
- 在两台电脑上各接一块独有屏，再共同连接一块外接屏。将共享屏保留在对端输入，从「工作台 → 空间排列」点「识别屏幕」。本机独有屏和共享屏应同时显示发起端的编号和名称，对端独有屏不弹卡。交换发起端再测一次。记录实际看到的识别卡，发送成功不代表对端已经绘制。
- 覆盖同型号双屏、已拆分的屏幕，以及本机系统暂时没有显示器句柄但有已确认接线的情况。只按物理端点匹配。识别期间保持信号源、亮度、电源和排列不变。
- 两端在已配对控制连接的 `TopologyHello` 中声明 `supportsDisplayIdentify`。只有当前连接支持时才发送 `0x18`，其中 `targets` 最多 32 项，每项包含接收端的 `displayKey`、发起端的 `number` 和 `name`。接收端复核共享关系和唯一活跃外接屏，禁止广播或转发。旧版本或断线时保留本地识别，远端占用的屏幕无法联动时提示用户。
- 用名称旁的铅笔改名。核对重启后名称、总览、检查器、空间排列、连接拓扑、快捷面板与识别卡。总览名称列只显示名称，规格保留在检查器。保持设备已连接，锁定和解锁指针，工作台、快捷面板与协同页的键鼠共享开关应同步关闭和开启。
- 双机均升级后，用两台已配对电脑和两块同型号、已确认合并的外接屏验证名称同步。让两块屏分别保持当前输入，先从 Windows、再从 Mac 改名，覆盖本机和对端持有画面的情况。在另一台电脑直接核对工作台名称，复核离线改名后重连、重启后的结果。另一组、内置屏、信号源、布局坐标及音频路由应保持不变。仅通过型号推断的屏幕仍使用本机名称。
- 共享名称使用 `0x11` 物理拓扑中合并组的可选字段 `sharedName` 和 `sharedNameUpdatedAtMs`。主动改名时 `sharedNamesOnly=true`，接收端只合并名称。重连时即使接线版本相同或过旧也按组比较名称时间，同毫秒取 UTF-8 字节序较大的名称。Windows 升级时仅对两端接线明确且未命名的持久组导入本机别名，优先级低于手动改名。旧版可忽略这些字段，`0x18` 识别卡上出现新名称也不能证明对端已保存。

### 音频路由

- 单独设置 `MIDISPLAY_AUDIO_CHECK=1` 运行 `glass_check`。检查两种材质、明暗主题、单机与双机、翻页、空状态、设备菜单、旋钮、检查器及异常提示。再单独用 `MIDISPLAY_RESIZE_CHECK` 的 `glass-audio`、`glass-dark-audio`、`soft-audio`、`soft-dark-audio` 复核调窗。每次使用独立的 `MIDISPLAY_G2_SNAPSHOTS` 输出目录。
- 在两端用相同版本实测。检查窄窗遮罩、Esc 和 Tab、并排检查器的独立滚动、设备热插拔与焦点、托盘和工作台联动。可控音频环境下另查真实混音、麦克风分发与本机校准，离屏命令检查不代表实际发声或采集。

### 构建与回归

- 共享界面在 `ui-gpui` 下运行 `cargo test --release --locked --lib --features snapshots`。在 Mac 上设置 `MIDISPLAY_G2_SNAPSHOTS` 为独立输出目录，运行 `cargo run --release --locked --features snapshots --example glass_check`。检查输入、明暗外观与降低透明度。
- macOS 在仓库根目录运行 `./test.sh`、`./build.sh`。对应用执行 `codesign --verify --deep --strict build/MiDisplay.app` 及 `codesign -dr - build/MiDisplay.app`，检查稳定签名要求不含 `cdhash`，并核对主程序与内置 adb 的双架构。
- Windows 在 Mac 预检可用 `./scripts/test-windows-portable-macos.sh` 与 `python3 scripts/check-glass-hlsl.py`。推送后以 `gh workflow run release-windows.yml --ref codex/desktop/windows` 手动触发分支构建。下载该次运行的安装包和便携包，核对提交与校验和。
- 实机验收单独记录屏幕型号、读到的真实接口、切换前后信号源及恢复结果。还需覆盖多屏同名、显示器重连、跨机键鼠、音频路由、高 DPI 和系统降低透明度。截图和 CI 不能证明物理信号源已切换。

# MiDisplay 的玻璃界面与物理工作台

控制中心和快捷面板共用一套 Rust / GPUI 视图与输入逻辑。macOS 由 AppKit 管理系统窗口、状态栏和设备会话，Windows 由 C++ 宿主管理托盘、窗口与设备服务。两端使用原有业务命令、权限、持久化和升级路径。正常启动时先建立空会话，等待宿主上报，截图样例仅在 `snapshots` 测试入口启用。

## 操作路径

- **菜单栏与托盘**　面板只有「屏幕」与「剪贴板」两个标签，点 MiDisplay 打开控制中心。每台外接屏的信号源纵向排列，勾选当前输入。分辨率等参数放在详情中。保留亮度、电源、音量与键鼠共享，混音器从屏幕页进入。屏幕较多时中段可滚动。
- **工作台**　侧栏统一使用「工作台」入口。顶部可切换桌面总览、连接拓扑和空间排列。总览画布展示本机连接的物理屏幕，表格按位置排序，编号与快捷面板对应。可展开「其他显示器」查看远端、离线和虚拟屏幕。未读到亮度时显示状态，保留最后一块屏幕的关屏保护。
- **[单屏检查器](../../ui-gpui/src/live/desk/manager.rs)**　点总览中的屏幕图或序号选中屏幕，点名称或双击屏幕图打开详情。macOS 与 Windows 在所有窗口宽度下都使用右侧 320 点浮动卡片，保持桌面画布和表格原位。卡片从屏幕名称和编辑操作开始，保留智能控制和规格。接线关系统一在连接拓扑中查看。Esc 先关闭弹出菜单，再收起卡片。点画布空白也可收起。原生屏幕管理入口沿用原页面编号，直接打开检查器。
- **智能屏幕**　单屏浮窗优先显示当前屏幕可用的画面控制和本机连接设置。蓝牙与无线 ADB 可独立使用。扫描、部署与修复按需展开。仅对端识别的屏幕不显示本机配对开关。屏幕断开时收起失效的控制，禁止将操作转给另一块同名屏。
- **工作台信号源**　每块可切换的屏幕使用独立的[玻璃下拉菜单](../../ui-gpui/src/live/desk/sources.rs)。设备名与接口分列，可点开后选择，也可按住滑到目标后松开。键盘聚焦后按空格打开，用上下方向键浏览、回车确认、Esc 取消。点击菜单外、失去窗口焦点或拓扑改变会取消选择。勾选状态取自宿主回报，未确认时不预选。固定输入与内置屏仅显示状态。
- **[连接拓扑](../../ui-gpui/src/live/topology.rs)**　所有屏幕纵向排列，每块屏幕独占一行。按已知比例绘制屏幕，列出可用的分辨率、尺寸，每个实测接口单独对齐对应电脑。当前信号源有勾选标记。空间不足时，接口移到屏幕信息下方。保留疑似同屏的确认、撤销合并和拆分。拆分已确认的同屏组合后，按原来的两条接线重新询问。若一侧暂未上报，仅在另一侧的卡片上标明上次连接的电脑和接口，不增加虚拟屏幕或可操作接口。
- **空间排列**　沿用原有排列、撤销和校准流程。校准入口依赖宿主返回的校准能力。
- **音频路由**　默认使用全宽混音器。输出设备和麦克风共用矩阵、旋钮两种视图。矩阵只展示在线主机，单机保留原协议槽位。点按设备图标切换静音，点按输出名称选中设备。每行的更多菜单只断开该输出的所有来源。下方显示实时输出或麦克风分发状态。
- **音频设置**　从标题栏打开，所有宽度都在右侧浮动。打开和关闭时混音器与提示条保持原位。关闭时收起诊断信息。Esc 优先关闭设备菜单，再关闭检查器。校准按本机输出身份判断，过程中及异常提示在混音器内可见。
- **设备与协同**　按设备身份合并已连接和信任记录。仅名称相同的设备分别显示，断开与移除信任仍是不同的操作。键鼠共享集中在同名标签页。
- **跨设备传输**　剪贴板与文件任务共用一份可筛选列表。托盘复用剪贴板条目及待粘贴操作。显示来源设备、时间、缩略图或类型图标。只有可复用的文本和原始图片显示复制操作，历史文件名不能用于再次请求远端文件。
- **历史范围**　两端只观察通过原有共享检查的事件，各自保留最近 10 条剪贴板记录，单条可再次复制的正文上限为 2 MiB，更大的共享内容只显示摘要或预览。切换配对对象或关闭共享时移除剪贴板缓存。清空只作用于本机。文件索引未提供媒体内容时显示类型图标，接收完成后从本机文件生成预览。缩略图按需异步生成，单张编码后上限 4 KiB。禁止为预览主动请求文件或改变同步协议。
- **设置**　通用设置、快捷键、外观与主题、通知与浮层、权限与诊断、关于。分组仅改变呈现方式，保留全部 12 个原生页面编号和宿主跳转。

## 屏幕数据

1. [macOS](../../macos/Sources/GPUI/Arrangement.swift) 与 [Windows](../../ui-gpui/windows/bridge_arrangement.hpp) 将已匹配的坐标传给 GPUI。`desktopUm` 是四个带符号整数，依次表示 x、y、宽、高，单位为微米。按统一缩放系数适配窗口，支持负坐标、屏幕旋转及重叠。
2. [工作台](../../ui-gpui/src/live/desk.rs) 优先使用有效的已校准矩形。无坐标时，按物理尺寸单独放置并标明示意。只有像素数据时仅展示宽高比，不计算虚构的英寸。无尺寸也无分辨率时保留列表项。
3. 拓扑只列 `detected` 接口。快捷切换还需有主机归属，并受 `canActivate`、当前信号源、硬件能力和待处理请求约束。单独的历史确认记录不会变成新接口。没有拓扑时采用宿主的显示器信息。手动配置位于硬件选项中。
4. 设备状态从宿主快照更新。切换请求携带会话、代次、目标标识和请求号。面板和控制中心复用同一条命令通道。缺少状态时可重新检测。

## 两套内置主题

在「设置 → 外观与主题」切换。选择保存在既有外观偏好中，深浅模式和浮雕强度各自独立。工作台和快捷面板共用同一个主题选择，切换不改变页面编号、设备映射或控件命令。

| 部位 | Liquid Glass | 混合新拟态 |
| --- | --- | --- |
| 窗口、侧栏和信息卡片 | 绿色环境光、玻璃导航和稳定内容底色 | 石板灰不透明底色，信息卡片保持平面 |
| 按钮、分段选择和菜单 | 浮动透镜、光泽与折射 | 左上亮边、右下暗边，按下或选中时内凹 |
| 滑杆、开关和音频旋钮 | 透镜把手随拖动抬升 | 实体圆形把手和凹槽，浮雕强度 0–100% |
| HUD、通知和屏幕校准 | 浮动玻璃控件 | 实色控件，保留刻度、亮度进度和接缝标线 |

[材质选择](../../ui-gpui/src/material.rs) 用 `Finish` 表示控件用途。仅玻璃分支向 GPU 发送光学标记。新拟态直接绘制实色面和方向阴影，设置页的玻璃样本只作静态示意。玻璃通知与 HUD 跟随深浅模式，macOS 同步切换背景模糊外观。新拟态或降低透明度时移除系统模糊。高对比度下关闭浮雕，保留边界、文字和状态提示。

离屏检查使用同样的设备数据成对渲染。文件名前缀 `soft-` 表示混合新拟态，日志中的 `requests` 为该帧申请玻璃材质的次数。测试会检查新拟态和系统降低透明度模式下该计数为零，并核对正常玻璃工作台确实调用玻璃材质。

## 设计与实现

- 将常用操作保留在顶层。控制中心可以收起侧栏，窗口缩小时优先保留控件点击范围。macOS 保留可拖动标题区域及系统红绿灯。参阅 [Apple 布局指南](https://developer.apple.com/design/human-interface-guidelines/layout) 与 [菜单栏指南](https://developer.apple.com/design/human-interface-guidelines/the-menu-bar)。
- 延续 Swift / [UiUi](https://github.com/ktiays/UiUi) 样机的高光、折射和按压反馈。绿色标记选中项和主要动作，同时用勾选、文字和位置表达状态。侧栏、工具层、弹出菜单、分段选择、滑块、开关和 HUD 使用有区别的材质，长文本和数据行保留稳定底色。参阅 [Apple 材质指南](https://developer.apple.com/design/human-interface-guidelines/materials) 与 [Microsoft Acrylic](https://learn.microsoft.com/en-us/windows/apps/design/style/acrylic)。
- [指针交互](../../ui-gpui/src/gesture.rs) 区分连续调节与松手提交，跟踪裁剪区域及设备变化。参阅 [Google 滑块交互](https://developer.android.com/develop/ui/compose/components/slider)。
- [材质实现](../../third_party/glass/README.md) 使用原生 Metal 和 Direct3D 11 后端，共用光学计算。仅采样当前应用窗口内已经绘制的像素。窗口外内容由系统合成，不采集桌面。高对比度或关闭透明效果时采用实色，减少动态效果时收敛动效。无需 WebView 或 UiUi 运行时。

## 构建和复验

在仓库根目录执行。保留项目约定的证书优先级、版本号及覆盖安装方式。

### macOS

准备 Swift 命令行工具、Rust 1.100.1、两种 Darwin 目标及项目的 APK 和 adb 资源。生产构建不启用 `snapshots`。先从菜单栏退出已运行的 MiDisplay，再打开新包。应用有单实例保护。

```sh
./test.sh
./build.sh
codesign --verify --deep --strict build/MiDisplay.app
codesign -dr - build/MiDisplay.app
lipo -archs build/MiDisplay.app/Contents/MacOS/MiDisplay
open build/MiDisplay.app --args --center
```

核对稳定签名的指定要求中没有 `cdhash`，主程序和内置 adb 都包含 arm64、x86_64。打包使用 `./scripts/package-pkg.sh`。独立验证界面可运行下列命令，测试数据不会传给真实设备。

```sh
cargo +1.100.1 test --manifest-path ui-gpui/Cargo.toml --locked --release \
  --target aarch64-apple-darwin --lib --features snapshots
MTL_DEBUG_LAYER=1 MIDISPLAY_G2_SNAPSHOTS="$PWD/build/glass-check" \
  cargo +1.100.1 run --manifest-path ui-gpui/Cargo.toml --locked --release \
  --target aarch64-apple-darwin --features snapshots --example glass_check
./scripts/test-windows-portable-macos.sh
python3 -B scripts/check-glass-hlsl.py
```

最后一条需要 glslc。它检查 HLSL 到 SPIR-V 的编译。Windows 交付仍需检查 FXC 产物和 Direct3D 11 运行情况。

### Windows x64

使用 PowerShell 7、VS 2022 C++ x64 工具及 VC143 CRT、含 FXC 的 Windows SDK、Rust stable 和 1.100.1 的 MSVC x64 工具链，以及 Inno Setup 6.3 或更高版本。保留仓库相对路径，清除自定义 `CARGO_TARGET_DIR` 和旧 `GPUI_SHADERS_DIR`。将匹配版本的签名 APK 放到 `windows\Assets\MiDisplayBLE.apk`。首次还需下载构建依赖和 adb。

```powershell
.\windows\build.ps1 && .\windows\package.ps1
```

完整构建包含 Rust 核心、GPUI、托盘宿主和输入服务。产物位于 `windows\dist`。单独检查 UI 与桥接可执行 `.\ui-gpui\windows\build.ps1 -RunTests`。正式版应在 Windows 上编译 18 个着色器入口并检查实际画面、缩放、窗口、安装及升级。

### 硬件验收

- 两端各核对竖屏、超宽屏、同型号多屏、离线、热插拔及缺失尺寸。更改映射后检查快捷面板、工作台和拓扑对应一致。
- 在可恢复的测试台上依次检查切源、调光、软关闭与唤醒、合并与拆分、键鼠跨屏和对端音频。保留至少一个可用的本地输入和恢复路径。
- 验证 100% 与高 DPI 下的命中范围、键盘焦点、面板点击外部关闭、窗口最小化与恢复、连续开关、减少透明度、增强对比度和减少动态效果。

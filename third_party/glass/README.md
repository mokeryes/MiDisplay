# MiDisplay 的 GPUI 玻璃渲染

MiDisplay 沿用 Swift Gallery 原型的材质和交互。macOS 14 及以上在原生模块可用时，由 [UiUi 和 IPR](../../ui-gpui/src/gallery.rs) 绘制滑块和开关，GPUI 接收渲染结果并处理输入。Windows、macOS 13 以及无法加载原生模块的 Mac 使用共享着色器。面板、侧栏、按钮、分段透镜和标签在两端共用以下光学实现。所有路径只取样应用内已绘制的内容，不读取桌面、壁纸文件或其他窗口。

共享光学函数改编自 [UiUi 材质参数](https://github.com/ktiays/UiUi/blob/cc7b613f82dde62bb85c1a22a30fcf6f7c1825db/Source/Glass/GlassMaterialProvider/GlassMaterialProvider.cpp) 和 [IPR 着色器](https://github.com/ktiays/IPR/blob/76ece46c9291313af4d88670a339e20ab226c6bd/Source/Platform/Metal/Shaders/GlassBackground.metal)。两者均按 MIT 许可使用，版权归 ktiays 所有，见 [许可文本](../../THIRD_PARTY_LICENSES.md)。为适配 GPUI 的局部底图和 D3D11，采用单次绘制的有界采样近似多级模糊，并保持文字在镜片上方清晰显示。宽模糊、背景混色和色散与原生多阶段渲染会有差异。

## 来源与修改范围

两个后端取自 [Zed GPUI](https://github.com/zed-industries/gpui) 的 crates.io 发布包。两份包内的 `.cargo_vcs_info.json` 均指向提交 `531fd5df2f7fb9c6f8406f885c5254dfa5755ba9`。下表给出原始 `.crate` 文件的 SHA-256。

| 发布包 | SHA-256 |
| --- | --- |
| [gpui_platform_apple 0.3.0](https://crates.io/crates/gpui_platform_apple/0.3.0) | `40c66e5c761edd470af0006b280667165bc660767e4baf1f426eed6315ee7c52` |
| [gpui_renderer_d3d11 0.3.0](https://crates.io/crates/gpui_renderer_d3d11/0.3.0) | `45d177a9bb51b2ce8ec40209b89bee463d9571e4cb6844546ee8455512e07447` |

每个后端只修改 `build.rs`、渲染器和着色器，文件首行注明 MiDisplay 的修改。保留 [Apple](../gpui_platform_apple/LICENSE-APACHE) 和 [D3D11](../gpui_renderer_d3d11/LICENSE-APACHE) 两份原始 Apache 2.0 许可证。应用随附的 [THIRD_PARTY_LICENSES.md](../../THIRD_PARTY_LICENSES.md) 包含完整许可文本。

- [Metal](../gpui_platform_apple/src/metal_renderer.rs) 在一个命令缓冲区中结束当前绘制，局部复制至可复用的私有纹理，再加载已有颜色继续合成。[构建脚本](../gpui_platform_apple/build.rs) 依据应用的锁文件和当前目标生成 GPUI 绑定，将共用光学函数嵌入 [MSL](../gpui_platform_apple/src/shaders.metal)。
- [Direct3D 11](../gpui_renderer_d3d11/src/directx_renderer.rs) 在相同位置执行 `CopySubresourceRegion`，以着色器资源视图读取底图。[构建脚本](../gpui_renderer_d3d11/build.rs) 使用 Windows SDK 的 `fxc.exe` 编译 [HLSL](../gpui_renderer_d3d11/src/shaders.hlsl) 及共用函数。

[ui-gpui](../../ui-gpui/Cargo.toml) 和 [mac-bundle](../../ui-gpui/mac-bundle/Cargo.toml) 是两个独立的 Cargo 工作区，均用 `[patch.crates-io]` 指向上述目录。更新 GPUI 时要同步复查两份锁文件、场景分批和圆角矩形拆分规则、顶点输入及混合状态。

## 材质与绘制顺序

1. [material.rs](../../ui-gpui/src/material.rs) 用纯色 HSLA 标记材质。`h=(432+kind)/1024`、`s=137/1024` 必须精确匹配，`l` 用浅色 0.875 或深色 0.375。对于类型 3，浅色取 `0.625 + 0.25 × lift`，深色取 `0.125 + 0.25 × lift`。抬升进度 `lift` 在 0 至 1 之间连续变化，0 与类型 2 完全相同。普通材质的 `a` 从 0.999 随 GPUI 的元素透明度衰减。类型 10 的浅色和深色分别从 0.80、0.84 开始，让系统合成的模糊背景透过卡片，文字与控件保持清晰。高对比度或减少透明度时直接返回普通实色。命中测试、手势和业务事件仍走 GPUI。
2. [plan.rs](plan.rs) 按 `Scene::batches()` 的实际顺序收集可见区域，恢复同一圆角矩形的中心和边缘半径，保留每段裁剪。互不相交的控件共享本帧底图。若中途绘制了与整个镜片相交的元素，下一块镜片重新取样，以便滑块能折射底下的轨道。含玻璃的帧跳过不透明矩形预绘制，防止前景提前进入底图。普通帧沿用 GPUI 原路径。
3. [optics.inc](optics.inc) 用圆角边界的距离和法线计算折射及方向高光。Regular 分别采样内侧折射、外侧边缘、固定的宽模糊填充以及大型表面的环境光。Clear 用于深底标签，仅使用轻微模糊和内侧折射。静止滑块不读取底图，抬起时直接取样下层轨道，宽分段透镜增加边缘色散。滤波时保留预乘颜色，最后输出直通 RGBA 给 GPUI 混合。每轴位移上限为 18 设备像素，滤波半径上限为 8，连同旋转采样和双线性插值落在 `plan.rs` 的 34 像素边界内。改变取样范围时须同时复查该边界。

| kind | 材质 |
| --- | --- |
| 0 | 普通胶囊按钮 |
| 1 | 内凹轨道 |
| 2 | 静止滑块 |
| 3 | 按下或拖动时抬起的透镜 |
| 4 | 侧栏 |
| 5 | 托盘面板 |
| 6 | 菜单与弹出层 |
| 7 | 图像上的深底标签 |
| 8 | 品牌绿主操作 |
| 9 | 薄荷绿选中背景 |
| 10 | 桌面通知、亮度与音量 HUD、应用内短提示 |

## 自测

从仓库根目录执行。macOS Apple Silicon 上先跑绘制计划的单元测试，再在有图形会话的机器上启用 Metal 调试层，渲染深浅色样例并检查输入事件。样例使用固定测试数据，命令不会发往真实设备。

```sh
cargo +1.100.1 test --manifest-path ui-gpui/Cargo.toml --release --locked \
  --target aarch64-apple-darwin --lib --features snapshots glass_plan_tests
MTL_DEBUG_LAYER=1 swift scripts/check-glass-metal.swift
python3 scripts/check-glass-hlsl.py
MTL_DEBUG_LAYER=1 MIDISPLAY_G2_SNAPSHOTS="$PWD/build/glass-check" \
  cargo +1.100.1 run --manifest-path ui-gpui/Cargo.toml --release --locked \
  --target aarch64-apple-darwin --features snapshots --example glass_check
```

绘制计划测试覆盖精确标记、窗口边界、分离控件共用底图、轨道与滑块重叠、圆角拆分及仅边缘重叠。Metal 脚本在本机 GPU 上以合成底图校验 11 类材质、深浅色、九档透镜抬升、透明度、绿轨折射和白字标签对比度。HLSL 脚本在安装了 Windows SDK 的环境中使用 FXC，其他环境可用 glslc 检查语法，后者无法验证 D3D11 的运行结果。离屏样例输出到 `build/glass-check`，含控制中心、快捷面板、HUD 和通知。检查调试层是否报告资源绑定或复制越界。

Windows x64 在配有 MSVC、Windows SDK 和 Rust 1.100.1 的 Developer PowerShell 中编译正式着色器和 UI 并运行桥接测试。

```powershell
.\ui-gpui\windows\build.ps1 -RunTests
```

非 Windows 主机的调试版 `cargo check` 可用空着色器占位，仅能检查 Rust 类型。正式运行需要对应版本的完整 `.cso` 文件与 D3D11 设备。

两端均应实机检查亮暗外观、跨 DPI 移动、缩放窗口与透明度偏好切换。将滑块拖过明暗交界，确认轨道随透镜位移、圆角中心与边缘无接缝、松手后恢复静止材质、文字等前景保持清晰。连续开关面板，检查没有上一帧残影或纹理持续增长。

## macOS 原生控件与动效回归

执行根目录的 `./build.sh` 时需要 Git、CMake、Ninja、Python 3 和支持 C++20 的 Apple 工具链。首次构建会把锁定提交下载到用户缓存。可用环境变量 `MIDISPLAY_UIUI_CACHE` 指定已准备好的缓存，目录下的 `source` 和 `source/External/IPR` 必须分别是 [构建脚本](../../macos/Gallery/build.sh) 指定的干净检出。构建时将 Metal 源码嵌入通用动态库，单独签名再签应用。macOS 13 的进程不会加载此库。

UiUi 在每个需要控件的窗口持有一个场景。GPUI 预绘制时收集可见开关和滑块，把它们排入一张小纹理。IPR 在自己的 Metal 队列完成写入后，GPUI 按原顺序裁剪并合成每个控件，保留菜单遮挡和滚动裁剪。镜片通过可分离的卡片底色采样轨道，透明区域合成时移除底色。静止控件复用纹理。主题切换或窗口关闭时释放场景。手势、快捷键、焦点、设备指令与设备状态均由原来的应用处理。

在 macOS 14 及以上、默认辅助功能设置下运行下面的测试。测试同时验证原生库已被使用、按住和回落、透镜内的绿轨和灰轨、深浅色外观及两套主题。移除 `MIDISPLAY_GALLERY_TEST_LIB` 后再运行可验证共享路径。测试库路径仅在启用 `snapshots` 的构建中有效。

```sh
MIDISPLAY_GALLERY_TEST_LIB="$(./macos/Gallery/build.sh)" \
MIDISPLAY_CHECK_MOTION=1 MTL_DEBUG_LAYER=1 MIDISPLAY_G2_SNAPSHOTS="$PWD/build/gallery-check" \
  cargo +1.100.1 run --manifest-path ui-gpui/Cargo.toml --release --locked \
  --target aarch64-apple-darwin --features snapshots --example glass_check
```

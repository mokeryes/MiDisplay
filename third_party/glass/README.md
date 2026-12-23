# MiDisplay 的 GPUI 玻璃渲染

这里是 MiDisplay 自有的 Rust 绘制计划和跨平台着色器。视觉参考为此前的 Swift / UiUi 原型。运行时由 GPUI 在当前窗口内完成合成，无需加载 UiUi 或读取桌面、壁纸及其他窗口的像素。透明窗口下方的系统内容由系统合成器处理，因此镜片只能折射 MiDisplay 已经绘制的内容。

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

1. [material.rs](../../ui-gpui/src/material.rs) 用纯色 HSLA 标记材质。`h=(432+kind)/1024`、`s=137/1024` 必须精确匹配，`l` 用浅色 0.94 或深色 0.16，`a` 从 0.999 随 GPUI 的元素透明度衰减。高对比度或减少透明度时直接返回普通实色。命中测试、手势和业务事件仍走 GPUI。
2. [plan.rs](plan.rs) 按 `Scene::batches()` 的实际顺序收集可见区域，恢复同一圆角矩形的中心和边缘半径，保留每段裁剪。互不相交的控件共享本帧底图。若中途绘制了与整个镜片相交的元素，下一块镜片重新取样，以便滑块能折射底下的轨道。含玻璃的帧跳过不透明矩形预绘制，防止前景提前进入底图。普通帧沿用 GPUI 原路径。
3. [optics.inc](optics.inc) 用圆角边界的距离和法线计算折射及方向高光。九次双线性采样在预乘颜色上做加权模糊，最后输出直通 RGBA 给 GPUI 混合。每轴位移上限为 18 设备像素，滤波半径上限为 8，连同旋转采样和双线性插值落在 `plan.rs` 的 34 像素边界内。改变取样范围时须同时复查该边界。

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
| 10 | 高可读性 HUD |

## 自测

从仓库根目录执行。macOS Apple Silicon 上先跑绘制计划的单元测试，再在有图形会话的机器上启用 Metal 调试层，渲染深浅色样例并检查输入事件。样例使用固定测试数据，命令不会发往真实设备。

```sh
cargo +1.100.1 test --manifest-path ui-gpui/Cargo.toml --release --locked \
  --target aarch64-apple-darwin --lib --features snapshots glass_plan_tests
MTL_DEBUG_LAYER=1 MIDISPLAY_G2_SNAPSHOTS="$PWD/build/glass-check" \
  cargo +1.100.1 run --manifest-path ui-gpui/Cargo.toml --release --locked \
  --target aarch64-apple-darwin --features snapshots --example glass_check
```

绘制计划测试覆盖精确标记、窗口边界、分离控件共用底图、轨道与滑块重叠、圆角拆分及仅边缘重叠。离屏样例输出到 `build/glass-check`，含控制中心、快捷面板、HUD 和通知。检查调试层是否报告资源绑定或复制越界。

Windows x64 在配有 MSVC、Windows SDK 和 Rust 1.100.1 的 Developer PowerShell 中编译正式着色器和 UI 并运行桥接测试。

```powershell
.\ui-gpui\windows\build.ps1 -RunTests
```

非 Windows 主机的调试版 `cargo check` 可用空着色器占位，仅能检查 Rust 类型。正式运行需要对应版本的完整 `.cso` 文件与 D3D11 设备。

两端均应实机检查亮暗外观、跨 DPI 移动、缩放窗口与透明度偏好切换。将滑块拖过明暗交界，确认轨道随透镜位移、圆角中心与边缘无接缝、松手后恢复静止材质、文字等前景保持清晰。连续开关面板，检查没有上一帧残影或纹理持续增长。

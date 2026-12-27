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

- 共享界面在 `ui-gpui` 下运行 `cargo test --release --locked --lib --features snapshots`。在 Mac 上设置 `MIDISPLAY_G2_SNAPSHOTS` 为独立输出目录，运行 `cargo run --release --locked --features snapshots --example glass_check`。检查输入、明暗外观与降低透明度。
- macOS 在仓库根目录运行 `./test.sh`、`./build.sh`。对应用执行 `codesign --verify --deep --strict build/MiDisplay.app` 及 `codesign -dr - build/MiDisplay.app`，检查稳定签名要求不含 `cdhash`，并核对主程序与内置 adb 的双架构。
- Windows 在 Mac 预检可用 `./scripts/test-windows-portable-macos.sh` 与 `python3 scripts/check-glass-hlsl.py`。推送后以 `gh workflow run release-windows.yml --ref codex/desktop/windows` 手动触发分支构建。下载该次运行的安装包和便携包，核对提交与校验和。
- 实机验收单独记录屏幕型号、读到的真实接口、切换前后信号源及恢复结果。还需覆盖多屏同名、显示器重连、跨机键鼠、音频路由、高 DPI 和系统降低透明度。截图和 CI 不能证明物理信号源已切换。

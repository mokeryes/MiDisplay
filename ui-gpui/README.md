# MiDisplay GPUI

macOS 和 Windows 的 GPUI 开发统一使用 `codex/gpui-ui`。两端开始工作前先同步 `origin/codex/gpui-ui`，跨平台改动在此分支集成。验收通过后按项目流程合入 `dev`。

## G9 Mac 开发版

仅供 Apple Silicon 实机验证。退出其他 MiDisplay 实例后再运行，操作会影响真实设备和偏好设置。构建前按下文安装工具链并准备稳定签名的 arm64 基线。

```sh
ui-gpui/macos/g4.sh
ui-gpui/macos/launch.sh --gpui
```

开发包沿用 `build/g4/MiDisplay.app` 路径。退出后可用 `ui-gpui/macos/launch.sh --native` 返回已安装版本。见 [G9 验收记录](../docs/gpui/G9.md)。

## G2 视觉样件

独立技术样件。现装软件继续运行，G2 的退出按钮只结束样件。参阅 [G2 验收记录](../docs/gpui/G2.md)。

## Mac 开发与测试

从仓库根目录运行。需要 Apple Silicon、Xcode 命令行工具、rustup、Python 3 和项目已有稳定签名证书。构建脚本验证基线应用，使用相同证书和独立标识签名。基线缺失时自动运行 arm64 构建。若基线只有临时签名，脚本会停止。

```sh
rustup toolchain install 1.100.1 --profile minimal --component rustfmt,clippy,llvm-tools
python3 docs/gpui/check.py
TEST_ARCH=arm64 ./test.sh
ARCHS=arm64 ./build.sh
ui-gpui/macos/build.sh
ui-gpui/macos/launch.sh --preview
```

菜单栏 G2 呼出和收起面板。可从面板打开控制中心、亮度浮层和标尺。手动标尺覆盖屏幕，可拖动验证定位，点击退出或等待 10 秒即可收起。退出样件后 `ui-gpui/macos/launch.sh --native` 选择已安装的 MiDisplay。默认路径也是原生应用。

在双屏桌面执行以下命令。冒烟测试会短暂显示测试窗口，只截取样件内容。可加 `--idle` 观察 10 分钟。构建与 verify.py 同时使用 `--stage` 可将包输出到 build/stage，避免改动正在采样的包。

```sh
python3 ui-gpui/macos/verify.py
python3 ui-gpui/macos/measure.py > build/measure.json
python3 ui-gpui/dependencies.py > build/dependencies.csv
clang++ -arch arm64 -std=c++20 -Wall -Wextra -Werror ui-gpui/windows/test.cpp -o build/protocol
build/protocol
cd ui-gpui
export PATH="$(dirname "$(rustup which --toolchain 1.100.1 rustc)"):$PATH"
export MACOSX_DEPLOYMENT_TARGET=13.0 CARGO_TARGET_DIR="$PWD/target/mac"
cargo fmt --check
cargo clippy --release --locked --target aarch64-apple-darwin --lib --tests --features snapshots -- -D warnings
cargo test --release --locked --target aarch64-apple-darwin --lib --features snapshots
```

## Windows x64

在安装 Windows SDK、fxc.exe、MSVC 和 rustup 的 VS x64 Developer PowerShell 执行。两块屏幕需处于扩展模式，测试期间保持前台窗口不变。脚本在 build/g2-windows 构建独立程序，不修改生产托盘。去掉 -Smoke 仍会编译并运行协议测试。

```powershell
rustup toolchain install 1.100.1 --profile minimal --target x86_64-pc-windows-msvc
.\ui-gpui\windows\build.ps1 -Smoke
```

验收时记录两次 UI 会话的 PID、各窗客户区和 DPI、颜色与透明效果、HUD 点击透传、标尺覆盖、驻留内存和退出状态。若任一会话报错或合计超标，保留原生入口，记录诊断。跨平台 Rust 检查无法验证 Windows 图形运行时。

G2 的 --showcase 参数从桌面概览打开。菜单栏左键或应用内 ⌘1 切换快捷面板，右键或 Control 点按打开预览菜单。Tab 与 Shift + Tab 移动焦点，空格或回车执行。状态菜单可返回现装版本。verify.py 还会生成 24 张渲染图，并在本进程窗口中执行按键测试。Windows 在编译后运行 build/g2-windows/G2.exe --preview 可进入独立托盘试验，退出后继续使用现装版本。

# MiDisplay GPUI G1

独立技术样件。现装软件继续运行，G1 的退出按钮只结束样件。参阅 [G1 验收记录](../docs/gpui/G1.md)。

## Mac 开发与测试

从仓库根目录运行。需要 Apple Silicon、Xcode 命令行工具、rustup、Python 3 和项目已有稳定签名证书。构建脚本验证基线应用，使用相同证书和独立标识签名。基线缺失时自动运行 arm64 构建。若基线只有临时签名，脚本会停止。

```sh
rustup toolchain install 1.100.1 --profile minimal --component rustfmt,clippy,llvm-tools
python3 docs/gpui/check.py
TEST_ARCH=arm64 ./test.sh
ARCHS=arm64 ./build.sh
ui-gpui/macos/build.sh
ui-gpui/macos/launch.sh --gpui
```

菜单栏 G1 呼出和收起面板。可从面板打开控制中心、亮度浮层和标尺。手动标尺覆盖屏幕，可拖动验证定位，点击退出或等待 10 秒即可收起。退出样件后 `ui-gpui/macos/launch.sh --native` 选择已安装的 MiDisplay。默认路径也是原生应用。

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

在安装 Windows SDK、fxc.exe、MSVC 和 rustup 的 VS x64 Developer PowerShell 执行。两块屏幕需处于扩展模式，测试期间保持前台窗口不变。脚本在 build/g1-windows 构建独立程序，不修改生产托盘。去掉 -Smoke 仍会编译并运行协议测试。

```powershell
rustup toolchain install 1.100.1 --profile minimal --target x86_64-pc-windows-msvc
.\ui-gpui\windows\build.ps1 -Smoke
```

验收时记录两次 UI 会话的 PID、各窗客户区和 DPI、颜色与透明效果、HUD 点击透传、标尺覆盖、驻留内存和退出状态。若任一会话报错或合计超标，保留原生入口，记录诊断。跨平台 Rust 检查无法验证 Windows 图形运行时。

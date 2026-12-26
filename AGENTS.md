# MiDisplay 项目开发与发布记忆（Project Rules）

## 1. macOS 免费稳定代码签名与免重授权规范（强制）

- **零付费前提（$0）**：本项目坚持免费构建与分发，不强依赖付费 Apple Developer Program。
- **严禁日常本机构建与正式发布静默退化为 ad-hoc 签名（`-`）导致 TCC 失效**：
  - macOS 27+ 中文系统已将「辅助功能（`ACCESSIBILITY`）」更名为 **「设备控制和数据访问」**；macOS TCC 保存权限时依赖应用的 Designated Requirement（DR）。
  - `ad-hoc (-)` 签名的 DR 会退化为精确二进制哈希 `cdhash`，每次重编/发版都会迫使用户删除旧授权并手动重新添加。
- **`build.sh` 证书自动探测优先级**：
  1. 显式环境变量 `CODESIGN_IDENTITY`
  2. 本机有效的 `Developer ID Application` 证书（兼容未来升级）
  3. 本机有效的自签名证书 `MiDisplay Dev`（兼容旧名 `MonitorSwitch Dev`）
  4. 本机最新有效的 `Apple Development:` 证书（按 40 位 SHA-1 指纹精确选择，规避同名过期证书冲突）
  5. 仅在以上全无时回退 `ad-hoc (-)` 并打印明确警告
- **分层签名与稳定 Designated Requirement**：
  - 先独立签名内置可执行文件 `Contents/Resources/adb`，再独立签名主包 `build/MiDisplay.app`（禁止对主包使用 `--deep` 叠加 `-r`，避免将主包 DR 误写到 `adb`）。
  - 使用 Apple 签发的 `Apple Development` 证书签名主包时，显式写入锚定 `subject.OU`（Team / Personal Team ID）的 DR，彻底不含 `cdhash`，且保证证书一年后免费续期时老用户授权仍不失效：
    `designated => identifier "com.midisplay.app" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = "<OU>"`
  - 每次修改签名或构建流程后，必须验证 `codesign --verify --deep --strict build/MiDisplay.app` 且稳定签名下 `codesign -dr - build/MiDisplay.app` 不含 `cdhash`。
- **免费证书辅助工具**：
  - `./scripts/setup-signing.sh local-cert`：生成 10 年有效期本机自签名代码签名证书 `MiDisplay Dev`。
  - `./scripts/setup-signing.sh export-ci`：将本机有效证书安全导出为 `.p12` 并给出 `gh secret set` 命令，供 `.github/workflows/release.yml` 免成本自动签名。

## 2. macOS 免卸载直接覆盖升级规范（强制）

任何新版本交付都必须支持**无需先卸载旧软件即可直接覆盖安装**：
- **应用内一键自动更新**（`macos/Sources/Core/AppUpdater.swift` + `UpdateChecker.swift`）：在「设置 → 通用与快捷键 → 软件更新」内自动下载 `.zip`、校验 `SHA256SUMS.txt` 与 `codesign --verify --deep --strict`、拦截签名退化（稳定签名 → `ad-hoc` 弹窗提醒）、启动脱离进程的更新脚本，调用 `NSApp.terminate(nil)` 优雅退出（确保 `applicationWillTerminate` 恢复软关闭屏幕）后同卷原子备份/替换并自动重启（失败自动回滚）。
- **GitHub Release `.pkg` 安装包**（`scripts/package-pkg.sh` + `scripts/release-macos-local.sh`）：随 `.zip` 同步发布 `MiDisplay-<version>-macOS.pkg`，禁用 `BundleIsRelocatable`，内置 `preinstall`（优雅退出运行中的旧实例）与 `postinstall`（清理 quarantine 并自动重启新版）。
- **本地 `./install.sh`**：优雅等待旧进程退出，同卷暂存并原子备份/替换 `/Applications/MiDisplay.app`（失败自动回滚）。

## 3. UI 设计与兼容底线

- 永久保留根目录 [DESIGN.md](DESIGN.md)，所有平台图形化界面均须遵循其 Liquid Glass / 单色极简规范（禁用 `#0071E3`/`#007AFF` 蓝与 Emoji，严禁使用 Apple 商标或原业务素材）。
- macOS 应用须保持 `-target arm64-apple-macos13.0`（及 `x86_64`）纯 `swiftc` 无 Xcode 工程直编，高版本 API 必须使用 `#available` 守卫。

### 3.1 Codex 桌面端体验定稿与回归要求（macOS / Windows 双端强制）

以用户验收的 `f1f1807` 为体验基准。`codex/desktop/integration`、`codex/desktop/macos`、`codex/desktop/windows` 的后续开发均须遵守以下三项标准。新增页面和控件同样适用。

1. **保持窗口调整流畅。** 连续拖动窗口边缘和四角、快速往返调整时，内容须跟随窗口更新，操作保持响应，不得出现明显卡顿、冻结、闪烁或残影。拖动期间可暂时简化装饰效果，停止后须自动恢复完整材质与动效，无需额外输入，不得出现二次布局跳变。
2. **采用自适应布局。** 同一系统缩放和用户设置下，调整窗口大小须保持字号、图标、展开的侧栏宽度、控件尺寸与点击区域稳定，禁止整页等比缩放。优先调整列宽、间距和可用内容区。小窗口允许滚动，操作须可达。桌面预览须按统一比例适配并限制放大，保持显示器宽高比、方向和相对位置。跨屏时遵循系统 DPI 变化。
3. **保留双主题视觉表现。** Liquid Glass 保留玻璃层次、光泽与折射，混合新拟态保留实色表面、方向阴影与凹凸反馈。两套主题均须保持定稿的绿色重点色、文字对比度和交互状态，分别验证浅色与深色。遵循系统辅助功能设置，禁止以永久关闭材质或混用两套主题换取性能。详见[双主题与交互规范](docs/gpui/LIQUID-GLASS.md)。

凡可能影响上述体验的改动，**须在 macOS 和 Windows 分别验证同一候选提交**，并按平台记录结果。

- **在实机上使用 Release 构建**，覆盖最小、常用和大窗口尺寸，检查连续横向、纵向、对角调窗及最大化与还原。重点检查工作台、空间排列和受影响页面，复核长设备名、信号源菜单、滑块、开关及托盘快捷面板的显示与操作。具备不同 DPI 的多屏环境时加测跨屏移动。
- 按[桌面端验证说明](docs/gpui/CODEX-DESKTOP.md)运行 GPUI 测试与 `glass_check`，各次运行使用独立的 `MIDISPLAY_G2_SNAPSHOTS` 输出目录。先仅启用 `MIDISPLAY_TONE_CHECK=1` 对比四种外观，再将 `MIDISPLAY_RESIZE_CHECK` 分别设为 `glass`、`glass-dark`、`soft`、`soft-dark`，核查连续调窗时的控件密度及停止后的恢复状态。
- **对比基准与候选版本**时，须保持硬件、缩放、数据和调窗轨迹一致，记录耗时中位数、P95 和测量口径。不得将场景准备或图像读回耗时换算为实测帧率。
- 记录提交、平台、渲染设备、刷新率、缩放比例及三项结论，附测量日志或对照截图。**发现退化须修复并复验通过后方可验收。** 缺少实机或测试环境时须标明未验证项，禁止仅凭编译、截图或 CI 成功宣称双端回归通过。

## 4. 双端混合发布工作流规范（Mac 本地构建 + Windows/APK 云端构建，强制）

为彻底规避 GitHub 免费托管 `macos-15`（Apple Silicon `arm64`）节点池高峰期 15 分钟排队超时失败，本项目统一采用 **「方式一：Mac 本地构建上传 + Windows/APK 云端自动构建」** 作为标准发版流程：

- **禁止恢复 `macos-15` 自动触发**：
  - `.github/workflows/macos-ci.yml` 与 `.github/workflows/release.yml` 仅保留 `workflow_dispatch` 手动触发作为无本地 Mac 时的应急兜底，**严禁**恢复 `push` / `pull_request` / `tags` 自动触发去抢占云端 `macos-15` 节点。
  - 日常修改 macOS 代码后，直接在本机运行 `./test.sh` 与 `./build.sh` 验证。
- **云端自动流水线职责**（`.github/workflows/release-windows.yml` + `.github/workflows/android-ci.yml`）：
  - 推送 `vX.Y.Z` 标签时，云端仅调度秒分配的 `ubuntu-latest`（用仓库 Secret 固定密钥签名产出 `MiDisplayBLE-<version>.apk` 与 `release-ble-assets` 制品）和 `windows-2022`（编译自包含 WinUI 3 `Setup.exe` + 便携 `.zip`、跑完安装与驻留内存冒烟测试后自动发布/追加到同一 GitHub Release）。
- **标准发版操作步骤**（由本机一键脚本 `./scripts/release-macos-local.sh` 驱动）：
  1. 同步更新 `VERSION.txt`、`windows/Version.h`（及 `windows/installer/MonitorSwitch.iss` 默认兜底版本号）并提交。
  2. 在本机执行一键发布命令：
     `./scripts/release-macos-local.sh --push-tag --wait-windows`
  3. 该脚本会自动完成：
     - 校验双端版本号一致与 Git 工作区干净，打标签 `vX.Y.Z` 并推送 `main` + `vX.Y.Z` 触发云端构建；
     - 等待云端 `ubuntu-latest` 约 25 秒完成 `build-apk` 后，自动拉取并校验固定密钥签名的 `MiDisplayBLE-<version>.apk` 与设备端 JAR（无需本机配置 Android SDK 或密钥，且保证与 Windows 端内置 APK 签名 100% 一致）；
     - 自动缓存并校验 Google 官方通用架构（`arm64 + x86_64`）`adb`；
     - 在本机运行 `./test.sh` → `./build.sh`（使用本机钥匙串稳定证书签名，强制校验通用架构且 DR 不含 `cdhash`）→ `./scripts/package-pkg.sh` 生成 `.pkg`、`.zip` 与 `SHA256SUMS.txt`；
     - 自动创建或幂等合并上传 macOS 产物与说明到 GitHub Release `vX.Y.Z`，并等待云端 Windows 产物合流后输出全量 8 项资产清单；双端全量资产齐备后自动调用 `./scripts/prune-old-releases.sh` 仅保留最新 GitHub Release（保留全部历史 Git Tag）。
  4. 发版完成后，将 `dev` 同步对齐至 `main` 最新发布提交，并将本地工作区切回 `dev` 分支待命（若需更新本机 `/Applications/MiDisplay.app`，一并执行 `./install.sh`）。
- **GitHub Release 仅保留最新版本**：
  - `scripts/release-macos-local.sh`、`.github/workflows/release-windows.yml` 与 `.github/workflows/release.yml` 均在发布后幂等调用 `./scripts/prune-old-releases.sh`；仅当目标正式版 `vX.Y.Z` 已齐备双端 + APK 全量 8 项资产且不存在更高版本正式 Release 时，才自动删除旧版 GitHub Release，且严禁删除历史 Git Tag（保障版本里程碑与后续自动 Changelog 生成）。

## 5. 分支开发与测试规范（强制）

- **日常开发与测试一律从 `dev` 开始**：
  - 任何新功能开发、Bug 修复、方案对比试验（含派生临时特性分支或 Herdr Worktree 子分支）均须基于 **`dev`** 分支开展，**严禁直接在 `main` 分支上进行开发或测试提交**。
  - 临时特性分支验收通过后，先合并回 `dev` 并及时清理本地与远端临时分支，保持仓库常驻分支整洁（仅保留 `main` 与 `dev`）。
  - `main` 分支仅承载经用户在 `dev` 验证通过后的正式发版合并（`git merge --no-ff dev`）。

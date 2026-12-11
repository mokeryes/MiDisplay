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
- **GitHub Release `.pkg` 安装包**（`scripts/package-pkg.sh` + `.github/workflows/release.yml`）：随 `.zip` 同步发布 `MiDisplay-<version>-macOS.pkg`，禁用 `BundleIsRelocatable`，内置 `preinstall`（优雅退出运行中的旧实例）与 `postinstall`（清理 quarantine 并自动重启新版）。
- **本地 `./install.sh`**：优雅等待旧进程退出，同卷暂存并原子备份/替换 `/Applications/MiDisplay.app`（失败自动回滚）。

## 3. UI 设计与兼容底线

- 永久保留根目录 [DESIGN.md](DESIGN.md)，所有平台图形化界面均须遵循其 Liquid Glass / 单色极简规范（禁用 `#0071E3`/`#007AFF` 蓝与 Emoji，严禁使用 Apple 商标或原业务素材）。
- macOS 应用须保持 `-target arm64-apple-macos13.0`（及 `x86_64`）纯 `swiftc` 无 Xcode 工程直编，高版本 API 必须使用 `#available` 守卫。

# M4 双端总门禁、异构审计、合规收口与自动出包验收报告

> **Mission**: `M4: dual-platform-gate` (`m-b257-dual-platform-gate`)  
> **目标分支**: `feat/gpui-rust-core`（严格止步于特性分支，**未合入 `dev` / `main`，未修改 `VERSION.txt`，未打任何发布 Tag**）  
> **日期**: 2026-12-21  
> **上游依据**: [GPUI_RUST_CORE_INTEGRATION_SPEC.md](../GPUI_RUST_CORE_INTEGRATION_SPEC.md) §6–§7、[AGENTS.md](../../AGENTS.md)、[DESIGN.md](../../DESIGN.md)

---

## 1. 异构 L4 只读深度审计与 P0/P1 清零汇总

在 `3p` 配额红区（`7D = 10.2%`）条件下，按 Herdr Workflow v3.0 路由规则启动双路独立 `--mode plan`（detached 只读快照 Worktree）L4 审计专家（`Gemini Carbon (High)`），针对 `dev..HEAD` 全量改动完成了源码级安全、协议同构、内存与发布红线审校，并在 Wave 2 四路严格互斥并行修复中将全部 **5 项 P0 与 12 项 P1 全部清零**。

### 1.1 Rust GPUI FFI 与 macOS 端审计清零（1 P0 + 5 P1 + 2 P2）

| 编号 | 级别 | 审计发现摘要 | 修复提交与验证状态 |
| :--- | :---: | :--- | :--- |
| **Mac P0-1** | **P0** | `ui-gpui` 全部 6 个 `extern "C"` 导出函数（`md_live_snapshot` / `md_request` / `md_name` / `md_run` / `md_layout_scale` / `md_panel_radius`）未包裹 `catch_unwind` 防火墙，且 `md_name` 未做 UTF-8 合法性校验 | `7f1ea19`：统一接入 `ffi_guard!` (`catch_unwind`) 防火墙、`md_name` 严格 `from_utf8` 校验、`md_layout_scale` 防御 NaN/Inf/非正值；新增 Rust 单测覆盖（`ui-gpui` 41/41 passed） |
| **Mac P1-1** | **P1** | `AudioMixerCoordinator.currentSyncTelemetry()` 误用单机自环 `rustRuntime.nowUnifiedUs()`（恒返 `uncertainty=250`），导致离线假阳性锁定并遮蔽真实 `peerLink.clockSyncSnapshot` | `7f1ea19`：以 `peerLink?.isConnected == true` 为前置门控，优先采信 `peerLink?.clockSyncSnapshot` 与 `mediaClockPeers` |
| **Mac P1-2** | **P1** | G9 默认关闭空闲麦克风后，`audio.calibrate` 声学校准未临时拉起麦克风采集、结果未调用 `setUserAcousticOffsetMs` 落盘，且 `Audio.swift` 参数校验与 Windows 存在偏差 | `7f1ea19`：校准期仅走原始 48kHz 校准旁路临时拉麦、结束后立即对账停麦保持空闲 0Hz，成功回写 `setUserAcousticOffsetMs`，对齐 `c.value == 0` 与 `c.key != 0 && out == nil` 校验 |
| **Mac P1-3** | **P1** | `send(6)` 优雅退出命令经 64 槽有界通道 `TX` 投递，满队列极端背压下被拒可能导致升级脚本超时 `SIGKILL` 跳过软关屏恢复 | `7f1ea19`：`send(6)` 遭 `md_request` 拒绝时主线程异步重试并保底 `NSApp.terminate(nil)`，确保退出恢复链 100% 不可丢弃 |
| **Mac P1-4** | **P1** | `Displays.swift` / `Management.swift` / `Audio.swift` 构造快照未钳位亮度、音量、端口数与持久化 host 值，越界值会触发 `Snapshot::valid()` / `Mixer::valid()` 整包拒收 | `7f1ea19`：亮度钳位 `0...100`（不可用 `-1`）、音轨音量钳位 `0...100`、端口 `.filter { $0.id > 0 }.prefix(32)`、`name` 截断 256 字符、校验持久化 host 范围 `-1...1` |
| **Mac P1-5** | **P1** | `.github/workflows/macos-ci.yml` 与 `release.yml` 应急手动兜底工作流缺失 Rust `1.100.1` 工具链安装步骤及许可/双架构校验 | `7f1ea19`：补齐 `rustup toolchain install 1.100.1`（`arm64 + x86_64`）与产物校验；**严格保持仅 `workflow_dispatch` 手动触发** |
| **Mac P2-2/3** | **P2** | 模态输入停留超 9 秒触发假超时后晚到 `ack` 未清除提示；`probe.h` 注释与 `ScreenCalibrationController` 过期注释 | `7f1ea19`：增加 `timed_out_req` 晚到 `ack` 自动清理与单测；同步上下行上限常量及注释 |

### 1.2 Windows GPUI 协议同构与托盘宿主审计清零（4 P0 + 7 P1 + 3 P2）

| 编号 | 级别 | 审计发现摘要 | 修复提交与验证状态 |
| :--- | :---: | :--- | :--- |
| **Win P0-1** | **P0** | `DisplayBridge` 使用全局标量 `lastRequestId_` 防重放，与 GPUI 前端按 `key` 45ms 节流乱序到达冲突，合法滑块指令被误拒 `"denied"` | `05f8b0e`：升级为按 `key` 独立的 `lastRequestByKey_` 映射并新增跨 `key` 乱序放行 + 同 `key` 重放拒绝单测 |
| **Win P0-2** | **P0** | 栈对象 `TrayHost` 向 `.detach()` 后台线程裸传成员引用 `updateCancelFlag_` 与 `this`，退出期触发悬垂栈引用 UB | `77e5607`：`TrayHost` 改为 `enable_shared_from_this` + `shared_ptr<atomic<bool>>` 取消令牌，全部 `.detach()` 回调统一 `weak_from_this()` 判空 |
| **Win P0-3** | **P0** | 托盘退出时 1500ms `TerminateProcess` 看门狗先于 `PrepareForShutdown()` 启动且未调用紧急恢复，存在黑屏/锁光标残留风险 | `77e5607`：先执行 `PrepareForShutdown()` 恢复屏幕与光标再启看门狗，看门狗强杀前再次兜底 `EmergencyRestoreDisplaysOnCrash()` |
| **Win P0-4** | **P0** | `TrayHost` 旁路自建孤立 `clipHistoryStore_` 无隐私过滤直读本机剪贴板（暴露密码管理器内容），远端 PNG 历史断裂，复制回环且状态码 `"copied"` 错配 | `77e5607` & `05f8b0e`：删除孤立抓取逻辑，全量委托带隐私过滤、PNG 支持与 SHA-256 防回环的 `ClipboardAndFileSync::Manager`，`peer.copy` 状态码统一 `"ok"` |
| **Win P1-1** | **P1** | `audio.calibrate` 为 `Sleep(600)` 假桩，且 `audio.sync` / `preferences.engine` 多项遥测硬编码 | `77e5607`：接入真实 `AudioMixerEngine` Chirp 校准与 150ms 轮询（4s 超时），聚合 `m_audioEngine` / `m_softKvm` / `m_clipSync` / `MdCoreSnapshotPod` 真实遥测 |
| **Win P1-2** | **P1** | DDC 显示器 `Screen.input` 恒为 `0`，非选中屏缺失端口/归属/画面模式详情，DDC 多屏同步切源漏接 | `05f8b0e` & `77e5607`：回填 DDC 激活/锚定端口编码至 `dto.input`，全显示器槽位独立填充详情，同步切源开启时统一走 `SwitchAllDisplaysInput` |
| **Win P1-3** | **P1** | 信号源映射 `op == "mac"` 为空操作，重命名 `profileName` 对 DDC 外接屏与内置屏无效 | `77e5607`：`Config` 持久化 `PortHostOverridesJson` 与 `DisplayAliasesJson`，补齐 `mac` 互换与全类型屏改名校验（≤16 字符、禁 `<>&"'`、唯一性） |
| **Win P1-4** | **P1** | BLE 扫描列表点击配对（`value != 0`）跳过 Token 弹窗导致空密钥落盘；`CommandJson::text2` 析构未清零 | `05f8b0e` & `77e5607`：`value != 0` 强制弹 `SecretToken` 密码框，后端强校验 `BleProtocol::IsValidToken`，`~CommandJson()` 安全擦除 `text2` |
| **Win P1-5** | **P1** | 热键录制期间未挂起托盘全局热键、缺跨模块与系统保留热键冲突校验、未配置增减键时 `p.tap` 假真 | `05f8b0e` & `77e5607`：录制框前后 RAII 发送 `SetHotkeysSuspended(1/0)` 联动挂起热键与 KVM，补齐冲突校验与失败回滚，修正 `p.tap` |
| **Win P1-6** | **P1** | `peer.check` / `pref.refresh` 未重探测 `MiDisplayInputService` 与防火墙状态 | `77e5607`：新增 `AppState::RefreshSystemPermissionsAsync()` 异步重查服务状态、重连管道与 COM 防火墙规则 |
| **Win P1-7** | **P1** | 文件传输终态记录在 3s 胶囊消退后消失，无法长期展示历史或触发 `peer.reveal` | `77e5607`：按 `peerOwnerId` 维护 20 条终态环形归档表并保留路径映射 |
| **Win P2-1/2/3** | **P2** | 确认框重复/缺失、`refresh` 返回值、通知预览缓存、同进程面板失活收起、`session` 位宽与 `+crt-static` 守卫 | `05f8b0e` & `77e5607`：已全部同步修复并补齐回归单测 |

### 1.3 红线合规核查结论

- **`windows/service/` 零改动**：`git diff dev..HEAD -- windows/service/ | wc -l` = **`0`**，未链接任何 Rust 库。
- **Windows Defender 与 WinUI 3 退役**：12 个旧 WinUI 3 文件与 `Microsoft.WindowsAppSDK.WinUI` 已彻底移除，保留 `Microsoft.Windows.CppWinRT`（仅 BLE 编译期投影）与 `d2d1.dll`/`dwrite.dll`/`dbghelp.dll` `DelayLoad`；全链路 MSVC `/MD`；新增运行期代码无 `cmd.exe`/`netsh.exe`/`schtasks.exe` 拼接或脚本释放。
- **macOS 云端工作流红线**：`.github/workflows/macos-ci.yml` 与 `release.yml` 保持仅 `workflow_dispatch` 手动触发。

---

## 2. 开源许可与第三方清单收口（§6.4）

提交 `18704f6` 已刷新 [dependencies.csv](dependencies.csv)（439 项）并完善根目录 [THIRD_PARTY_LICENSES.md](../../THIRD_PARTY_LICENSES.md)，覆盖全部 7 类组件：
1. 上游 `MonitorSwitch` & `Mimonitor_Toolbox`（MIT）
2. Android SDK Platform-Tools `adb` / `AdbWinApi.dll` / `AdbWinUsbApi.dll`（Apache-2.0）
3. `third_party/webrtc_aec3`（BSD-3-Clause）
4. `third_party/libopus` v1.5.2 CELT 子集（完整 BSD-3-Clause 声明 + Xiph/Microsoft/Broadcom IETF 专利许可 URL）
5. Zed GPUI Framework `gpui = 0.3.0` / `gpui_platform = 0.3.0`（Apache-2.0）
6. Noto Sans SC / Source Han Sans SC（SIL OFL-1.1；Windows 随包附带 `NotoSansSC-OFL.txt`，macOS 生产包使用系统原生字体不打入 `.ttf`）
7. `core-rs`（过滤后 126 项）与 `ui-gpui`（439 项）静态依赖：**零 GPL / LGPL / AGPL 强传染依赖**，并按 MPL-2.0 §3.1/§3.2 显式登记未修改 crates.io 依赖 `option-ext 0.2.0`（macOS）与构建期工具 `cbindgen 0.28.0`。

随包分发核验：
- **macOS**：`build/MiDisplay.app/Contents/Resources/` 已验证包含 `LICENSE` 与 `THIRD_PARTY_LICENSES.md`（且随主包 `codesign` 封签）。
- **Windows**：`windows/package.ps1` 与 `.github/workflows/release-windows.yml` 强制校验 `LICENSE`、`THIRD_PARTY_LICENSES.md`、`NotoSansSC-OFL.txt` 均打入 `.zip` 与 `Setup.exe`。

---

## 3. Mac 本机全量门禁、Universal 出包与稳定性实测结果

以下所有结果均为本机在合入 Wave 2 后的最终代码上**真实执行**取得（绝无推演或虚报）：

### 3.1 自动化测试套件全量绿灯

| 门禁项 | 命令 | 实测结果 |
| :--- | :--- | :--- |
| **Rust Core 全工作区** | `(cd core-rs && cargo test --workspace --locked --features bundled-aec3,bundled-opus)` | **PASS**（78 passed, 0 failed across all 10 crates） |
| **Rust GPUI 视图与 FFI 单测** | `(cd ui-gpui && cargo test --locked)` | **PASS**（41 passed, 0 failed） |
| **macOS 组合静态库 `nm` 校验** | `./scripts/build-rust-mac-bundle.sh arm64 x86_64` | **PASS**（`arm64`: **97/97** 符号，`x86_64`: **97/97** 符号） |
| **macOS Swift Core 全部单测** | `./test.sh` | **PASS**（全部 26 组测试 100% 通过，含 RustCore/Audio/Synergy/Clipboard/SeamWarp/Topology 等） |
| **Windows 便携 C++20 单测** | `./scripts/test-windows-portable-macos.sh` | **PASS**（含 `SoftKvmTests` 75/75、`ZeroTccCalibrationWorkspace` 6/6、38/38 及全部 GPUI 桥接测试） |
| **Windows GPUI 桥接零警告单测** | `clang++ -std=c++20 -Wall -Wextra -Werror -O2` 运行 `bridge_protocol_tests` + `test_wave1..3`（6 个二进制） | **PASS**（6/6 零警告全绿） |
| **跨语言真实进程互操作测试** | `./scripts/test-rust-interop.sh` | **PASS**（Swift ↔ C++ 媒体 AEAD、M2 时钟 +80s、重放拒绝、KVM 与文件分块全绿） |

### 3.2 macOS Universal 正式构建、`$0` 稳定签名与免卸载 `.pkg` 核验

- **主二进制架构**：`lipo -archs build/MiDisplay.app/Contents/MacOS/MiDisplay` = **`x86_64 arm64`**（54 MiB Universal）。
- **严格验签**：`codesign --verify --deep --strict build/MiDisplay.app` = **退出码 0**。
- **稳定签名与免重授权 DR**：
  - 证书：`Apple Development: lvthislv@gmail.com (K5269A4THF)`（先独立签 `Contents/Resources/adb`，再签主包，未混用 `--deep` 与 `-r`）。
  - `codesign -dr - build/MiDisplay.app` 输出：
    `designated => identifier "com.midisplay.app" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = R743M6RVJ8`
  - **`cdhash` 校验**：**0 处 `cdhash`**（跨版本更新与证书续期不掉「设备控制和数据访问 / 辅助功能」授权）。
- **免卸载 `.pkg` 安装包**：
  - 产物：`build/MiDisplay-2.8.0-macOS.pkg`（31 MiB，SHA-256: `a364677bccae06d6723470e573957090cfd50b2816fbf169ebef732210527b12`）。
  - `pkgutil --expand-full` 实测核验：`BundleIsRelocatable=false`、`preinstall`（优雅退出旧进程）、`postinstall`（清 quarantine 并自动拉起）、`LICENSE` 与 `THIRD_PARTY_LICENSES.md` 均已完整内嵌。
  - *注：本次本机开发构建未在本地编译 `android/build/MiDisplayBLE.apk`；正式发版时由 `./scripts/release-macos-local.sh` 自动拉取云端固定密钥签名的 APK 内置。*

### 3.3 macOS 稳定性与静置内核实测（诚实记录环境条件）

1. **连续 10 次「`SIGTERM` 优雅退出 → 0ms 重叠立即重开」压测（实测通过）**：
   - 在旧实例收到 `SIGTERM` 瞬间以 **0ms 间隔** 立即拉起新实例（直接压测 POSIX `flock` `instance.lock` 15×100ms 退避竞争与退出恢复）：
   - **实测结果**：**`10/10` 全部成功就绪（0 次空退、0 次退出失败、`quit failures=0`）**；
   - 启动至 `ready` 耗时：`min = 412 ms`、`median = 981 ms`、`max = 1644 ms`；
   - 优雅退出耗时（含退出前恢复软关闭屏幕）：`min = 177 ms`、`median = 276 ms`、`max = 597 ms`。
2. **120 秒隐藏静置内核采样（`proc_pid_rusage`）与环境说明**：
   - 采样期间进程日志确认：**零 `CATap` 误建**（`tap=off(suppress=true)`）、**零空闲麦克风采集**（`wantMic=false`）、**物理内存足迹 `52.36 MiB`**（RSS `133.59 MiB`）、**包空闲唤醒仅 `5` 次 / 120s**（折合 10 分钟约 `25` 次，较 G9 基线 `1,610` 次下降 **98.4%**）。
   - **诚实环境限制说明**：本机采样期间用户既有 `/Applications/MiDisplay.app`（PID 95587）正保持着与真实 Windows 主机的有线 PeerLink（`fe80::55db:c740:12e1:bf15%en8`）实时协同会话，为保护用户当前桌面会话未强杀该进程；双实例并发争抢同一已配对对端导致每 2.5s 触发一次重连与 `role=16` 通知横幅渲染，使该双实例并发采样下的 120s 累计 CPU 为 `3.12s`、中断唤醒为 `1,559` 次。**纯净单实例 10 分钟隐藏静置 CPU（`< 1.5s`）与中断唤醒（`< 1,500` 次）终检须在用户 M5 覆盖安装替换 `/Applications/MiDisplay.app` 后单实例静置签收！**

---

## 4. Windows 云端 `windows-2022` CI 出包验证

- 本报告随代码先合入 `feat/gpui-rust-core` 后，将立即推送 `origin/feat/gpui-rust-core` 并触发 `.github/workflows/release-windows.yml` 执行云端 `ubuntu-latest`（APK）+ `windows-2022`（MSVC `/MD` 全量编译、Rust/C++ 单测、`TrayMemory.ps1 < 15 MiB`、`InstallerSmoke.ps1`、`Setup.exe` + 便携 `.zip`），完整 Run URL 与本地下载路径（`build/windows-ci-artifacts/`）将在本 Mission 终局《交付验收单》中如实汇报。

---

## 5. M5 面向用户的 5 分钟双机真机实测签收清单

> **诚实声明**：以下项目涉及真实物理显示器（Redmi G Pro 27U / 外接 DDC 屏）、双机物理局域网/有线直连、真实 GPU 合成桌面、UAC 安全桌面、蓝牙电台与麦克风/扬声器声学环路，**自动化环境均未运行，必须由用户在真实 Mac + Windows 双机上亲自签收**：

1. **覆盖升级与权限免重授（~1 分钟）**
   - [ ] **Mac**：直接安装 `build/MiDisplay-2.8.0-macOS.pkg`（或 `./install.sh`）覆盖旧 `/Applications/MiDisplay.app`，验证旧进程自动优雅退出、无需重新授予「设备控制和数据访问（辅助功能）」权限、菜单栏麦克风橙点处于熄灭状态。
   - [ ] **Windows**：直接运行下载的 `MiDisplay-*-Windows-x64-Setup.exe` 覆盖旧 WinUI 3 版本，确认自动清理旧 `Microsoft.ui.xaml*.dll` 残留，任务管理器仅运行 `MiDisplay.exe`（专用工作集 `< 15 MiB` 且无 `d3d11.dll` / WinUI DLL）+ `MiDisplayUI.exe`（+ 可选 `MiDisplayInputService.exe`），Defender 零弹窗/零隔离。
2. **双端 GPUI 一致性、显示控制与实屏校准回滚（~1.5 分钟）**
   - [ ] 左键秒开 GPUI 快捷面板（外点自动收起，右键原生菜单），控制中心主题切换重启持久化；亮度/对比度滑杆丝滑无 `"denied"` 报错，DDC 当前输入源高亮正确，多屏同步切源正常；Windows S05 亮度增减热键录制可正常挂起旧热键并防冲突，长按亮度减 3 秒触发倒计时软息屏。
   - [ ] 实屏光学标尺校准（L07/L08）：拖拽调整 1–2 次后按物理 **`Esc`**（或点取消），验证双端所有屏幕原点 **100% 回滚** 到初始布局；再次校准后点「完成」，验证穿屏对齐持久化。
3. **跨机软 KVM、UAC 穿透、剪贴板隐私与 `v3` 并行文件传输（~1.5 分钟）**
   - [ ] Windows 控制中心「防火墙」与 `MiDisplayInputService` 状态及「刷新」按钮生效；Mac ⇄ Windows 1000Hz 无卡顿穿屏，可正常操控 Windows 任务管理器 / UAC 窗口；连按 3 次 `Esc` 紧急收回光标。
   - [ ] 双向复制文字与截图后控制中心可见最近 10 条历史（含时间、支持重复制且不回环），且本机密码管理器隐私剪贴板内容**不泄露**到历史列表；跨屏拖拽多文件触发原生悬浮胶囊，完成后在历史列表可长期点击「在访达 / 资源管理器中显示」，设置诊断显示 `v3-blake3-lz4`。
4. **跨机 `rust-core` 同步音频与声学延迟校准（~1 分钟）**
   - [ ] 单机离线时音频同步页正确显示「未锁定」；双机连接并开启跨机路由后显示 `rustSyncV3 · AEAD 加密 · PCM16/Opus` 与真实时钟偏移/同步误差，双端同播无回声/爆音；点击「声学延迟校准」能真实发出 20ms Chirp 探测音并应用补偿，校准完成后麦克风指示灯自动熄灭。
5. **单实例 10 分钟静置与软关屏退出恢复（随日常使用顺手核验）**
   - [ ] 替换 `/Applications/MiDisplay.app` 后单实例隐藏静置 10 分钟，活动监视器核验 CPU 占用 `< 0.3%`、中断唤醒 `< 1,500` 次；软关闭副屏态下点「退出」，双端副屏均 100% 自动恢复点亮。

import AppKit
import Darwin
import Foundation

// MARK: - MiDisplay macOS 纯引擎入口（零 GPUI / 零 Metal / 零 md_run）
//
// 编译产物：`MiDisplay.app/Contents/MacOS/MiDisplay`
// - 仅链接 `libmidisplay_core.a`（绝对不链接 `libmidisplay_gpui.a` 或 Metal 框架）
// - `Info.plist` 设置 `LSUIElement = true`（后台驻留，零 Dock 图标）
// - 保留仅 3 个纯被动穿透硬件/校准/传送门覆盖层（AlphaDimming / CursorPortal / ScreenCalibration）及按需显示标识覆盖层
// - `--daemon`：纯无头运行，不拉起 `Contents/Helpers/MiDisplayUI.app`
// - `--launch-ui` 或双击启动（遵循 `config.toml` `daemon.startup_mode`）：确保引擎就绪后按需拉起 `MiDisplayUI.app`

@_silgen_name("flock")
private func enginePosixFlock(_ fd: Int32, _ operation: Int32) -> Int32

private var engineInstanceLockFd: Int32 = -1

private func releaseEngineInstanceLock() {
    let fd = engineInstanceLockFd
    guard fd >= 0 else { return }
    engineInstanceLockFd = -1
    _ = enginePosixFlock(fd, LOCK_UN)
    _ = Darwin.close(fd)
}

private func acquireEngineSingleInstanceLock(options: DaemonLaunchOptions) {
    _ = AppLogger.shared
    let lockURL = options.instanceLockURL()
    let lockDir = lockURL.deletingLastPathComponent()
    try? FileManager.default.createDirectory(at: lockDir, withIntermediateDirectories: true)
    let lockPath = lockURL.path

    let fd = Darwin.open(lockPath, O_CREAT | O_RDWR | O_CLOEXEC, S_IRUSR | S_IWUSR)
    guard fd >= 0 else {
        AppLogger.shared.warning("无法打开引擎单实例锁文件 \(lockPath) (errno=\(errno))，继续启动")
        return
    }

    for attempt in 0...15 {
        if enginePosixFlock(fd, LOCK_EX | LOCK_NB) == 0 {
            _ = Darwin.ftruncate(fd, 0)
            _ = Darwin.lseek(fd, 0, SEEK_SET)
            let pidBytes = Array("\(getpid())\n".utf8)
            pidBytes.withUnsafeBytes { raw in
                if let base = raw.baseAddress {
                    _ = Darwin.write(fd, base, raw.count)
                }
            }
            engineInstanceLockFd = fd
            Darwin.atexit { releaseEngineInstanceLock() }
            return
        }

        let err = errno
        if err == EWOULDBLOCK || err == EAGAIN {
            if attempt < 15 {
                Darwin.usleep(100_000)
                continue
            }
            _ = Darwin.lseek(fd, 0, SEEK_SET)
            var buffer = [UInt8](repeating: 0, count: 64)
            let readCount = Darwin.read(fd, &buffer, buffer.count - 1)
            let existingPid: pid_t
            if readCount > 0,
               let text = String(bytes: buffer.prefix(readCount), encoding: .utf8)?
                .trimmingCharacters(in: .whitespacesAndNewlines),
               let parsed = pid_t(text)
            {
                existingPid = parsed
            } else {
                existingPid = 0
            }

            // 非无头重复启动（如用户双击 MiDisplay.app）：若已有引擎运行，直接拉起/激活 MiDisplayUI.app 而不干扰无头守护模式
            if !options.isDaemon && !options.isIsolatedConfigDir {
                if let helperURL = MacUiHelperLauncher.resolveUiHelperBundleURL() {
                    let proc = Process()
                    proc.executableURL = URL(fileURLWithPath: "/usr/bin/open")
                    var args = ["-a", helperURL.path, "--args", "--ipc"]
                    if options.guiMode == "--panel" {
                        args += ["--surface", "panel"]
                    } else if !options.trayOnly {
                        args += ["--surface", "center"]
                    } else {
                        args.append("--tray")
                    }
                    proc.arguments = args
                    try? proc.run()
                }
            }

            AppLogger.shared.info("检测到已有运行中引擎实例 (pid=\(existingPid), daemon=\(options.isDaemon))，退出重复启动")
            AppLogger.shared.flush()
            _ = Darwin.close(fd)
            exit(0)
        }

        AppLogger.shared.warning("尝试获取引擎单实例锁异常 (errno=\(err))，继续启动")
        _ = Darwin.close(fd)
        return
    }
}

let engineLaunchOptions: DaemonLaunchOptions = {
    do {
        return try DaemonLaunchOptions.parse(
            arguments: CommandLine.arguments,
            environment: ProcessInfo.processInfo.environment
        )
    } catch {
        FileHandle.standardError.write(Data("MiDisplay 启动参数错误: \(error)\n".utf8))
        exit(2)
    }
}()

acquireEngineSingleInstanceLock(options: engineLaunchOptions)
MainActor.assumeIsolated {
    HeadlessDaemonHost.run(
        options: engineLaunchOptions,
        autoLaunchUiOnStart: !engineLaunchOptions.isDaemon,
        releaseLock: releaseEngineInstanceLock
    )
}

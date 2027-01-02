import Foundation

// MARK: - macOS 服务引擎 / GPUI 双入口命令行参数解析（Phase 1）

enum DaemonLaunchParseError: Error, Equatable, CustomStringConvertible {
    case missingOptionValue(String)

    var description: String {
        switch self {
        case .missingOptionValue(let flag):
            return "选项 \(flag) 缺少参数值"
        }
    }
}

struct DaemonLaunchOptions: Equatable, Sendable {
    static let knownGuiModes: Set<String> = [
        "--manual", "--showcase", "--exercise", "--bench", "--cold", "--smoke",
        "--idle", "--cycles", "--gallery", "--center", "--panel",
    ]
    static let automaticGuiModes: Set<String> = [
        "--bench", "--cold", "--smoke", "--idle", "--cycles", "--gallery",
    ]

    let isDaemon: Bool
    let launchUi: Bool
    let trayOnly: Bool
    let noLanBind: Bool
    let configDir: String?
    let guiMode: String

    init(
        isDaemon: Bool,
        noLanBind: Bool,
        configDir: String?,
        guiMode: String,
        launchUi: Bool = false,
        trayOnly: Bool = false
    ) {
        self.isDaemon = isDaemon
        self.launchUi = launchUi
        self.trayOnly = trayOnly
        self.noLanBind = noLanBind
        self.configDir = configDir
        self.guiMode = guiMode
    }

    var isAutomaticGuiMode: Bool {
        !isDaemon && Self.automaticGuiModes.contains(guiMode)
    }

    var isIsolatedConfigDir: Bool {
        configDir != nil
    }

    var configDirURL: URL? {
        configDir.map { URL(fileURLWithPath: $0, isDirectory: true) }
    }

    static func parse(
        arguments: [String],
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) throws -> DaemonLaunchOptions {
        var isDaemon = false
        var launchUi = false
        var trayOnly = false
        var noLanBind = parseTruthyEnv(environment["MIDISPLAY_NO_LAN_BIND"])
        var configDir = normalizeDirPath(environment["MIDISPLAY_CONFIG_DIR"])
        var explicitGuiMode: String?

        let args = Array(arguments.dropFirst())
        var idx = 0
        while idx < args.count {
            let arg = args[idx]
            if arg == "--daemon" {
                isDaemon = true
            } else if arg == "--launch-ui" {
                launchUi = true
            } else if arg == "--tray" {
                trayOnly = true
            } else if arg == "--no-lan-bind" {
                noLanBind = true
            } else if arg == "--config-dir" {
                guard idx + 1 < args.count else {
                    throw DaemonLaunchParseError.missingOptionValue("--config-dir")
                }
                let nextVal = args[idx + 1]
                guard !nextVal.hasPrefix("--"), let normalized = normalizeDirPath(nextVal) else {
                    throw DaemonLaunchParseError.missingOptionValue("--config-dir")
                }
                configDir = normalized
                idx += 1
            } else if arg.hasPrefix("--config-dir=") {
                let raw = String(arg.dropFirst("--config-dir=".count))
                guard let normalized = normalizeDirPath(raw) else {
                    throw DaemonLaunchParseError.missingOptionValue("--config-dir")
                }
                configDir = normalized
            } else if explicitGuiMode == nil && knownGuiModes.contains(arg) {
                explicitGuiMode = arg
            }
            idx += 1
        }

        let profile = environment["MIDISPLAY_PROFILE"] ?? ""
        let resolvedGuiMode: String
        if isDaemon {
            resolvedGuiMode = "--daemon"
        } else if ["cold", "bench", "cycles", "idle"].contains(profile) {
            resolvedGuiMode = "--" + profile
        } else if let explicitGuiMode {
            resolvedGuiMode = explicitGuiMode
        } else {
            resolvedGuiMode = "--menubar"
        }

        return DaemonLaunchOptions(
            isDaemon: isDaemon,
            noLanBind: noLanBind,
            configDir: configDir,
            guiMode: resolvedGuiMode,
            launchUi: launchUi,
            trayOnly: trayOnly
        )
    }

    func effectiveDataDirectoryURL(
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser
    ) -> URL {
        if let configDirURL {
            return configDirURL
        }
        return homeDirectory.appendingPathComponent("Library/Application Support/MiDisplay", isDirectory: true)
    }

    func effectiveConfigFileURL(
        environment: [String: String] = ProcessInfo.processInfo.environment,
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser
    ) -> URL {
        if let configDirURL {
            return configDirURL.appendingPathComponent("config.toml", isDirectory: false)
        }
        if let xdg = Self.normalizeDirPath(environment["XDG_CONFIG_HOME"]) {
            return URL(fileURLWithPath: xdg, isDirectory: true)
                .appendingPathComponent("midisplay", isDirectory: true)
                .appendingPathComponent("config.toml", isDirectory: false)
        }
        return homeDirectory
            .appendingPathComponent(".config", isDirectory: true)
            .appendingPathComponent("midisplay", isDirectory: true)
            .appendingPathComponent("config.toml", isDirectory: false)
    }

    func instanceLockURL(
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser
    ) -> URL {
        effectiveDataDirectoryURL(homeDirectory: homeDirectory)
            .appendingPathComponent("instance.lock", isDirectory: false)
    }

    private static func normalizeDirPath(_ raw: String?) -> String? {
        guard let raw else { return nil }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let expanded = (trimmed as NSString).expandingTildeInPath
        return URL(fileURLWithPath: expanded, isDirectory: true).standardizedFileURL.path
    }

    private static func parseTruthyEnv(_ raw: String?) -> Bool {
        guard let raw else { return false }
        switch raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "1", "true", "yes", "on":
            return true
        default:
            return false
        }
    }
}

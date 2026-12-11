import Foundation

/// 标准三段式语义化版本号（major.minor.patch）
struct SemVer: Comparable, Equatable, CustomStringConvertible {
    let major: Int
    let minor: Int
    let patch: Int

    var description: String {
        "\(major).\(minor).\(patch)"
    }

    static func < (lhs: SemVer, rhs: SemVer) -> Bool {
        if lhs.major != rhs.major { return lhs.major < rhs.major }
        if lhs.minor != rhs.minor { return lhs.minor < rhs.minor }
        return lhs.patch < rhs.patch
    }

    /// 解析纯净或带 `v` / `macos-v` 前缀的标准正式版语义化版本号（拒绝带 `-beta` / `-rc` 等预发布后缀）
    static func parse(_ raw: String) -> SemVer? {
        var text = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if text.lowercased().hasPrefix("macos-v") {
            text = String(text.dropFirst("macos-v".count))
        } else if text.hasPrefix("v") || text.hasPrefix("V") {
            text = String(text.dropFirst())
        }
        // 忽略构建元数据（+build），但拒绝带连字符的预发布版本（如 1.5.0-beta.1）
        if let plusIndex = text.firstIndex(of: "+") {
            text = String(text[..<plusIndex])
        }
        guard !text.contains("-") else { return nil }

        let parts = text.split(separator: ".", omittingEmptySubsequences: false)
        guard parts.count == 3,
              parts.allSatisfy({ !$0.isEmpty && $0.allSatisfy(\.isNumber) }),
              let major = Int(parts[0]),
              let minor = Int(parts[1]),
              let patch = Int(parts[2]),
              major >= 0, minor >= 0, patch >= 0 else {
            return nil
        }
        return SemVer(major: major, minor: minor, patch: patch)
    }

    /// 仅识别 macOS 专属标签 `macos-v<semver>` 或双端统一标签 `v<semver>`（排除 `windows-v*` 等其他端标签）
    static func parseMacReleaseTag(_ tagName: String) -> SemVer? {
        let trimmed = tagName.trimmingCharacters(in: .whitespacesAndNewlines)
        let lower = trimmed.lowercased()
        if lower.hasPrefix("macos-v") {
            return parse(String(trimmed.dropFirst("macos-v".count)))
        }
        if lower.hasPrefix("v") {
            return parse(String(trimmed.dropFirst()))
        }
        return nil
    }

    /// 从 macOS 资产文件名（如 `MiDisplay-2.0.0-macOS.zip` 或历史 `MonitorSwitch-1.4.1-macOS.zip`）中提取版本号
    static func parseMacAssetVersion(_ assetName: String) -> SemVer? {
        let trimmed = assetName.trimmingCharacters(in: .whitespacesAndNewlines)
        let lower = trimmed.lowercased()
        guard lower.hasSuffix("-macos.zip") else { return nil }
        let stem = String(trimmed.dropLast("-macOS.zip".count))
        if let dashIndex = stem.lastIndex(of: "-") {
            let candidate = String(stem[stem.index(after: dashIndex)...])
            if let ver = parse(candidate) {
                return ver
            }
        }
        return parse(stem)
    }
}

enum UpdateCheckResult: Equatable {
    case upToDate(current: String)
    case available(
        version: String,
        downloadURL: URL,
        checksumURL: URL?,
        assetName: String?,
        releasePageURL: URL
    )
}

enum UpdateCheckError: LocalizedError, Equatable {
    case invalidCurrentVersion(String)
    case invalidResponseJSON
    case httpError(statusCode: Int)
    case networkFailure(String)

    var errorDescription: String? {
        switch self {
        case .invalidCurrentVersion(let raw):
            return "当前版本号格式无效（\(raw)）"
        case .invalidResponseJSON:
            return "无法解析 GitHub Releases 版本数据"
        case .httpError(let code):
            if code == 403 || code == 429 {
                return "GitHub API 访问受限（HTTP \(code)），请稍后再试"
            }
            return "GitHub 返回异常状态（HTTP \(code)）"
        case .networkFailure(let detail):
            return detail.isEmpty ? "网络连接失败，请检查网络后重试" : detail
        }
    }
}

enum UpdateChecker {
    static let releasesEndpoint = URL(
        string: "https://api.github.com/repos/mokeryes/MiDisplay/releases?per_page=15"
    )!
    static let fallbackReleasePageURL = URL(
        string: "https://github.com/mokeryes/MiDisplay/releases"
    )!
    static let requestTimeout: TimeInterval = 8.0

    /// 读取当前应用包版本号（CFBundleShortVersionString），未打包单测环境下回退至默认正式版本
    static var currentAppVersion: String {
        if let raw = Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String,
           let parsed = SemVer.parse(raw) {
            return parsed.description
        }
        return "1.4.0"
    }

    private struct GitHubReleasePayload: Decodable {
        let tagName: String
        let htmlURL: String?
        let draft: Bool?
        let prerelease: Bool?
        let assets: [GitHubAssetPayload]?

        enum CodingKeys: String, CodingKey {
            case tagName = "tag_name"
            case htmlURL = "html_url"
            case draft
            case prerelease
            case assets
        }
    }

    private struct GitHubAssetPayload: Decodable {
        let name: String
        let browserDownloadURL: String

        enum CodingKeys: String, CodingKey {
            case name
            case browserDownloadURL = "browser_download_url"
        }
    }

    private struct CandidateMacRelease {
        let version: SemVer
        let hasExplicitMacZip: Bool
        let downloadURL: URL
        let checksumURL: URL?
        let assetName: String?
        let releasePageURL: URL
    }

    /// 纯函数：从 GitHub `/releases?per_page=15` JSON 中挑选最新 macOS 正式版并与 `currentVersion` 比较。
    /// - 过滤 `draft` 与 `prerelease`；
    /// - 兼容 `macos-v*` 专属标签与 `v*` 统一标签，严防误匹配 `windows-v*` 标签或纯 Windows 资产包；
    /// - 优先指向 `-macOS.zip` 安装包直链。
    static func resolveLatestMacRelease(
        from jsonData: Data,
        currentVersion: String
    ) throws -> UpdateCheckResult {
        guard let currentSemVer = SemVer.parse(currentVersion) else {
            throw UpdateCheckError.invalidCurrentVersion(currentVersion)
        }

        let decoder = JSONDecoder()
        let releases: [GitHubReleasePayload]
        do {
            releases = try decoder.decode([GitHubReleasePayload].self, from: jsonData)
        } catch {
            throw UpdateCheckError.invalidResponseJSON
        }

        var best: CandidateMacRelease?

        for release in releases {
            if release.draft == true || release.prerelease == true {
                continue
            }

            let assets = release.assets ?? []
            let macZipAsset = assets.first { asset in
                asset.name.lowercased().hasSuffix("-macos.zip")
            }

            let tagVersion = SemVer.parseMacReleaseTag(release.tagName)
            let assetVersion = macZipAsset.flatMap { SemVer.parseMacAssetVersion($0.name) }

            // 必须包含 `-macOS.zip` 资产，或者标签本身为 `macos-v<semver>` / `v<semver>`
            guard macZipAsset != nil || tagVersion != nil else {
                continue
            }

            // 若是双端统一 `v*` 标签但资产列表非空且全是 Windows / APK 文件（例如 macOS 构建尚未上传完），避免推荐无 macOS 包的 Release
            if macZipAsset == nil,
               !release.tagName.lowercased().hasPrefix("macos-v"),
               !assets.isEmpty,
               assets.allSatisfy({ isNonMacPlatformAsset($0.name) }) {
                continue
            }

            guard let resolvedVersion = tagVersion ?? assetVersion else {
                continue
            }

            let pageURL = release.htmlURL.flatMap(URL.init(string:)) ?? fallbackReleasePageURL
            let fallbackMacAsset = assets.first { asset in
                let lower = asset.name.lowercased()
                return (lower.hasSuffix(".zip") || lower.hasSuffix(".dmg")) && !isNonMacPlatformAsset(asset.name)
            }
            let chosenAsset = macZipAsset ?? fallbackMacAsset
            let downloadURL = chosenAsset
                .flatMap { URL(string: $0.browserDownloadURL) }
                ?? pageURL

            let macChecksumAsset = assets.first { asset in
                let lower = asset.name.lowercased()
                return lower.hasSuffix("-macos-sha256sums.txt")
            } ?? assets.first { asset in
                let lower = asset.name.lowercased()
                return lower == "sha256sums.txt"
            }
            let checksumURL = macChecksumAsset.flatMap { URL(string: $0.browserDownloadURL) }

            let candidate = CandidateMacRelease(
                version: resolvedVersion,
                hasExplicitMacZip: macZipAsset != nil,
                downloadURL: downloadURL,
                checksumURL: checksumURL,
                assetName: chosenAsset?.name,
                releasePageURL: pageURL
            )

            if let existing = best {
                if candidate.version > existing.version {
                    best = candidate
                } else if candidate.version == existing.version,
                          candidate.hasExplicitMacZip && !existing.hasExplicitMacZip {
                    best = candidate
                }
            } else {
                best = candidate
            }
        }

        guard let latest = best, latest.version > currentSemVer else {
            return .upToDate(current: currentSemVer.description)
        }

        return .available(
            version: latest.version.description,
            downloadURL: latest.downloadURL,
            checksumURL: latest.checksumURL,
            assetName: latest.assetName,
            releasePageURL: latest.releasePageURL
        )
    }

    private static func isNonMacPlatformAsset(_ name: String) -> Bool {
        let lower = name.lowercased()
        if lower.contains("windows") || lower.hasSuffix(".exe") || lower.hasSuffix(".msi") {
            return true
        }
        if lower.hasSuffix(".apk") || lower.hasSuffix("sha256sums.txt") || lower.hasSuffix(".sha256") {
            return true
        }
        return false
    }

    /// 发起 GitHub Releases API 请求（8 秒超时 + `Accept: application/vnd.github+json`）
    static func makeRequest(endpoint: URL = releasesEndpoint, currentVersion: String = currentAppVersion) -> URLRequest {
        var request = URLRequest(
            url: endpoint,
            cachePolicy: .reloadIgnoringLocalCacheData,
            timeoutInterval: requestTimeout
        )
        request.httpMethod = "GET"
        request.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")
        request.setValue("2022-11-28", forHTTPHeaderField: "X-GitHub-Api-Version")
        request.setValue("MiDisplay-macOS/\(currentVersion)", forHTTPHeaderField: "User-Agent")
        return request
    }

    static func checkForUpdates(
        currentVersion: String = currentAppVersion,
        session: URLSession = .shared
    ) async -> Result<UpdateCheckResult, UpdateCheckError> {
        let request = makeRequest(currentVersion: currentVersion)
        do {
            let (data, response) = try await session.data(for: request)
            if let http = response as? HTTPURLResponse, !(200...299).contains(http.statusCode) {
                return .failure(.httpError(statusCode: http.statusCode))
            }
            let result = try resolveLatestMacRelease(from: data, currentVersion: currentVersion)
            return .success(result)
        } catch let checkError as UpdateCheckError {
            return .failure(checkError)
        } catch let urlError as URLError {
            switch urlError.code {
            case .timedOut:
                return .failure(.networkFailure("连接 GitHub 超时（8 秒），请检查网络后重试"))
            case .notConnectedToInternet, .networkConnectionLost, .cannotFindHost, .cannotConnectToHost:
                return .failure(.networkFailure("无法连接 GitHub，请检查网络或代理设置"))
            default:
                return .failure(.networkFailure(urlError.localizedDescription))
            }
        } catch {
            return .failure(.networkFailure(error.localizedDescription))
        }
    }
}

import AVFoundation
import Foundation
import ImageIO
import UniformTypeIdentifiers

/// A thumbnail lives exactly as long as the UI entries that reference it. No disk cache,
/// pasteboard read or network fetch. A file source must already exist on this Mac.
@MainActor final class ClipboardPreview {
  enum Source: Sendable {
    case png(Data)
    case file(URL)
  }

  private(set) var jpeg: String?
  private(set) var kind: String
  var mediaID: ObjectIdentifier? {
    kind == "image" || kind == "video" ? ObjectIdentifier(self) : nil
  }
  static let payloadLimit = 2 * 1024 * 1024
  private static var preparingLargeImage = false
  private var task: Task<Void, Never>?

  init(_ source: Source, kind: String, notify: @escaping @MainActor @Sendable () -> Void) {
    self.kind = kind
    // A burst of full-resolution copies must not retain ten large buffers.
    let large: Bool
    if case .png(let data) = source, data.count > Self.payloadLimit {
      guard data.count <= 16 * 1024 * 1024, !Self.preparingLargeImage else { return }
      Self.preparingLargeImage = true
      large = true
    } else {
      large = false
    }
    task = Task.detached(priority: .utility) { [weak self] in
      let result = Task.isCancelled ? nil : await Self.render(source, kind: kind)
      if large { await Self.finishLargeImage() }
      guard let result, !Task.isCancelled else { return }
      await self?.accept(result, notify: notify)
    }
  }

  private static func finishLargeImage() { preparingLargeImage = false }

  deinit { task?.cancel() }

  private func accept(_ result: (String, String?), notify: @MainActor () -> Void) {
    kind = result.0
    jpeg = result.1
    notify()
  }

  nonisolated static func fileKind(_ name: String, folder: Bool, count: Int) -> String {
    if count > 1 { return "bundle" }
    if folder { return "folder" }
    guard let type = UTType(filenameExtension: (name as NSString).pathExtension) else { return "file" }
    if type.conforms(to: .image) { return "image" }
    if type.conforms(to: .movie) { return "video" }
    return "file"
  }

  private nonisolated static func render(_ source: Source, kind: String) async -> (String, String?)? {
    let image: CGImage?
    switch source {
    case .png(let data):
      image = thumbnail(CGImageSourceCreateWithData(data as CFData, nil))
    case .file(let url):
      guard url.isFileURL, url.host == nil || url.host == "" || url.host == "localhost",
        let info = try? url.resourceValues(forKeys: [
          .isRegularFileKey, .isDirectoryKey, .isSymbolicLinkKey, .volumeIsLocalKey,
          .isUbiquitousItemKey, .ubiquitousItemDownloadingStatusKey,
        ]), info.volumeIsLocal == true, info.isSymbolicLink != true else { return nil }
      if info.isDirectory == true { return ("folder", nil) }
      guard info.isRegularFile == true, !Task.isCancelled,
        info.isUbiquitousItem != true || info.ubiquitousItemDownloadingStatus == .current
      else { return nil }
      switch kind {
      case "image":
        image = thumbnail(CGImageSourceCreateWithURL(url as CFURL, nil))
      case "video":
        let asset = AVURLAsset(url: url, options: [
          AVURLAssetReferenceRestrictionsKey: AVAssetReferenceRestrictions.forbidAll.rawValue
        ])
        let frames = AVAssetImageGenerator(asset: asset)
        frames.maximumSize = CGSize(width: 80, height: 80)
        frames.appliesPreferredTrackTransform = true
        image = try? await frames.image(at: .zero).image
      default: return nil
      }
    }
    guard let image, max(image.width, image.height) <= 80, !Task.isCancelled else { return nil }
    // Re-encode pixels alone, without any of the source's EXIF/GPS metadata.
    // Noisy frames can exceed the byte limit even at low JPEG quality.
    for (edge, quality) in [(80, 0.72), (64, 0.56), (40, 0.42)] {
      let bytes = NSMutableData()
      guard let output = CGImageDestinationCreateWithData(
        bytes, UTType.jpeg.identifier as CFString, 1, nil) else { return nil }
      CGImageDestinationAddImage(output, image, [
        kCGImageDestinationImageMaxPixelSize: edge,
        kCGImageDestinationLossyCompressionQuality: quality,
        kCGImageDestinationPreserveGainMap: false,
      ] as CFDictionary)
      if CGImageDestinationFinalize(output), bytes.length <= 3072 {
        return (kind, bytes.base64EncodedString())
      }
    }
    return nil
  }

  private nonisolated static func thumbnail(_ source: CGImageSource?) -> CGImage? {
    guard let source else { return nil }
    return CGImageSourceCreateThumbnailAtIndex(source, 0, [
      kCGImageSourceCreateThumbnailFromImageAlways: true,
      kCGImageSourceCreateThumbnailWithTransform: true,
      kCGImageSourceThumbnailMaxPixelSize: 80,
      kCGImageSourceShouldCacheImmediately: true,
    ] as CFDictionary)
  }
}

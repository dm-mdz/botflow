import Foundation
import UIKit

/// Native iPadOS file download & share bridge (`BF-711` / `BF-714` `host.download_file`).
/// Strictly validates that target URLs match the paired primary core host (`http`/`https`),
/// streams via the controller's pinned `URLSession`, verifies HTTP 200 and non-empty size
/// (`<= 50 MiB`), stages the exact original bytes under a bounded temp directory preserving
/// the sanitized filename, and presents `UIActivityViewController` anchored safely on iPadOS.
final class TabletFileShareBridge {
  private static let maxFileBytes: Int64 = 50 * 1024 * 1024
  private static let maxStagedDirs: Int = 16
  private static let maxStagedAgeSec: TimeInterval = 24 * 60 * 60
  private static let stagingSubdir = "bf_shared"

  private let secureStorage: TabletSecureStorageBridge
  private let ioQueue = DispatchQueue(label: "com.botflow.tablet.file_share.io")

  init(secureStorage: TabletSecureStorageBridge) {
    self.secureStorage = secureStorage
  }

  func handleDownloadFile(
    params: [String: Any],
    sessionProvider: (String, String?) -> URLSession,
    presentingViewController: UIViewController,
    completion: @escaping (Bool, Any?, String?) -> Void
  ) {
    let rawUrl = (params["url"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let scheme = URL(string: rawUrl)?.scheme?.lowercased() ?? ""
    let session = sessionProvider(scheme, currentPinnedSpki())
    downloadAndShare(
      params: params,
      session: session,
      presentingViewController: presentingViewController
    ) { result in
      switch result {
      case .success(let payload):
        completion(true, payload, nil)
      case .failure(let err):
        completion(false, nil, err.localizedDescription)
      }
    }
  }

  func currentPinnedSpki() -> String? {
    guard let parsed = readPairedPrimaryMeta(),
          let spki = parsed["spkiFingerprint"] as? String else {
      return nil
    }
    let trimmed = spki.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    return trimmed.isEmpty ? nil : trimmed
  }

  static func clampedTimeoutSeconds(from params: [String: Any], defaultMs: Double) -> TimeInterval {
    let rawMs = (params["timeoutMs"] as? NSNumber)?.doubleValue ?? defaultMs
    let clampedMs = min(60000.0, max(3000.0, rawMs.isFinite ? rawMs : defaultMs))
    return clampedMs / 1000.0
  }

  func downloadAndShare(
    params: [String: Any],
    session: URLSession,
    presentingViewController: UIViewController,
    completion: @escaping (Result<[String: Any], Error>) -> Void
  ) {
    let rawUrl = (params["url"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    guard let url = URL(string: rawUrl),
          let scheme = url.scheme?.lowercased(),
          scheme == "http" || scheme == "https",
          let targetHost = url.host?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased(),
          !targetHost.isEmpty else {
      completion(.failure(Self.makeError("无效的文件下载地址")))
      return
    }
    guard isAllowedCoreUrl(url) else {
      completion(.failure(Self.makeError("仅允许从已配对的主电脑下载文件")))
      return
    }

    let rawName = (params["fileName"] as? String)
      ?? (params["file_name"] as? String)
      ?? (params["name"] as? String)
      ?? ""
    let rawMime = (params["mimeType"] as? String)
      ?? (params["mime_type"] as? String)
      ?? (params["mime"] as? String)
      ?? ""
    let anchorRect = Self.parseOptionalRect(params["anchorRect"] as? [String: Any])

    var req = URLRequest(url: url)
    req.httpMethod = "GET"
    req.timeoutInterval = Self.clampedTimeoutSeconds(from: params, defaultMs: 60000.0)
    if let headers = params["headers"] as? [String: String] {
      for (k, v) in headers where k.lowercased() != "host" {
        req.setValue(v, forHTTPHeaderField: k)
      }
    }

    let task = session.downloadTask(with: req) { [weak self, weak presentingViewController] tempUrl, response, err in
      guard let self = self else { return }
      if let err = err {
        completion(.failure(Self.makeError("文件下载失败：\(err.localizedDescription)")))
        return
      }
      guard let httpResp = response as? HTTPURLResponse else {
        completion(.failure(Self.makeError("无效的下载响应")))
        return
      }
      guard httpResp.statusCode == 200 else {
        completion(.failure(Self.makeError("文件下载失败（HTTP \(httpResp.statusCode)）")))
        return
      }
      guard let tempUrl = tempUrl else {
        completion(.failure(Self.makeError("下载临时文件缺失")))
        return
      }

      let fileSize = Self.fileSizeBytes(at: tempUrl)
      guard fileSize > 0 else {
        try? FileManager.default.removeItem(at: tempUrl)
        completion(.failure(Self.makeError("下载文件内容为空")))
        return
      }
      guard fileSize <= Self.maxFileBytes else {
        try? FileManager.default.removeItem(at: tempUrl)
        completion(.failure(Self.makeError("文件超过 50 MiB 上限，无法保存")))
        return
      }

      let resolvedMime = !rawMime.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        ? rawMime.trimmingCharacters(in: .whitespacesAndNewlines)
        : (httpResp.mimeType ?? "")
      let preferredName = !rawName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        ? rawName
        : (httpResp.suggestedFilename ?? url.lastPathComponent)
      let safeName = Self.sanitizeFileName(preferredName, mimeType: resolvedMime)

      let stagedUrl: URL
      do {
        stagedUrl = try self.stageDownloadedFile(from: tempUrl, fileName: safeName)
      } catch {
        try? FileManager.default.removeItem(at: tempUrl)
        completion(.failure(Self.makeError("文件暂存失败：\(error.localizedDescription)")))
        return
      }

      DispatchQueue.main.async {
        guard let hostVC = presentingViewController else {
          completion(.failure(Self.makeError("无法获取当前窗口以展示分享菜单")))
          return
        }
        var presenter = hostVC
        while let child = presenter.presentedViewController {
          presenter = child
        }
        let activityVC = UIActivityViewController(activityItems: [stagedUrl], applicationActivities: nil)
        if let popover = activityVC.popoverPresentationController {
          popover.sourceView = presenter.view
          if let rect = anchorRect, rect.width > 0, rect.height > 0 {
            popover.sourceRect = rect
            popover.permittedArrowDirections = .any
          } else {
            popover.sourceRect = CGRect(
              x: presenter.view.bounds.midX,
              y: presenter.view.bounds.midY,
              width: 1,
              height: 1
            )
            popover.permittedArrowDirections = []
          }
        }
        presenter.present(activityVC, animated: true) {
          completion(.success([
            "ok": true,
            "mode": "activity_sheet",
            "fileName": safeName,
            "sizeBytes": fileSize,
          ]))
        }
      }
    }
    task.resume()
  }

  private func readPairedPrimaryMeta() -> [String: Any]? {
    guard let raw = secureStorage.readString(key: "bf_paired_primary_v1"),
          let data = raw.data(using: .utf8),
          let parsed = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
      return nil
    }
    return parsed
  }

  private func isAllowedCoreUrl(_ targetUrl: URL) -> Bool {
    guard let parsed = readPairedPrimaryMeta(),
          let baseStr = parsed["apiBaseUrl"] as? String,
          let baseUrl = URL(string: baseStr.trimmingCharacters(in: .whitespacesAndNewlines)),
          let baseScheme = baseUrl.scheme?.lowercased(),
          let targetScheme = targetUrl.scheme?.lowercased(),
          let baseHost = baseUrl.host?.lowercased(),
          let targetHost = targetUrl.host?.lowercased(),
          !baseHost.isEmpty else {
      return false
    }
    let basePort = baseUrl.port ?? (baseScheme == "https" ? 443 : 80)
    let targetPort = targetUrl.port ?? (targetScheme == "https" ? 443 : 80)
    return baseScheme == targetScheme && baseHost == targetHost && basePort == targetPort
  }

  private func stageDownloadedFile(from tempUrl: URL, fileName: String) throws -> URL {
    let fm = FileManager.default
    let rootDir = fm.temporaryDirectory.appendingPathComponent(Self.stagingSubdir, isDirectory: true)
    try fm.createDirectory(at: rootDir, withIntermediateDirectories: true)
    let token = String(UUID().uuidString.prefix(8)).lowercased()
    let itemDir = rootDir.appendingPathComponent(token, isDirectory: true)
    try fm.createDirectory(at: itemDir, withIntermediateDirectories: true)
    let destUrl = itemDir.appendingPathComponent(fileName, isDirectory: false)
    if fm.fileExists(atPath: destUrl.path) {
      try fm.removeItem(at: destUrl)
    }
    try fm.moveItem(at: tempUrl, to: destUrl)
    ioQueue.async {
      Self.pruneStagedDirs(in: rootDir, keepDirName: token)
    }
    return destUrl
  }

  private static func pruneStagedDirs(in rootDir: URL, keepDirName: String) {
    let fm = FileManager.default
    guard let entries = try? fm.contentsOfDirectory(
      at: rootDir,
      includingPropertiesForKeys: [.contentModificationDateKey],
      options: [.skipsHiddenFiles]
    ) else { return }
    let now = Date()
    var kept: [(url: URL, mtime: Date)] = []
    for entry in entries {
      if entry.lastPathComponent == keepDirName { continue }
      let vals = try? entry.resourceValues(forKeys: [.contentModificationDateKey])
      let mtime = vals?.contentModificationDate ?? Date.distantPast
      if now.timeIntervalSince(mtime) > maxStagedAgeSec {
        try? fm.removeItem(at: entry)
      } else {
        kept.append((entry, mtime))
      }
    }
    if kept.count >= maxStagedDirs {
      kept.sort { $0.mtime < $1.mtime }
      let excess = kept.count - (maxStagedDirs - 1)
      for idx in 0..<excess {
        try? fm.removeItem(at: kept[idx].url)
      }
    }
  }

  private static func fileSizeBytes(at url: URL) -> Int64 {
    let vals = try? url.resourceValues(forKeys: [.fileSizeKey])
    return Int64(vals?.fileSize ?? 0)
  }

  private static func parseOptionalRect(_ raw: [String: Any]?) -> CGRect? {
    guard let raw = raw else { return nil }
    let x = (raw["x"] as? NSNumber)?.doubleValue ?? 0
    let y = (raw["y"] as? NSNumber)?.doubleValue ?? 0
    let w = (raw["width"] as? NSNumber)?.doubleValue ?? 0
    let h = (raw["height"] as? NSNumber)?.doubleValue ?? 0
    guard w > 0, h > 0 else { return nil }
    return CGRect(x: x, y: y, width: w, height: h)
  }

  static func sanitizeFileName(_ raw: String, mimeType: String) -> String {
    let lastSegment = raw
      .replacingOccurrences(of: "\\", with: "/")
      .split(separator: "/")
      .last
      .map(String.init) ?? ""
    var cleaned = lastSegment.unicodeScalars.map { scalar -> String in
      if scalar.value < 0x20 || scalar.value == 0x7F { return "" }
      switch scalar {
      case "/", "\\", ":", "*", "?", "\"", "<", ">", "|": return "_"
      default: return String(scalar)
      }
    }.joined().trimmingCharacters(in: .whitespacesAndNewlines)
    while cleaned.hasPrefix(".") {
      cleaned.removeFirst()
    }
    if cleaned.isEmpty {
      cleaned = "botflow_file"
    }
    if (cleaned as NSString).pathExtension.isEmpty, let ext = inferredExtension(for: mimeType) {
      cleaned += ".\(ext)"
    }
    if cleaned.count > 180 {
      let ext = (cleaned as NSString).pathExtension
      let stem = (cleaned as NSString).deletingPathExtension
      let maxStem = max(1, 180 - (ext.isEmpty ? 0 : ext.count + 1))
      cleaned = ext.isEmpty ? String(stem.prefix(maxStem)) : "\(stem.prefix(maxStem)).\(ext)"
    }
    return cleaned
  }

  private static func inferredExtension(for mimeType: String) -> String? {
    let base = mimeType.split(separator: ";").first?
      .trimmingCharacters(in: .whitespacesAndNewlines).lowercased() ?? ""
    switch base {
    case "image/png": return "png"
    case "image/jpeg", "image/jpg": return "jpg"
    case "image/webp": return "webp"
    case "image/gif": return "gif"
    case "image/heic": return "heic"
    case "application/pdf": return "pdf"
    case "video/mp4": return "mp4"
    case "audio/mpeg": return "mp3"
    case "audio/wav", "audio/x-wav": return "wav"
    case "text/plain": return "txt"
    case "text/markdown": return "md"
    case "text/html": return "html"
    case "application/json": return "json"
    case "application/zip": return "zip"
    default: return nil
    }
  }

  private static func makeError(_ message: String) -> NSError {
    NSError(domain: "BotFlowTabletFileShare", code: -1, userInfo: [NSLocalizedDescriptionKey: message])
  }
}

import Flutter
import Foundation
import UIKit

/// Native iOS / iPadOS Flutter file share & save bridge (`BF-714`, channel `botflow.native/file_share`).
/// Accepts raw `bytes` (`FlutterStandardTypedData`), local `filePath`, or an `http`/`https` `url`
/// (with optional `authToken`), stages verified non-empty bytes (`<= 50 MiB`) into a bounded temp
/// directory (`bf_shared/<id>/<sanitizedName>`), and presents `UIActivityViewController`
/// (Photos / Files / AirDrop) with iPadOS `popoverPresentationController` anchoring.
final class BfFileShareBridge: NSObject, FlutterPlugin {
  static let channelName = "botflow.native/file_share"

  private static let maxFileBytes: Int = 50 * 1024 * 1024
  private static let maxStagedDirs: Int = 16
  private static let maxStagedAgeSec: TimeInterval = 24 * 60 * 60
  private static let stagingSubdir = "bf_shared"

  private let ioQueue = DispatchQueue(label: "com.botflow.portable.file_share.io")
  private lazy var downloadSession: URLSession = {
    let cfg = URLSessionConfiguration.ephemeral
    cfg.requestCachePolicy = .reloadIgnoringLocalCacheData
    cfg.timeoutIntervalForRequest = 60.0
    cfg.waitsForConnectivity = false
    return URLSession(configuration: cfg)
  }()

  static func register(with registrar: FlutterPluginRegistrar) {
    let channel = FlutterMethodChannel(
      name: channelName,
      binaryMessenger: registrar.messenger()
    )
    let instance = BfFileShareBridge()
    registrar.addMethodCallDelegate(instance, channel: channel)
  }

  func handle(_ call: FlutterMethodCall, result: @escaping FlutterResult) {
    switch call.method {
    case "shareFile", "saveOrShareFile", "saveAndShare", "saveFile", "shareBytes", "saveToGallery":
      handleShareFile(args: call.arguments as? [String: Any] ?? [:], result: result)
    default:
      result(FlutterMethodNotImplemented)
    }
  }

  private func handleShareFile(args: [String: Any], result: @escaping FlutterResult) {
    let rawName = (args["fileName"] as? String)
      ?? (args["file_name"] as? String)
      ?? (args["name"] as? String)
      ?? ""
    let rawMime = (args["mimeType"] as? String)
      ?? (args["mime_type"] as? String)
      ?? (args["mime"] as? String)
      ?? ""
    let typedBytes = (args["bytes"] as? FlutterStandardTypedData)
      ?? (args["data"] as? FlutterStandardTypedData)
    let rawPath = ((args["filePath"] as? String)
      ?? (args["file_path"] as? String)
      ?? (args["path"] as? String)
      ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let rawUrl = ((args["url"] as? String) ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let authToken = ((args["authToken"] as? String)
      ?? (args["auth_token"] as? String)
      ?? "").trimmingCharacters(in: .whitespacesAndNewlines)

    if let typed = typedBytes {
      ioQueue.async {
        self.stageAndPresent(
          payload: typed.data,
          rawName: rawName,
          rawMime: rawMime,
          fallbackName: "",
          result: result
        )
      }
      return
    }

    if !rawPath.isEmpty {
      ioQueue.async {
        let srcUrl = URL(fileURLWithPath: rawPath)
        guard let fileData = try? Data(contentsOf: srcUrl) else {
          Self.fail(result, "无法读取待分享文件")
          return
        }
        self.stageAndPresent(
          payload: fileData,
          rawName: rawName,
          rawMime: rawMime,
          fallbackName: srcUrl.lastPathComponent,
          result: result
        )
      }
      return
    }

    if !rawUrl.isEmpty {
      guard let url = URL(string: rawUrl),
            let scheme = url.scheme?.lowercased(),
            (scheme == "http" || scheme == "https"),
            let host = url.host,
            !host.isEmpty else {
        Self.fail(result, "无效的文件下载地址")
        return
      }
      var req = URLRequest(url: url)
      req.httpMethod = "GET"
      req.timeoutInterval = 60.0
      if !authToken.isEmpty {
        req.setValue("Bearer \(authToken)", forHTTPHeaderField: "Authorization")
      }
      downloadSession.dataTask(with: req) { [weak self] data, response, err in
        guard let self = self else { return }
        if let err = err {
          Self.fail(result, "文件下载失败：\(err.localizedDescription)")
          return
        }
        guard let httpResp = response as? HTTPURLResponse, httpResp.statusCode == 200 else {
          let code = (response as? HTTPURLResponse)?.statusCode ?? 0
          Self.fail(result, "文件下载失败（HTTP \(code)）")
          return
        }
        guard let data = data, !data.isEmpty else {
          Self.fail(result, "下载文件内容为空")
          return
        }
        let resolvedMime = !rawMime.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
          ? rawMime
          : (httpResp.mimeType ?? "")
        let fallbackName = httpResp.suggestedFilename ?? url.lastPathComponent
        self.ioQueue.async {
          self.stageAndPresent(
            payload: data,
            rawName: rawName,
            rawMime: resolvedMime,
            fallbackName: fallbackName,
            result: result
          )
        }
      }.resume()
      return
    }

    Self.fail(result, "缺少待保存文件内容")
  }

  private func stageAndPresent(
    payload: Data,
    rawName: String,
    rawMime: String,
    fallbackName: String,
    result: @escaping FlutterResult
  ) {
    guard !payload.isEmpty else {
      Self.fail(result, "文件内容为空，无法保存")
      return
    }
    guard payload.count <= Self.maxFileBytes else {
      Self.fail(result, "文件超过 50 MiB 上限")
      return
    }

    let preferredName = !rawName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
      ? rawName
      : fallbackName
    let safeName = Self.sanitizeFileName(preferredName, mimeType: rawMime)

    let stagedUrl: URL
    do {
      stagedUrl = try Self.stageBytes(payload, fileName: safeName)
    } catch {
      Self.fail(result, "暂存文件失败：\(error.localizedDescription)")
      return
    }

    let sizeBytes = payload.count
    DispatchQueue.main.async {
      guard let presenter = Self.topViewController() else {
        result(["ok": false, "error": "无法获取当前前台窗口以展示分享菜单"])
        return
      }
      let activityVC = UIActivityViewController(activityItems: [stagedUrl], applicationActivities: nil)
      if let popover = activityVC.popoverPresentationController {
        popover.sourceView = presenter.view
        popover.sourceRect = CGRect(
          x: presenter.view.bounds.midX,
          y: presenter.view.bounds.midY,
          width: 1,
          height: 1
        )
        popover.permittedArrowDirections = []
      }
      presenter.present(activityVC, animated: true) {
        result([
          "ok": true,
          "mode": "activity_sheet",
          "fileName": safeName,
          "sizeBytes": sizeBytes,
        ])
      }
    }
  }

  private static func fail(_ result: @escaping FlutterResult, _ message: String) {
    DispatchQueue.main.async {
      result(["ok": false, "error": message])
    }
  }

  private static func stageBytes(_ data: Data, fileName: String) throws -> URL {
    let fm = FileManager.default
    let rootDir = fm.temporaryDirectory.appendingPathComponent(stagingSubdir, isDirectory: true)
    try fm.createDirectory(at: rootDir, withIntermediateDirectories: true)
    let token = String(UUID().uuidString.prefix(8)).lowercased()
    let itemDir = rootDir.appendingPathComponent(token, isDirectory: true)
    try fm.createDirectory(at: itemDir, withIntermediateDirectories: true)
    let destUrl = itemDir.appendingPathComponent(fileName, isDirectory: false)
    try data.write(to: destUrl, options: [.atomic])
    pruneStagedDirs(in: rootDir, keepDirName: token)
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

  private static func topViewController() -> UIViewController? {
    let scenes = UIApplication.shared.connectedScenes
      .compactMap { $0 as? UIWindowScene }
      .filter { $0.activationState == .foregroundActive || $0.activationState == .foregroundInactive }
    let keyWindow = scenes
      .flatMap { $0.windows }
      .first(where: { $0.isKeyWindow })
      ?? scenes.flatMap { $0.windows }.first

    var current = keyWindow?.rootViewController
    while let presented = current?.presentedViewController {
      current = presented
    }
    return current
  }

  private static func sanitizeFileName(_ raw: String, mimeType: String) -> String {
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
}

import Foundation
import Photos
import PhotosUI
import UIKit
import UniformTypeIdentifiers

/// Native iPadOS file download & share bridge (`BF-711` / `BF-714` `host.download_file`).
/// Strictly validates that target URLs match the paired primary core host (`http`/`https`),
/// streams via the controller's pinned `URLSession`, verifies HTTP 200 and non-empty size
/// (`<= 50 MiB`), stages the exact original bytes under a bounded temp directory preserving
/// the sanitized filename, and presents `UIActivityViewController` anchored safely on iPadOS.
final class TabletFileShareBridge {
  private static let maxFileBytes: Int64 = 50 * 1024 * 1024
  private static let maxUploadBytes: Int64 = 512 * 1024 * 1024
  static let maxInlineBytes: Int64 = 16 * 1024 * 1024
  static let errAttachRemoteLimit16M = "BF_ATTACH_REMOTE_LIMIT_16M"
  private static let maxStagedDirs: Int = 16
  private static let maxStagedAgeSec: TimeInterval = 24 * 60 * 60
  private static let stagingSubdir = "bf_shared"

  private let secureStorage: TabletSecureStorageBridge
  private let ioQueue = DispatchQueue(label: "com.botflow.tablet.file_share.io")
  private var activePickerCoordinator: NativeMediaPickerCoordinator?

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

  /// Canonical `system.share` (`v3:201` B1): supports both Bot info cards (`text`/`title`/`shareUrl`)
  /// and paired-core file downloads (`url` + `fileName`) via native `UIActivityViewController`.
  func presentSystemShare(
    params: [String: Any],
    sessionProvider: (String, String?) -> URLSession,
    presentingViewController: UIViewController,
    completion: @escaping (Bool, Any?, String?) -> Void
  ) {
    let fileUrl = (params["fileUrl"] as? String ?? params["url"] as? String ?? "")
      .trimmingCharacters(in: .whitespacesAndNewlines)
    let hasFileName = !((params["fileName"] as? String ?? params["file_name"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
    if !fileUrl.isEmpty && hasFileName {
      handleDownloadFile(
        params: params,
        sessionProvider: sessionProvider,
        presentingViewController: presentingViewController,
        completion: completion
      )
      return
    }
    var items: [Any] = []
    let title = (params["title"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let text = (params["text"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let shareUrlStr = (params["shareUrl"] as? String ?? params["url"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    if !title.isEmpty && !text.isEmpty {
      items.append("\(title)\n\(text)")
    } else if !text.isEmpty {
      items.append(text)
    } else if !title.isEmpty {
      items.append(title)
    }
    if let shareUrl = URL(string: shareUrlStr), let sch = shareUrl.scheme?.lowercased(), sch == "http" || sch == "https" {
      items.append(shareUrl)
    }
    guard !items.isEmpty else {
      completion(true, ["ok": false, "error": "invalid_share_payload"], nil)
      return
    }
    let anchorRect = Self.parseOptionalRect(params["anchorRect"] as? [String: Any])
    DispatchQueue.main.async { [weak presentingViewController] in
      guard let hostVC = presentingViewController else {
        completion(true, ["ok": false, "error": "unsupported_on_host", "fallback": "clipboard_copy"], nil)
        return
      }
      var presenter = hostVC
      while let child = presenter.presentedViewController { presenter = child }
      let vc = UIActivityViewController(activityItems: items, applicationActivities: nil)
      if let pop = vc.popoverPresentationController {
        pop.sourceView = presenter.view
        pop.sourceRect = anchorRect ?? CGRect(x: presenter.view.bounds.midX, y: presenter.view.bounds.midY, width: 1, height: 1)
        pop.permittedArrowDirections = anchorRect == nil ? [] : .any
      }
      presenter.present(vc, animated: true) {
        completion(true, ["ok": true, "mode": "activity_sheet", "kind": "bot_info"], nil)
      }
    }
  }

  /// Canonical `media.pickAndUpload` (`v3:201` B1): opens native `PHPickerViewController` (photos)
  /// or `UIDocumentPickerViewController` (files) and streams the picked file directly to paired core
  /// `POST <apiBaseUrl>/file/upload` (`<= 512 MiB`). NEVER fakes with web `<input type="file">`.
  func pickAndUploadMedia(
    params: [String: Any],
    sessionProvider: @escaping (String, String?) -> URLSession,
    presentingViewController: UIViewController,
    completion: @escaping (Bool, Any?, String?) -> Void
  ) {
    let deliveryTarget = (params["deliveryTarget"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    let isInline = (deliveryTarget == "inline_base64")
    let reqMax = (params["maxInlineBytes"] as? NSNumber)?.int64Value ?? Self.maxInlineBytes
    let maxInline = reqMax > 0 ? min(reqMax, Self.maxInlineBytes) : Self.maxInlineBytes
    var uploadUrlOpt: URL? = nil
    var sessionOpt: URLSession? = nil
    var token = ""
    if !isInline {
      guard let meta = readPairedPrimaryMeta(),
            let baseStr = meta["apiBaseUrl"] as? String,
            let uploadUrl = URL(string: baseStr.trimmingCharacters(in: .whitespacesAndNewlines).trimmingCharacters(in: CharacterSet(charactersIn: "/")) + "/file/upload"),
            let scheme = uploadUrl.scheme?.lowercased(),
            scheme == "http" || scheme == "https" else {
        completion(true, ["ok": false, "error": "not_paired", "fallback": "web_file_picker"], nil)
        return
      }
      uploadUrlOpt = uploadUrl
      token = secureStorage.readString(key: "bf_auth_token") ?? ""
      sessionOpt = sessionProvider(scheme, currentPinnedSpki())
    }
    let source = (params["source"] as? String ?? "photo").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    if source == "photo" || source == "media" {
      let phStatus = PHPhotoLibrary.authorizationStatus(for: .readWrite)
      if phStatus == .denied || phStatus == .restricted {
        completion(true, ["ok": false, "error": "permission_denied", "fallback": "web_file_picker"], nil)
        return
      }
    }

    DispatchQueue.main.async { [weak self, weak presentingViewController] in
      guard let self = self, let hostVC = presentingViewController else {
        completion(true, ["ok": false, "error": "unsupported_on_host", "fallback": "web_file_picker"], nil)
        return
      }
      var presenter = hostVC
      while let child = presenter.presentedViewController { presenter = child }
      let coordinator = NativeMediaPickerCoordinator { [weak self] pickedUrl, fileName, errCode in
        self?.activePickerCoordinator = nil
        if let errCode = errCode {
          completion(true, ["ok": false, "error": errCode, "fallback": "web_file_picker"], nil)
          return
        }
        guard let localUrl = pickedUrl else {
          completion(true, ["ok": false, "error": "cancelled"], nil)
          return
        }
        if isInline {
          self?.readPickedFileInlineBase64(localUrl: localUrl, preferredName: fileName, maxInlineBytes: maxInline, completion: completion)
        } else if let uploadUrl = uploadUrlOpt, let session = sessionOpt {
          self?.streamPickedFileToCore(localUrl: localUrl, preferredName: fileName, uploadUrl: uploadUrl, authToken: token, session: session, completion: completion)
        }
      }
      self.activePickerCoordinator = coordinator
      if source == "file" || source == "document" {
        let picker = UIDocumentPickerViewController(forOpeningContentTypes: [.item], asCopy: true)
        picker.allowsMultipleSelection = false
        picker.delegate = coordinator
        presenter.present(picker, animated: true)
      } else {
        var cfg = PHPickerConfiguration(photoLibrary: .shared())
        cfg.selectionLimit = 1
        cfg.filter = .any(of: [.images, .videos])
        let picker = PHPickerViewController(configuration: cfg)
        picker.delegate = coordinator
        presenter.present(picker, animated: true)
      }
    }
  }

  /// Detects canonical MIME type from filename / URL extension (never hardcoding octet-stream for media).
  static func detectMimeType(for localUrl: URL, preferredName: String = "") -> String {
    let prefExt = (preferredName as NSString).pathExtension
      .trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    let urlExt = localUrl.pathExtension
      .trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    let ext = !prefExt.isEmpty ? prefExt : urlExt
    switch ext {
    case "jpg", "jpeg": return "image/jpeg"
    case "png": return "image/png"
    case "webp": return "image/webp"
    case "gif": return "image/gif"
    case "heic": return "image/heic"
    case "heif": return "image/heif"
    case "mp4": return "video/mp4"
    case "mov": return "video/quicktime"
    case "mp3": return "audio/mpeg"
    case "wav": return "audio/wav"
    case "pdf": return "application/pdf"
    case "txt": return "text/plain"
    case "md": return "text/markdown"
    case "html", "htm": return "text/html"
    case "json": return "application/json"
    case "zip": return "application/zip"
    default:
      if !ext.isEmpty, let ut = UTType(filenameExtension: ext), let mime = ut.preferredMIMEType, !mime.isEmpty {
        return mime
      }
      return "application/octet-stream"
    }
  }

  private func readPickedFileInlineBase64(localUrl: URL, preferredName: String, maxInlineBytes: Int64, completion: @escaping (Bool, Any?, String?) -> Void) {
    ioQueue.async {
      defer { try? FileManager.default.removeItem(at: localUrl) }
      let sizeBytes = Self.fileSizeBytes(at: localUrl)
      guard sizeBytes > 0 else { completion(true, ["ok": false, "error": "file_size_out_of_bounds"], nil); return }
      guard sizeBytes <= maxInlineBytes else {
        completion(true, ["ok": false, "code": Self.errAttachRemoteLimit16M, "error": Self.errAttachRemoteLimit16M, "maxInlineBytes": maxInlineBytes, "sizeBytes": sizeBytes], nil); return
      }
      let mime = Self.detectMimeType(for: localUrl, preferredName: preferredName)
      let safeName = Self.sanitizeFileName(preferredName, mimeType: mime)
      do {
        let data = try Data(contentsOf: localUrl)
        guard Int64(data.count) <= maxInlineBytes else { completion(true, ["ok": false, "code": Self.errAttachRemoteLimit16M, "error": Self.errAttachRemoteLimit16M, "maxInlineBytes": maxInlineBytes], nil); return }
        completion(true, ["ok": true, "deliveryMode": "inline_base64", "deliveryTarget": "inline_base64", "dataBase64": data.base64EncodedString(), "name": safeName, "fileName": safeName, "mime": mime, "mimeType": mime, "sizeBytes": Int64(data.count), "source": "native_picker", "nativePickerUsed": true], nil)
      } catch { completion(true, ["ok": false, "error": error.localizedDescription], nil) }
    }
  }

  private func streamPickedFileToCore(
    localUrl: URL,
    preferredName: String,
    uploadUrl: URL,
    authToken: String,
    session: URLSession,
    completion: @escaping (Bool, Any?, String?) -> Void
  ) {
    let sizeBytes = Self.fileSizeBytes(at: localUrl)
    guard sizeBytes > 0, sizeBytes <= Self.maxUploadBytes else {
      try? FileManager.default.removeItem(at: localUrl)
      completion(true, ["ok": false, "error": "file_size_out_of_bounds"], nil)
      return
    }
    let detectedMime = Self.detectMimeType(for: localUrl, preferredName: preferredName)
    let safeName = Self.sanitizeFileName(preferredName, mimeType: detectedMime)
    var req = URLRequest(url: uploadUrl)
    req.httpMethod = "POST"
    req.timeoutInterval = 120.0
    req.setValue(detectedMime, forHTTPHeaderField: "Content-Type")
    req.setValue(safeName, forHTTPHeaderField: "X-File-Name")
    if !authToken.isEmpty {
      req.setValue("Bearer \(authToken)", forHTTPHeaderField: "Authorization")
    }
    let task = session.uploadTask(with: req, fromFile: localUrl) { data, response, err in
      try? FileManager.default.removeItem(at: localUrl)
      if let err = err {
        completion(true, ["ok": false, "error": err.localizedDescription], nil)
        return
      }
      let status = (response as? HTTPURLResponse)?.statusCode ?? 0
      guard status >= 200 && status < 300 else {
        completion(true, ["ok": false, "error": "upload_http_\(status)"], nil)
        return
      }
      var uploadedPath = ""
      if let data = data,
         let parsed = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
        uploadedPath = (parsed["path"] as? String)
          ?? ((parsed["result"] as? [String: Any])?["path"] as? String)
          ?? ""
      }
      guard !uploadedPath.isEmpty else {
        completion(true, ["ok": false, "error": "upload_missing_path"], nil)
        return
      }
      completion(true, [
        "ok": true,
        "path": uploadedPath,
        "name": safeName,
        "fileName": safeName,
        "mime": detectedMime,
        "mimeType": detectedMime,
        "sizeBytes": sizeBytes,
        "source": "native_picker",
        "nativePickerUsed": true,
      ], nil)
    }
    task.resume()
  }

  private static func makeError(_ message: String) -> NSError {
    NSError(domain: "BotFlowTabletFileShare", code: -1, userInfo: [NSLocalizedDescriptionKey: message])
  }
}

private final class NativeMediaPickerCoordinator: NSObject, PHPickerViewControllerDelegate, UIDocumentPickerDelegate {
  private let onFinish: (URL?, String, String?) -> Void
  private var finished = false

  init(onFinish: @escaping (URL?, String, String?) -> Void) {
    self.onFinish = onFinish
  }

  private func complete(_ url: URL?, _ name: String, _ err: String?) {
    guard !finished else { return }
    finished = true
    onFinish(url, name, err)
  }

  func picker(_ picker: PHPickerViewController, didFinishPicking results: [PHPickerResult]) {
    picker.dismiss(animated: true)
    guard let first = results.first else {
      complete(nil, "", "cancelled")
      return
    }
    let provider = first.itemProvider
    let typeId = provider.registeredTypeIdentifiers.first ?? UTType.data.identifier
    let suggested = provider.suggestedName ?? "media_upload"
    provider.loadFileRepresentation(forTypeIdentifier: typeId) { [weak self] tempUrl, err in
      if let err = err {
        self?.complete(nil, suggested, err.localizedDescription)
        return
      }
      guard let src = tempUrl else {
        self?.complete(nil, suggested, "unsupported_on_host")
        return
      }
      let srcName = src.lastPathComponent
      let resolvedName: String
      if (srcName as NSString).pathExtension.isEmpty,
         let utExt = UTType(typeId)?.preferredFilenameExtension, !utExt.isEmpty {
        resolvedName = "\(srcName.isEmpty ? suggested : srcName).\(utExt)"
      } else {
        resolvedName = srcName.isEmpty ? suggested : srcName
      }
      let dst = FileManager.default.temporaryDirectory.appendingPathComponent("bf_up_\(UUID().uuidString.prefix(8))_\(resolvedName)")
      do {
        try FileManager.default.copyItem(at: src, to: dst)
        self?.complete(dst, resolvedName, nil)
      } catch {
        self?.complete(nil, suggested, error.localizedDescription)
      }
    }
  }

  func documentPicker(_ controller: UIDocumentPickerViewController, didPickDocumentsAt urls: [URL]) {
    guard let url = urls.first else {
      complete(nil, "", "cancelled")
      return
    }
    complete(url, url.lastPathComponent, nil)
  }

  func documentPickerWasCancelled(_ controller: UIDocumentPickerViewController) {
    complete(nil, "", "cancelled")
  }
}

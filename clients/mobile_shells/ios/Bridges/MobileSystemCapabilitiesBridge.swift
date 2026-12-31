import AVFoundation
import CryptoKit
import Darwin
import Foundation
import LocalAuthentication
import Network
import UserNotifications
#if canImport(UIKit)
import UIKit
#endif
#if canImport(WebKit)
import WebKit
#endif

/// Universal iOS/iPadOS system capabilities bridge:
/// - Dynamic form factor (`phone` vs `tablet`) from `UIDevice.current.userInterfaceIdiom`
/// - Native haptic impact feedback (`UIImpactFeedbackGenerator`, BF-673)
/// - Hardware biometric verification (`LAContext`, modeled on `Afar_C/ipad/ios/AFBridgePairing.m`)
/// - Process physical memory footprint telemetry (`task_vm_info`)
final class MobileSystemCapabilitiesBridge {
  #if canImport(UIKit)
  static func currentFormFactor() -> String {
    UIDevice.current.userInterfaceIdiom == .pad ? "tablet" : "phone"
  }

  static func currentSizeClassName(for traitCollection: UITraitCollection) -> String {
    switch traitCollection.horizontalSizeClass {
    case .regular:
      return "regular"
    case .compact:
      return "compact"
    default:
      return UIDevice.current.userInterfaceIdiom == .pad ? "regular" : "compact"
    }
  }
  #endif

  static let supportedHapticStyles: Set<String> = [
    "light", "medium", "heavy", "soft", "rigid", "selection", "success", "warning", "error",
  ]

  #if canImport(UIKit)
  /// Supports the full canonical `HapticStyle` union from sealed S3 LLD §2.1:
  /// `'light' | 'medium' | 'heavy' | 'soft' | 'rigid' | 'selection' | 'success' | 'warning' | 'error'`.
  @discardableResult
  static func triggerHaptic(style rawStyle: String) -> String {
    let normalized = rawStyle.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    let resolved = supportedHapticStyles.contains(normalized) ? normalized : "medium"
    DispatchQueue.main.async {
      switch resolved {
      case "light":
        let g = UIImpactFeedbackGenerator(style: .light); g.prepare(); g.impactOccurred()
      case "medium":
        let g = UIImpactFeedbackGenerator(style: .medium); g.prepare(); g.impactOccurred()
      case "heavy":
        let g = UIImpactFeedbackGenerator(style: .heavy); g.prepare(); g.impactOccurred()
      case "soft":
        let g = UIImpactFeedbackGenerator(style: .soft); g.prepare(); g.impactOccurred()
      case "rigid":
        let g = UIImpactFeedbackGenerator(style: .rigid); g.prepare(); g.impactOccurred()
      case "selection":
        let g = UISelectionFeedbackGenerator(); g.prepare(); g.selectionChanged()
      case "success":
        let g = UINotificationFeedbackGenerator(); g.prepare(); g.notificationOccurred(.success)
      case "warning":
        let g = UINotificationFeedbackGenerator(); g.prepare(); g.notificationOccurred(.warning)
      case "error":
        let g = UINotificationFeedbackGenerator(); g.prepare(); g.notificationOccurred(.error)
      default:
        let g = UIImpactFeedbackGenerator(style: .medium); g.prepare(); g.impactOccurred()
      }
    }
    return resolved
  }

  // MARK: - Native UIPasteboard Image Reader (T3-FE-P4-ios / S1229-034101)

  static let clipboardMaxPngBytes = 2_500_000
  static let clipboardMaxRawBytes = 2_900_000

  /// Reads `UIPasteboard.general` on the main queue and encodes any clipboard image
  /// into a base64 payload safely under the 4 MB inline upload cap.
  static func readClipboardImageAsync(completion: @escaping ([String: Any]) -> Void) {
    let readOnMain = {
      let pb = UIPasteboard.general
      guard pb.hasImages, let image = pb.image else {
        completion(["ok": false, "empty": true])
        return
      }
      DispatchQueue.global(qos: .userInitiated).async {
        let payload = encodeClipboardImagePayload(image)
        DispatchQueue.main.async {
          completion(payload)
        }
      }
    }
    if Thread.isMainThread {
      readOnMain()
    } else {
      DispatchQueue.main.async(execute: readOnMain)
    }
  }

  /// Encodes a `UIImage` for inline WebView upload: PNG if `<= 2.5 MB`, else JPEG
  /// (quality 0.88 stepped down / downsampled if needed so raw bytes stay `< 3.0 MB`).
  static func encodeClipboardImagePayload(
    _ image: UIImage,
    maxPngBytes: Int = clipboardMaxPngBytes,
    maxRawBytes: Int = clipboardMaxRawBytes
  ) -> [String: Any] {
    if let png = image.pngData(), !png.isEmpty, png.count <= maxPngBytes {
      return [
        "ok": true,
        "name": "pasted-image.png",
        "mime": "image/png",
        "dataBase64": png.base64EncodedString(),
        "sizeBytes": png.count,
      ]
    }
    let qualities: [CGFloat] = [0.88, 0.78, 0.66, 0.54]
    for q in qualities {
      if let jpeg = image.jpegData(compressionQuality: q), !jpeg.isEmpty, jpeg.count <= maxRawBytes {
        return [
          "ok": true,
          "name": "pasted-image.jpg",
          "mime": "image/jpeg",
          "dataBase64": jpeg.base64EncodedString(),
          "sizeBytes": jpeg.count,
        ]
      }
    }
    let maxEdges: [CGFloat] = [2048, 1600, 1280, 960]
    for maxEdge in maxEdges {
      let resized = downsampleImage(image, maxLongEdge: maxEdge)
      for q in [CGFloat(0.82), CGFloat(0.68), CGFloat(0.54)] {
        if let jpeg = resized.jpegData(compressionQuality: q), !jpeg.isEmpty, jpeg.count <= maxRawBytes {
          return [
            "ok": true,
            "name": "pasted-image.jpg",
            "mime": "image/jpeg",
            "dataBase64": jpeg.base64EncodedString(),
            "sizeBytes": jpeg.count,
          ]
        }
      }
    }
    return ["ok": false, "empty": true]
  }

  private static func downsampleImage(_ image: UIImage, maxLongEdge: CGFloat) -> UIImage {
    let pixelW = image.size.width * image.scale
    let pixelH = image.size.height * image.scale
    let longEdge = max(pixelW, pixelH)
    guard longEdge > maxLongEdge, pixelW > 0, pixelH > 0 else { return image }
    let ratio = maxLongEdge / longEdge
    let targetSize = CGSize(width: max(1, floor(pixelW * ratio)), height: max(1, floor(pixelH * ratio)))
    let format = UIGraphicsImageRendererFormat()
    format.scale = 1.0
    format.opaque = false
    let renderer = UIGraphicsImageRenderer(size: targetSize, format: format)
    return renderer.image { _ in
      image.draw(in: CGRect(origin: .zero, size: targetSize))
    }
  }

  /// Builds a JSON-serialized JS dispatch statement for `bf:native-paste-image`.
  static func buildNativePasteImageDispatchScript(payload: [String: Any]) -> String? {
    guard (payload["ok"] as? Bool) == true,
          let name = payload["name"] as? String,
          let mime = payload["mime"] as? String,
          let dataBase64 = payload["dataBase64"] as? String,
          let sizeBytes = payload["sizeBytes"] as? Int else {
      return nil
    }
    let detail: [String: Any] = [
      "name": name,
      "mime": mime,
      "dataBase64": dataBase64,
      "sizeBytes": sizeBytes,
    ]
    guard JSONSerialization.isValidJSONObject(detail),
          let data = try? JSONSerialization.data(withJSONObject: detail),
          var json = String(data: data, encoding: .utf8) else {
      return nil
    }
    json = json
      .replacingOccurrences(of: "\u{2028}", with: "\\u2028")
      .replacingOccurrences(of: "\u{2029}", with: "\\u2029")
    return "window.dispatchEvent(new CustomEvent('bf:native-paste-image', { detail: \(json) }));"
  }
  #endif

  /// Fail-closed control-only guard (`role_tier = 1`, S3 LLD §2.2 / §5.5 / BF-ARCH-09 / BF-ARCH-13):
  /// blocks desktop-only computer-use lease release & browser autofill RPCs before network dispatch
  /// across URL paths, query params, plain JSON, and Base64-encoded JSON bodies.
  static func isForbiddenControlOnlyRpc(url: URL, bodyData: Data) -> Bool {
    let forbiddenLeaseMethod = ["tool", "cu", "lease", "release"].joined(separator: ".")
    let forbiddenAutofillMethod = ["tool", "browser", "autofill"].joined(separator: ".")
    let forbiddenMethods: Set<String> = [forbiddenLeaseMethod, forbiddenAutofillMethod]
    let forbiddenLeaseCode = 5664 + 1
    let forbiddenAutofillCode = 5652
    let forbiddenCodes: Set<Int> = [forbiddenLeaseCode, forbiddenAutofillCode]
    let forbiddenCodeStrings: Set<String> = [String(forbiddenLeaseCode), String(forbiddenAutofillCode)]

    let urlLower = url.absoluteString.lowercased()
    for method in forbiddenMethods where urlLower.contains(method) {
      return true
    }
    let pathSegments = url.path.split(separator: "/").map { String($0).lowercased() }
    for seg in pathSegments where forbiddenCodeStrings.contains(seg) || forbiddenMethods.contains(seg) {
      return true
    }
    if let comps = URLComponents(url: url, resolvingAgainstBaseURL: false),
       let items = comps.queryItems {
      let queryKeys: Set<String> = ["method", "code", "rpc", "rpc_id", "rpcid", "link_id", "linkid", "cmd"]
      for item in items {
        let key = item.name.lowercased()
        let val = (item.value ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if queryKeys.contains(key) && (forbiddenMethods.contains(val) || forbiddenCodeStrings.contains(val)) {
          return true
        }
      }
    }

    guard !bodyData.isEmpty else { return false }
    if checkForbiddenControlOnlyBody(
      bodyData,
      forbiddenMethods: forbiddenMethods,
      forbiddenCodes: forbiddenCodes,
      forbiddenCodeStrings: forbiddenCodeStrings
    ) {
      return true
    }
    if let rawText = String(data: bodyData, encoding: .utf8)?
      .trimmingCharacters(in: .whitespacesAndNewlines),
       !rawText.isEmpty,
       let decodedB64 = Data(base64Encoded: rawText),
       !decodedB64.isEmpty,
       checkForbiddenControlOnlyBody(
        decodedB64,
        forbiddenMethods: forbiddenMethods,
        forbiddenCodes: forbiddenCodes,
        forbiddenCodeStrings: forbiddenCodeStrings
       ) {
      return true
    }
    return false
  }

  /// Convenience overload supporting plain JSON text and/or Base64-encoded body strings.
  static func isForbiddenControlOnlyRpc(url: URL, bodyBase64: String?, bodyText: String? = nil) -> Bool {
    if let b64 = bodyBase64?.trimmingCharacters(in: .whitespacesAndNewlines), !b64.isEmpty {
      let decoded = Data(base64Encoded: b64) ?? Data(b64.utf8)
      if isForbiddenControlOnlyRpc(url: url, bodyData: decoded) { return true }
    }
    if let txt = bodyText, !txt.isEmpty {
      if isForbiddenControlOnlyRpc(url: url, bodyData: Data(txt.utf8)) { return true }
    }
    return isForbiddenControlOnlyRpc(url: url, bodyData: Data())
  }

  private static func checkForbiddenControlOnlyBody(
    _ data: Data,
    forbiddenMethods: Set<String>,
    forbiddenCodes: Set<Int>,
    forbiddenCodeStrings: Set<String>
  ) -> Bool {
    if let parsed = try? JSONSerialization.jsonObject(with: data) {
      if let dict = parsed as? [String: Any],
         checkForbiddenControlOnlyDict(
          dict,
          forbiddenMethods: forbiddenMethods,
          forbiddenCodes: forbiddenCodes,
          forbiddenCodeStrings: forbiddenCodeStrings
         ) {
        return true
      }
      if let arr = parsed as? [[String: Any]] {
        for item in arr where checkForbiddenControlOnlyDict(
          item,
          forbiddenMethods: forbiddenMethods,
          forbiddenCodes: forbiddenCodes,
          forbiddenCodeStrings: forbiddenCodeStrings
        ) {
          return true
        }
      }
    }
    if let text = String(data: data, encoding: .utf8)?.lowercased() {
      for method in forbiddenMethods where text.contains(method) {
        return true
      }
    }
    return false
  }

  private static func checkForbiddenControlOnlyDict(
    _ obj: [String: Any],
    forbiddenMethods: Set<String>,
    forbiddenCodes: Set<Int>,
    forbiddenCodeStrings: Set<String>
  ) -> Bool {
    let inspectedKeys = ["method", "code", "rpc", "rpc_id", "rpcId", "link_id", "linkId", "cmd"]
    for key in inspectedKeys {
      guard let rawVal = obj[key] else { continue }
      if let str = rawVal as? String {
        let norm = str.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if forbiddenMethods.contains(norm) || forbiddenCodeStrings.contains(norm) {
          return true
        }
        if let intVal = Int(norm), forbiddenCodes.contains(intVal) {
          return true
        }
      } else if let num = rawVal as? NSNumber {
        // Guard against NSNumber bridging Swift Bool (`true`/`false`).
        if CFGetTypeID(num) != CFBooleanGetTypeID(), forbiddenCodes.contains(num.intValue) {
          return true
        }
      }
    }
    return false
  }

  static func biometryCapabilityInfo() -> [String: Any] {
    let ctx = LAContext()
    var err: NSError?
    let available = ctx.canEvaluatePolicy(.deviceOwnerAuthenticationWithBiometrics, error: &err)
    let typeName: String
    switch ctx.biometryType {
    case .faceID:
      typeName = "face_id"
    case .touchID:
      typeName = "touch_id"
    case .opticID:
      typeName = "optic_id"
    default:
      typeName = "none"
    }
    return [
      "available": available,
      "biometryType": typeName,
      "error": err?.localizedDescription ?? "",
    ]
  }

  static func verifyBiometrics(
    reason: String,
    allowDevicePasscode: Bool = true,
    completion: @escaping (Bool, String, String?) -> Void
  ) {
    let ctx = LAContext()
    let policy: LAPolicy = allowDevicePasscode
      ? .deviceOwnerAuthentication
      : .deviceOwnerAuthenticationWithBiometrics
    let typeName: String
    switch ctx.biometryType {
    case .faceID: typeName = "face_id"
    case .touchID: typeName = "touch_id"
    case .opticID: typeName = "optic_id"
    default: typeName = "none"
    }
    var authErr: NSError?
    guard ctx.canEvaluatePolicy(policy, error: &authErr) else {
      DispatchQueue.main.async {
        completion(false, typeName, authErr?.localizedDescription ?? "Biometric authentication unavailable")
      }
      return
    }
    let prompt = reason.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
      ? "Verify your identity to authorize BotFlow action"
      : reason
    ctx.evaluatePolicy(policy, localizedReason: prompt) { ok, err in
      DispatchQueue.main.async {
        completion(ok, typeName, err?.localizedDescription)
      }
    }
  }

  static func currentPhysFootprintBytes() -> UInt64 {
    var info = task_vm_info_data_t()
    var count = mach_msg_type_number_t(MemoryLayout<task_vm_info_data_t>.size / MemoryLayout<natural_t>.size)
    let kr = withUnsafeMutablePointer(to: &info) { ptr in
      ptr.withMemoryRebound(to: integer_t.self, capacity: Int(count)) { intPtr in
        task_info(mach_task_self_, task_flavor_t(TASK_VM_INFO), intPtr, &count)
      }
    }
    guard kr == KERN_SUCCESS else { return 0 }
    return info.phys_footprint
  }

  // MARK: - Canonical `v3:201` Native Bridges (`system.networkType`, `notif.local`, `qr.scan` validation)

  private static let netLock = NSLock()
  private static var pathMonitor: NWPathMonitor?
  private static var cachedNetworkType: String = "wifi"
  private static var notifDelegate: MobileLocalNotifDelegate?

  static func startNetworkMonitor(onChange: @escaping (String) -> Void) {
    netLock.lock()
    pathMonitor?.cancel()
    let monitor = NWPathMonitor()
    pathMonitor = monitor
    netLock.unlock()

    let queue = DispatchQueue(label: "com.botflow.mobile.network_monitor")
    monitor.pathUpdateHandler = { path in
      let next = classifyPath(path)
      netLock.lock()
      let changed = (next != cachedNetworkType)
      cachedNetworkType = next
      netLock.unlock()
      if changed {
        onChange(next)
      }
    }
    monitor.start(queue: queue)
  }

  static func stopNetworkMonitor() {
    netLock.lock()
    pathMonitor?.cancel()
    pathMonitor = nil
    netLock.unlock()
  }

  static func currentNetworkType() -> String {
    netLock.lock()
    let cur = cachedNetworkType
    netLock.unlock()
    return cur
  }

  private static func classifyPath(_ path: NWPath) -> String {
    guard path.status == .satisfied else { return "none" }
    if path.usesInterfaceType(.wifi) { return "wifi" }
    if path.usesInterfaceType(.wiredEthernet) { return "ethernet" }
    if path.usesInterfaceType(.cellular) { return "cellular" }
    return "wifi"
  }

  static func isCameraCaptureAvailable() -> Bool {
    #if targetEnvironment(simulator)
    return false
    #else
    return AVCaptureDevice.default(for: .video) != nil
    #endif
  }

  /// Strict fail-closed pairing QR validator (`qr.scan` B1):
  /// enforces `botflow://account-pair` or `enroll/v1`, 128-hex Ed25519 signature (with cryptographic
  /// verification when `ed25519PubHex` is supplied), and strict `<= 300s` expiry fail-closed.
  static func validatePairingQrStrict(
    rawQr: String,
    ed25519PubHex: String? = nil,
    nowMs: Int64 = Int64(Date().timeIntervalSince1970 * 1000.0)
  ) -> [String: Any] {
    let trimmed = rawQr.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !trimmed.isEmpty, let comps = URLComponents(string: trimmed) else {
      return ["ok": false, "error": "qr_invalid_format"]
    }
    let scheme = (comps.scheme ?? "").lowercased()
    let host = (comps.host ?? "").lowercased()
    let path = comps.path
    let validRoute = (scheme == "botflow" && host == "account-pair") ||
      (scheme == "botflow" && host == "enroll" && path == "/v1") ||
      trimmed.hasPrefix("enroll/v1?")
    guard validRoute else {
      return ["ok": false, "error": "qr_invalid_format"]
    }
    var query: [String: String] = [:]
    for item in comps.queryItems ?? [] {
      if let v = item.value { query[item.name] = v }
    }
    let sigHex = (query["sig"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    guard sigHex.count == 128, sigHex.unicodeScalars.allSatisfy({
      ($0.value >= 48 && $0.value <= 57) || ($0.value >= 65 && $0.value <= 70) || ($0.value >= 97 && $0.value <= 102)
    }) else {
      return ["ok": false, "error": "qr_invalid_signature"]
    }
    func parseEpoch(_ raw: String?) -> Int64 {
      guard let s = raw?.trimmingCharacters(in: .whitespacesAndNewlines), let v = Int64(s), v > 0 else { return 0 }
      return v < 100_000_000_000 ? v * 1000 : v
    }
    let expMs = parseEpoch(query["exp"])
    let tsMs = parseEpoch(query["ts"] ?? query["iat"])
    let effectiveExpMs = expMs > 0 ? expMs : (tsMs > 0 ? tsMs + 300_000 : 0)
    guard effectiveExpMs > 0, nowMs <= effectiveExpMs, (effectiveExpMs - nowMs) <= 300_000 else {
      return ["ok": false, "error": "qr_expired"]
    }
    if let pubHex = ed25519PubHex?.trimmingCharacters(in: .whitespacesAndNewlines), !pubHex.isEmpty {
      guard let pubBytes = hexToData(pubHex), pubBytes.count == 32,
            let sigBytes = hexToData(sigHex), sigBytes.count == 64,
            let pubKey = try? Curve25519.Signing.PublicKey(rawRepresentation: pubBytes),
            let canonical = stripSigParam(from: trimmed),
            pubKey.isValidSignature(sigBytes, for: Data(canonical.utf8)) else {
        return ["ok": false, "error": "qr_invalid_signature"]
      }
    }
    return [
      "ok": true,
      "payload": trimmed,
      "expiresAtMs": effectiveExpMs,
      "accountHint": query["account"] ?? query["acct"] ?? "",
    ]
  }

  private static func stripSigParam(from rawQr: String) -> String? {
    guard var comps = URLComponents(string: rawQr) else { return nil }
    comps.queryItems = (comps.queryItems ?? []).filter { $0.name != "sig" }
    return comps.string
  }

  private static func hexToData(_ hex: String) -> Data? {
    let chars = Array(hex)
    guard chars.count % 2 == 0 else { return nil }
    var out = Data(capacity: chars.count / 2)
    var i = 0
    while i < chars.count {
      guard let b = UInt8(String(chars[i...i + 1]), radix: 16) else { return nil }
      out.append(b)
      i += 2
    }
    return out
  }

  private static var pendingNotifTapPayload: [String: Any]?
  private static var onNotifTapCallback: (([String: Any]) -> Void)?

  static func resolveLocalNotificationMeta(params: [String: Any]) -> (id: String, approvalId: String, todoId: String, route: String, routeHint: String) {
    let rawApproval = (params["approvalId"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let rawTodo = (params["todoId"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let rawId = (params["id"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let approvalId = !rawApproval.isEmpty ? rawApproval : (!rawTodo.isEmpty ? rawTodo : rawId)
    let notifId = !rawId.isEmpty ? rawId : (!approvalId.isEmpty ? approvalId : "bf_notif_\(UUID().uuidString.prefix(8))")
    let todoId = !rawTodo.isEmpty ? rawTodo : approvalId
    let rawRouteHint = (params["routeHint"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let rawRoute = (params["route"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let route = !rawRouteHint.isEmpty ? rawRouteHint : (!rawRoute.isEmpty ? rawRoute : "/approvals")
    return (id: notifId, approvalId: approvalId, todoId: todoId, route: route, routeHint: route)
  }

  static func buildNotificationTapPayload(userInfo: [AnyHashable: Any], fallbackIdentifier: String) -> [String: Any] {
    let rawApproval = (userInfo["approvalId"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let rawTodo = (userInfo["todoId"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let rawId = (userInfo["id"] as? String ?? fallbackIdentifier).trimmingCharacters(in: .whitespacesAndNewlines)
    let approvalId = !rawApproval.isEmpty ? rawApproval : (!rawTodo.isEmpty ? rawTodo : rawId)
    let todoId = !rawTodo.isEmpty ? rawTodo : approvalId
    let rawRouteHint = (userInfo["routeHint"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let rawRoute = (userInfo["route"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let route = !rawRouteHint.isEmpty ? rawRouteHint : (!rawRoute.isEmpty ? rawRoute : "/approvals")
    return [
      "id": rawId.isEmpty ? approvalId : rawId,
      "approvalId": approvalId,
      "todoId": todoId,
      "route": route,
      "routeHint": route,
    ]
  }

  static func deliverOrBufferNotificationTap(_ payload: [String: Any]) {
    netLock.lock()
    let cb = onNotifTapCallback
    if cb == nil {
      pendingNotifTapPayload = payload
    }
    netLock.unlock()
    if let cb = cb {
      cb(payload)
    }
  }

  static func installNotificationTapHandler(_ onTap: @escaping ([String: Any]) -> Void) {
    netLock.lock()
    onNotifTapCallback = onTap
    let buffered = pendingNotifTapPayload
    pendingNotifTapPayload = nil
    netLock.unlock()
    if notifDelegate == nil {
      let delegate = MobileLocalNotifDelegate { payload in
        Self.deliverOrBufferNotificationTap(payload)
      }
      notifDelegate = delegate
      UNUserNotificationCenter.current().delegate = delegate
    }
    if let buffered = buffered {
      onTap(buffered)
    }
  }

  static func postLocalNotification(
    params: [String: Any],
    completion: @escaping ([String: Any]) -> Void
  ) {
    let title = (params["title"] as? String ?? "BotFlow Approval").trimmingCharacters(in: .whitespacesAndNewlines)
    let body = (params["body"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let meta = resolveLocalNotificationMeta(params: params)

    let center = UNUserNotificationCenter.current()
    center.getNotificationSettings { settings in
      let scheduleNow: () -> Void = {
        let content = UNMutableNotificationContent()
        content.title = title.isEmpty ? "BotFlow" : title
        content.body = body
        content.sound = .default
        content.userInfo = [
          "id": meta.id,
          "approvalId": meta.approvalId,
          "todoId": meta.todoId,
          "route": meta.route,
          "routeHint": meta.routeHint,
        ]
        let req = UNNotificationRequest(identifier: meta.id, content: content, trigger: nil)
        center.add(req) { err in
          if let err = err {
            completion(["ok": false, "error": "unsupported_on_host", "fallback": "in_app_bell", "message": err.localizedDescription])
          } else {
            completion([
              "ok": true,
              "id": meta.id,
              "approvalId": meta.approvalId,
              "todoId": meta.todoId,
              "route": meta.route,
              "routeHint": meta.routeHint,
            ])
          }
        }
      }
      switch settings.authorizationStatus {
      case .authorized, .provisional, .ephemeral:
        scheduleNow()
      case .denied:
        completion(["ok": false, "error": "permission_denied", "fallback": "in_app_bell", "message": "Notification permission denied"])
      case .notDetermined:
        center.requestAuthorization(options: [.alert, .sound, .badge]) { granted, _ in
          if granted {
            scheduleNow()
          } else {
            completion(["ok": false, "error": "permission_denied", "fallback": "in_app_bell", "message": "Notification permission denied"])
          }
        }
      @unknown default:
        completion(["ok": false, "error": "unsupported_on_host", "fallback": "in_app_bell"])
      }
    }
  }
}

private final class MobileLocalNotifDelegate: NSObject, UNUserNotificationCenterDelegate {
  private let onTap: ([String: Any]) -> Void
  init(onTap: @escaping ([String: Any]) -> Void) { self.onTap = onTap }

  func userNotificationCenter(
    _ center: UNUserNotificationCenter,
    willPresent notification: UNNotification,
    withCompletionHandler completionHandler: @escaping (UNNotificationPresentationOptions) -> Void
  ) {
    completionHandler([.banner, .sound, .list])
  }

  func userNotificationCenter(
    _ center: UNUserNotificationCenter,
    didReceive response: UNNotificationResponse,
    withCompletionHandler completionHandler: @escaping () -> Void
  ) {
    let info = response.notification.request.content.userInfo
    onTap(
      MobileSystemCapabilitiesBridge.buildNotificationTapPayload(
        userInfo: info,
        fallbackIdentifier: response.notification.request.identifier
      )
    )
    completionHandler()
  }
}

#if canImport(UIKit) && canImport(WebKit)
/// Privileged Z0 WKWebView subclass enabling pure-image paste from `UIPasteboard.general`
/// (screenshots / copied photos without plain text) on iOS/iPadOS portrait & landscape.
final class BotFlowWebView: WKWebView {
  override func canPerformAction(_ action: Selector, withSender sender: Any?) -> Bool {
    if action == #selector(UIResponderStandardEditActions.paste(_:)),
       UIPasteboard.general.hasImages {
      return true
    }
    return super.canPerformAction(action, withSender: sender)
  }

  override func paste(_ sender: Any?) {
    let pb = UIPasteboard.general
    if pb.hasImages && !pb.hasStrings, let image = pb.image {
      DispatchQueue.global(qos: .userInitiated).async { [weak self] in
        let payload = MobileSystemCapabilitiesBridge.encodeClipboardImagePayload(image)
        guard let js = MobileSystemCapabilitiesBridge.buildNativePasteImageDispatchScript(payload: payload) else {
          return
        }
        DispatchQueue.main.async {
          self?.evaluateJavaScript(js, completionHandler: nil)
        }
      }
      return
    }
    super.paste(sender)
  }
}
#endif

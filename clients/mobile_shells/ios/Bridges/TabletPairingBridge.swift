import AVFoundation
import CryptoKit
import Darwin
import Foundation
import Security
import UIKit

/// Real iPadOS pairing & LAN discovery bridge aligned 1:1 with `clients/portable` + C11 `botflow-core`:
/// - LAN auto-discovery via RFC 1918 `/24` concurrent HTTP `:41689/rpc` `dm.ping` scan (`BF-391`)
/// - Real `botflow://account-pair?...` QR pairing via `POST /rpc/sensitive` `dev.cluster.enroll(action: "join_qr")`
/// - Direct Account + Passphrase + LAN Host login via `POST /rpc/sensitive` `dev.cluster.enroll(action: "login")`
/// - Optional fail-closed TLS SPKI SHA-256 pinning when `https://` + 64-hex SPKI fingerprint is supplied
/// - Persists `session_token` & primary metadata securely in iPadOS Keychain (`TabletSecureStorageBridge`).
final class TabletPairingBridge: NSObject {
  static let discoveryUdpPort: UInt16 = 45889
  static let defaultHttpPort: Int = 41689
  private static let devClusterEnrollLinkId: Int = 6421
  private static let maxQrValidityMs: Int64 = 300_000
  private static let sha256HexRe = try! NSRegularExpression(pattern: "^[0-9a-f]{64}$")
  private static let sig128HexRe = try! NSRegularExpression(pattern: "^[0-9a-fA-F]{128}$")

  private let secureStorage: TabletSecureStorageBridge

  init(secureStorage: TabletSecureStorageBridge) {
    self.secureStorage = secureStorage
    super.init()
  }

  // MARK: - QR Pairing

  func pairPrimary(
    presentingViewController: UIViewController,
    fallbackHost: String? = nil,
    fallbackPort: Int? = nil,
    completion: @escaping (Result<[String: Any], Error>) -> Void
  ) {
    let presentScanner: () -> Void = { [weak self] in
      let scanner = TabletQrScanSheet { [weak self] rawQr, scanErr in
        guard let self = self else { return }
        if let scanErr = scanErr {
          completion(.failure(Self.makeError(scanErr)))
          return
        }
        guard let qrText = rawQr, !qrText.isEmpty else {
          completion(.failure(Self.makeError("已取消扫码配对")))
          return
        }
        self.verifyAndEnroll(
          qrPayload: qrText,
          fallbackHost: fallbackHost,
          fallbackPort: fallbackPort,
          completion: completion
        )
      }
      scanner.modalPresentationStyle = .fullScreen
      presentingViewController.present(scanner, animated: true)
    }

    let status = AVCaptureDevice.authorizationStatus(for: .video)
    switch status {
    case .authorized:
      DispatchQueue.main.async(execute: presentScanner)
    case .notDetermined:
      AVCaptureDevice.requestAccess(for: .video) { granted in
        DispatchQueue.main.async {
          if granted {
            presentScanner()
          } else {
            completion(.failure(Self.makeError("请在系统设置中允许 BotFlow 访问相机以扫描配对二维码")))
          }
        }
      }
    default:
      completion(.failure(Self.makeError("相机权限未开启，请在 iPad 设置中允许 BotFlow 使用相机，或使用下方账号口令直接登录")))
    }
  }

  func verifyAndEnroll(
    qrPayload: String,
    fallbackHost: String? = nil,
    fallbackPort: Int? = nil,
    completion: @escaping (Result<[String: Any], Error>) -> Void
  ) {
    let trimmed = qrPayload.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !trimmed.isEmpty else {
      completion(.failure(Self.makeError("二维码内容为空")))
      return
    }

    // Legacy JSON QR format backward compatibility (https + SPKI + Ed25519 challenge)
    if trimmed.hasPrefix("{") {
      verifyAndEnrollLegacyJson(qrPayload: trimmed, completion: completion)
      return
    }

    // Real C11 cluster QR: `botflow://account-pair?account=...&group=...&token=...&exp=...&sig=...`
    // or `botflow://enroll/v1?...` / `enroll/v1?...`
    guard let components = URLComponents(string: trimmed) else {
      completion(.failure(Self.makeError("无法识别的配对二维码格式")))
      return
    }
    let scheme = (components.scheme ?? "").lowercased()
    let uriHost = (components.host ?? "").lowercased()
    let uriPath = components.path
    let isAccountPair = (scheme == "botflow" && uriHost == "account-pair")
    let isEnrollV1 = (scheme == "botflow" && uriHost == "enroll" && uriPath == "/v1") || trimmed.hasPrefix("enroll/v1?")
    guard isAccountPair || isEnrollV1 else {
      completion(.failure(Self.makeError("仅支持 BotFlow 电脑端生成的配对二维码")))
      return
    }

    var query: [String: String] = [:]
    for item in components.queryItems ?? [] {
      if let val = item.value {
        query[item.name] = val
      }
    }

    let sig = (query["sig"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    guard Self.isValidSig128Hex(sig) else {
      completion(.failure(Self.makeError("配对二维码安全签名无效，请在电脑端重新生成")))
      return
    }

    let nowMs = Int64(Date().timeIntervalSince1970 * 1000.0)
    let expMs = Self.parseEpochMs(query["exp"])
    let tsMs = Self.parseEpochMs(query["ts"] ?? query["iat"])
    let effectiveExpMs = expMs > 0 ? expMs : (tsMs > 0 ? tsMs + Self.maxQrValidityMs : 0)
    if effectiveExpMs <= 0 || nowMs > effectiveExpMs {
      completion(.failure(Self.makeError("配对二维码已过期，请在电脑端刷新二维码后重试")))
      return
    }

    let qrHost = (query["host"] ?? query["ep"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let qrPort = Int((query["port"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)) ?? 0
    let spki = (query["spki"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    let accountHint = (query["account"] ?? query["acct"] ?? query["account_id"] ?? "")
      .trimmingCharacters(in: .whitespacesAndNewlines)

    let normalizedFallback = Self.parseHostInput(fallbackHost ?? "", defaultPort: fallbackPort ?? Self.defaultHttpPort)
    let resolvedHost = !qrHost.isEmpty ? qrHost : normalizedFallback.host
    let resolvedPort = qrPort > 0 ? qrPort : normalizedFallback.port

    if !resolvedHost.isEmpty {
      // Never infer https:// from dm.ping's 64-hex Ed25519 pubkey; honor explicit scheme (default http for LAN :41689).
      let targetScheme = normalizedFallback.scheme
      let effectiveSpki = targetScheme == "https" ? spki : ""
      performJoinQrEnroll(
        scheme: targetScheme,
        host: resolvedHost,
        port: resolvedPort,
        spkiFingerprint: effectiveSpki,
        qrUri: trimmed,
        accountHint: accountHint,
        completion: completion
      )
      return
    }

    // No host in QR and no manual fallback host yet -> auto-discover LAN primary botflow-core (plain HTTP :41689).
    discoverLanPeers { [weak self] peers in
      guard let self = self else { return }
      guard let first = peers.first,
            let discoveredHost = first["host"] as? String, !discoveredHost.isEmpty else {
        completion(.failure(Self.makeError("暂未在局域网发现主电脑，请先填写主电脑 IP 地址后再扫码，或直接账号口令登录")))
        return
      }
      let discoveredPort = (first["port"] as? Int) ?? Self.defaultHttpPort
      self.performJoinQrEnroll(
        scheme: "http",
        host: discoveredHost,
        port: discoveredPort,
        spkiFingerprint: "",
        qrUri: trimmed,
        accountHint: accountHint,
        primaryNameHint: first["deviceName"] as? String,
        primaryIdHint: first["deviceId"] as? String,
        completion: completion
      )
    }
  }

  private func performJoinQrEnroll(
    scheme: String,
    host: String,
    port: Int,
    spkiFingerprint: String,
    qrUri: String,
    accountHint: String,
    primaryNameHint: String? = nil,
    primaryIdHint: String? = nil,
    completion: @escaping (Result<[String: Any], Error>) -> Void
  ) {
    let deviceId = ensureTabletDeviceId()
    let params: [String: Any] = [
      "action": "join_qr",
      "qr_uri": qrUri,
      "device_id": deviceId,
      "device_name": UIDevice.current.name,
      "role_tier": 1,
      "device_form_factor": MobileSystemCapabilitiesBridge.currentFormFactor(),
    ]
    sendSensitiveEnroll(
      scheme: scheme,
      host: host,
      port: port,
      spkiFingerprint: spkiFingerprint,
      params: params,
      accountFallback: accountHint,
      primaryNameHint: primaryNameHint,
      primaryIdHint: primaryIdHint,
      completion: completion
    )
  }

  // MARK: - Direct Account + Passphrase + LAN Host Login

  func loginWithAccount(
    host rawHost: String,
    port defaultPort: Int = defaultHttpPort,
    accountName rawAccount: String,
    passphrase rawPassphrase: String,
    spkiFingerprint rawSpki: String? = nil,
    completion: @escaping (Result<[String: Any], Error>) -> Void
  ) {
    let account = rawAccount.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !account.isEmpty, !rawPassphrase.isEmpty else {
      completion(.failure(Self.makeError("请输入 BotFlow 账号和安全口令")))
      return
    }
    let parsed = Self.parseHostInput(rawHost, defaultPort: defaultPort)
    guard !parsed.host.isEmpty else {
      completion(.failure(Self.makeError("请输入或选择局域网主电脑地址（例如 192.168.1.10:41689）")))
      return
    }
    // Keep scheme strictly from explicit host input (default http for LAN :41689);
    // never infer https from dm.ping's Ed25519 pubkey field.
    let scheme = parsed.scheme
    let spki = scheme == "https"
      ? (rawSpki ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
      : ""
    let deviceId = ensureTabletDeviceId()
    let params: [String: Any] = [
      "action": "login",
      "account_name": account,
      "passphrase": rawPassphrase,
      "device_id": deviceId,
      "device_name": UIDevice.current.name,
      "role_tier": 1,
      "device_form_factor": MobileSystemCapabilitiesBridge.currentFormFactor(),
    ]
    sendSensitiveEnroll(
      scheme: scheme,
      host: parsed.host,
      port: parsed.port,
      spkiFingerprint: spki,
      params: params,
      accountFallback: account,
      primaryNameHint: nil,
      primaryIdHint: nil,
      completion: completion
    )
  }

  // MARK: - Shared Sensitive Enrollment RPC (`POST /rpc/sensitive`)

  private func sendSensitiveEnroll(
    scheme: String,
    host: String,
    port: Int,
    spkiFingerprint: String,
    params: [String: Any],
    accountFallback: String,
    primaryNameHint: String?,
    primaryIdHint: String?,
    completion: @escaping (Result<[String: Any], Error>) -> Void
  ) {
    let normScheme = scheme.lowercased() == "https" ? "https" : "http"
    let wsScheme = normScheme == "https" ? "wss" : "ws"
    let apiBaseUrl = "\(normScheme)://\(host):\(port)"
    let wsUrl = "\(wsScheme)://\(host):\(port)/ws"
    guard let enrollUrl = URL(string: "\(apiBaseUrl)/rpc/sensitive") else {
      completion(.failure(Self.makeError("主电脑地址格式无效：\(apiBaseUrl)")))
      return
    }

    let envelope: [String: Any] = [
      "id": 1,
      "linkId": Self.devClusterEnrollLinkId,
      "method": "dev.cluster.enroll",
      "params": params,
    ]
    guard var httpBody = try? JSONSerialization.data(withJSONObject: envelope) else {
      completion(.failure(Self.makeError("无法构造登录请求")))
      return
    }

    var req = URLRequest(url: enrollUrl)
    req.httpMethod = "POST"
    req.timeoutInterval = 8.0
    req.setValue("application/json; x-bf-frame-flags=sensitive", forHTTPHeaderField: "Content-Type")
    req.setValue("4", forHTTPHeaderField: "X-BF-Frame-Flags")
    req.httpBody = httpBody
    Self.zeroize(&httpBody)

    let session = makeSession(scheme: normScheme, spkiFingerprint: spkiFingerprint)
    session.dataTask(with: req) { [weak self] respData, response, err in
      defer { session.invalidateAndCancel() }
      if let err = err {
        completion(.failure(Self.makeError("无法连接主电脑 \(host):\(port)（\(err.localizedDescription)）")))
        return
      }
      let statusCode = (response as? HTTPURLResponse)?.statusCode ?? 0
      guard let self = self,
            let respData = respData,
            let json = try? JSONSerialization.jsonObject(with: respData) as? [String: Any] else {
        completion(.failure(Self.makeError("主电脑返回无效响应（HTTP \(statusCode)）")))
        return
      }
      let topOk = (json["ok"] as? Bool) == true
      let resultObj = json["result"] as? [String: Any]
      let rawToken = ((resultObj?["session_token"] as? String)
        ?? (resultObj?["auth_token"] as? String)
        ?? (json["session_token"] as? String)
        ?? "")
        .trimmingCharacters(in: .whitespacesAndNewlines)

      guard topOk, statusCode < 400, !rawToken.isEmpty else {
        let friendly = Self.formatServerEnrollError(json: json, statusCode: statusCode, host: host, port: port)
        completion(.failure(Self.makeError(friendly)))
        return
      }

      let resolvedAccount = ((resultObj?["account_name"] as? String) ?? accountFallback)
        .trimmingCharacters(in: .whitespacesAndNewlines)
      let ed25519Pub = ((resultObj?["ed25519_pub"] as? String) ?? "")
        .trimmingCharacters(in: .whitespacesAndNewlines)

      let finalize: (String, String) -> Void = { primaryId, primaryName in
        let cleanPrimaryName = primaryName.isEmpty ? host : primaryName
        let meta: [String: Any] = [
          "apiBaseUrl": apiBaseUrl,
          "wsUrl": wsUrl,
          "primaryDeviceId": primaryId,
          "primaryDeviceName": cleanPrimaryName,
          "accountName": resolvedAccount,
          "ed25519Pub": ed25519Pub,
          "spkiFingerprint": spkiFingerprint,
        ]
        guard let metaData = try? JSONSerialization.data(withJSONObject: meta),
              let metaStr = String(data: metaData, encoding: .utf8),
              self.secureStorage.writeString(key: "bf_paired_primary_v1", value: metaStr),
              self.secureStorage.writeString(key: "bf_auth_token", value: rawToken) else {
          completion(.failure(Self.makeError("安全存储写入失败，无法保存配对凭据")))
          return
        }
        completion(.success([
          "ok": true,
          "apiBaseUrl": apiBaseUrl,
          "wsUrl": wsUrl,
          "authToken": rawToken,
          "accountName": resolvedAccount,
          "primaryDeviceId": primaryId,
          "primaryDeviceName": cleanPrimaryName,
          "spkiFingerprint": spkiFingerprint,
        ]))
      }

      if let nameHint = primaryNameHint, !nameHint.isEmpty {
        finalize(primaryIdHint ?? "", nameHint)
        return
      }

      // Quick `dm.ping` to resolve friendly primary device name (e.g. Primary-Host / Desktop-A).
      self.probeSingleHost(ip: host, port: port, scheme: normScheme, spkiFingerprint: spkiFingerprint, timeout: 1.5) { peer in
        let pId = (peer?["deviceId"] as? String) ?? (primaryIdHint ?? "")
        let pName = (peer?["deviceName"] as? String) ?? host
        finalize(pId, pName)
      }
    }.resume()
  }

  // MARK: - Legacy JSON QR Fallback

  private func verifyAndEnrollLegacyJson(
    qrPayload: String,
    completion: @escaping (Result<[String: Any], Error>) -> Void
  ) {
    guard let data = qrPayload.data(using: .utf8),
          let payload = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
          let apiBaseUrlRaw = payload["apiBaseUrl"] as? String,
          let wsUrlRaw = payload["wsUrl"] as? String,
          let spkiRaw = payload["spkiFingerprint"] as? String,
          let pubKeyB64 = payload["ed25519PubKey"] as? String,
          let sigB64 = payload["ed25519Signature"] as? String,
          let challenge = payload["challenge"] as? String else {
      completion(.failure(Self.makeError("二维码载荷格式无效")))
      return
    }

    let apiBaseUrl = apiBaseUrlRaw.trimmingCharacters(in: .whitespacesAndNewlines)
    let wsUrl = wsUrlRaw.trimmingCharacters(in: .whitespacesAndNewlines)
    let spkiFingerprint = spkiRaw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()

    guard let parsedBase = URL(string: apiBaseUrl),
          parsedBase.scheme?.lowercased() == "https",
          let host = parsedBase.host, !host.isEmpty else {
      completion(.failure(Self.makeError("主电脑配对地址必须使用 https:// 加密传输")))
      return
    }
    guard Self.isValidSha256Hex(spkiFingerprint) else {
      completion(.failure(Self.makeError("缺少有效的 TLS SPKI 指纹，已拒绝不安全配对")))
      return
    }
    guard verifyEd25519(publicKeyB64: pubKeyB64, signatureB64: sigB64, message: challenge) else {
      completion(.failure(Self.makeError("主电脑 Ed25519 签名校验失败")))
      return
    }

    let deviceId = ensureTabletDeviceId()
    let enrollBody: [String: Any] = [
      "id": 1,
      "linkId": Self.devClusterEnrollLinkId,
      "method": "dev.cluster.enroll",
      "params": [
        "device_id": deviceId,
        "device_name": UIDevice.current.name,
        "role_tier": 1,
        "device_form_factor": MobileSystemCapabilitiesBridge.currentFormFactor(),
        "challenge": challenge,
      ],
    ]
    guard let enrollUrl = URL(string: "\(apiBaseUrl)/rpc/sensitive"),
          let httpBody = try? JSONSerialization.data(withJSONObject: enrollBody) else {
      completion(.failure(Self.makeError("主电脑地址无效")))
      return
    }

    let session = makeSession(scheme: "https", spkiFingerprint: spkiFingerprint)
    var req = URLRequest(url: enrollUrl)
    req.httpMethod = "POST"
    req.setValue("application/json; x-bf-frame-flags=sensitive", forHTTPHeaderField: "Content-Type")
    req.setValue("4", forHTTPHeaderField: "X-BF-Frame-Flags")
    req.httpBody = httpBody

    session.dataTask(with: req) { [weak self] respData, _, err in
      defer { session.invalidateAndCancel() }
      if let err = err {
        completion(.failure(err))
        return
      }
      guard let self = self,
            let respData = respData,
            let json = try? JSONSerialization.jsonObject(with: respData) as? [String: Any],
            let result = json["result"] as? [String: Any],
            let authToken = ((result["session_token"] as? String) ?? (result["auth_token"] as? String)),
            !authToken.isEmpty else {
        completion(.failure(Self.makeError("主电脑入网授权返回无效")))
        return
      }
      let primaryId = result["primary_device_id"] as? String ?? (payload["primaryDeviceId"] as? String ?? "")
      let primaryName = result["primary_device_name"] as? String ?? (payload["primaryDeviceName"] as? String ?? "主电脑")
      let meta: [String: Any] = [
        "apiBaseUrl": apiBaseUrl,
        "wsUrl": wsUrl,
        "primaryDeviceId": primaryId,
        "primaryDeviceName": primaryName,
        "spkiFingerprint": spkiFingerprint,
      ]
      guard let metaData = try? JSONSerialization.data(withJSONObject: meta),
            let metaStr = String(data: metaData, encoding: .utf8),
            self.secureStorage.writeString(key: "bf_paired_primary_v1", value: metaStr),
            self.secureStorage.writeString(key: "bf_auth_token", value: authToken) else {
        completion(.failure(Self.makeError("安全存储写入失败，无法保存配对凭据")))
        return
      }
      completion(.success([
        "ok": true,
        "apiBaseUrl": apiBaseUrl,
        "wsUrl": wsUrl,
        "authToken": authToken,
        "primaryDeviceId": primaryId,
        "primaryDeviceName": primaryName,
        "spkiFingerprint": spkiFingerprint,
      ]))
    }.resume()
  }

  // MARK: - Helpers

  private func ensureTabletDeviceId() -> String {
    if let existing = secureStorage.readString(key: "bf_tablet_device_id"), !existing.isEmpty {
      return existing
    }
    let fresh = "ipad_\(UUID().uuidString.prefix(12))"
    _ = secureStorage.writeString(key: "bf_tablet_device_id", value: fresh)
    return fresh
  }

  private func makeSession(scheme: String, spkiFingerprint: String) -> URLSession {
    if scheme == "https", Self.isValidSha256Hex(spkiFingerprint) {
      let delegate = TabletSpkiPinDelegate(expectedSpkiSha256: spkiFingerprint)
      return URLSession(configuration: .ephemeral, delegate: delegate, delegateQueue: nil)
    }
    return URLSession(configuration: .ephemeral)
  }

  private func verifyEd25519(publicKeyB64: String, signatureB64: String, message: String) -> Bool {
    guard let pubData = Data(base64Encoded: publicKeyB64),
          let sigData = Data(base64Encoded: signatureB64),
          let msgData = message.data(using: .utf8),
          let pubKey = try? Curve25519.Signing.PublicKey(rawRepresentation: pubData) else {
      return false
    }
    return pubKey.isValidSignature(sigData, for: msgData)
  }

  static func parseHostInput(_ raw: String, defaultPort: Int = defaultHttpPort) -> (scheme: String, host: String, port: Int) {
    var text = raw.trimmingCharacters(in: .whitespacesAndNewlines)
    if text.isEmpty { return ("http", "", defaultPort) }
    var scheme = "http"
    if text.lowercased().hasPrefix("https://") {
      scheme = "https"
      text = String(text.dropFirst("https://".count))
    } else if text.lowercased().hasPrefix("http://") {
      scheme = "http"
      text = String(text.dropFirst("http://".count))
    }
    if let slashIdx = text.firstIndex(of: "/") {
      text = String(text[..<slashIdx])
    }
    if let colonIdx = text.lastIndex(of: ":") {
      let hostPart = String(text[..<colonIdx]).trimmingCharacters(in: .whitespacesAndNewlines)
      let portStr = String(text[text.index(after: colonIdx)...]).trimmingCharacters(in: .whitespacesAndNewlines)
      if let p = Int(portStr), p > 0, p <= 65535 {
        return (scheme, hostPart, p)
      }
    }
    return (scheme, text, defaultPort)
  }

  static func isPrivateLanIpv4(_ ip: String) -> Bool {
    let parts = ip.split(separator: ".")
    guard parts.count == 4 else { return false }
    let octets = parts.compactMap { Int($0) }
    guard octets.count == 4, octets.allSatisfy({ $0 >= 0 && $0 <= 255 }) else { return false }
    let a = octets[0]
    let b = octets[1]
    if a == 10 { return true }
    if a == 192 && b == 168 { return true }
    if a == 172 && b >= 16 && b <= 31 { return true }
    return false
  }

  private static func formatServerEnrollError(json: [String: Any], statusCode: Int, host: String, port: Int) -> String {
    let errObj = json["error"] as? [String: Any]
    let rawMsg = ((errObj?["message"] as? String)
      ?? (json["error_message"] as? String)
      ?? (json["message"] as? String)
      ?? (json["error"] as? String)
      ?? "")
      .trimmingCharacters(in: .whitespacesAndNewlines)
    let lower = rawMsg.lowercased()
    if lower.contains("not logged in") {
      return "主电脑尚未登录 BotFlow 账号，请先在电脑端完成账号登录"
    }
    if lower.contains("account_name does not match") {
      return "账号名与主电脑当前登录的账号不一致，请核对后重试"
    }
    if lower.contains("passphrase mismatch") {
      return "安全口令不正确，请核对后重试"
    }
    if lower.contains("qr expired") {
      return "配对二维码已过期，请在电脑端刷新二维码后重新扫描"
    }
    if lower.contains("invalid pairing qr") {
      return "配对二维码签名校验失败，请在电脑端重新生成"
    }
    if statusCode == 401 {
      return rawMsg.isEmpty ? "身份验证未通过，请核对账号口令或重新扫码" : "身份验证未通过：\(rawMsg)"
    }
    return rawMsg.isEmpty ? "主电脑 \(host):\(port) 拒绝连接（HTTP \(statusCode)）" : rawMsg
  }

  private static func parseEpochMs(_ raw: String?) -> Int64 {
    guard let s = raw?.trimmingCharacters(in: .whitespacesAndNewlines),
          let val = Int64(s), val > 0 else {
      return 0
    }
    return val < 100_000_000_000 ? val * 1000 : val
  }

  static func isValidSha256Hex(_ hex: String) -> Bool {
    let range = NSRange(location: 0, length: hex.utf16.count)
    return sha256HexRe.firstMatch(in: hex, range: range) != nil
  }

  static func isValidSig128Hex(_ hex: String) -> Bool {
    let range = NSRange(location: 0, length: hex.utf16.count)
    return sig128HexRe.firstMatch(in: hex, range: range) != nil
  }

  static func zeroize(_ data: inout Data) {
    data.withUnsafeMutableBytes { ptr in
      guard let base = ptr.baseAddress else { return }
      memset(base, 0, ptr.count)
    }
  }

  private static func makeError(_ message: String) -> NSError {
    NSError(domain: "BotFlowTabletPairing", code: -1, userInfo: [NSLocalizedDescriptionKey: message])
  }
}

import Foundation
import UIKit
import WebKit

/// Thin iPadOS WKWebView host serving `Resources/desktop_ui` via custom `botflow://app/`
/// scheme (never `file://`), injecting `bf_tablet_host_shim.js` at documentStart, and routing
/// native bridges (pairing+LAN discovery+account login, Keychain storage, native HTTP RPC,
/// AVAudioEngine mic, VideoToolbox H.264).
final class TabletWebViewController: UIViewController, WKScriptMessageHandler, WKNavigationDelegate, UIScrollViewDelegate {
  static let schemeName = "botflow"
  static let messageHandlerName = "bfTabletBridge"

  private static let lightSurfaceColor = UIColor(red: 248.0 / 255.0, green: 249.0 / 255.0, blue: 250.0 / 255.0, alpha: 1.0)
  private static let darkSurfaceColor = UIColor(red: 13.0 / 255.0, green: 13.0 / 255.0, blue: 13.0 / 255.0, alpha: 1.0)

  private var webView: WKWebView?
  private var isDarkTheme = false
  private var currentKeyboardInsetPx: Int = 0
  private var bgTaskId: UIBackgroundTaskIdentifier = .invalid
  private var bgSuspendTimeoutWork: DispatchWorkItem?
  private var bgSuspendGen: UInt64 = 0
  var onThemeChange: ((Bool) -> Void)?
  private let secureStorage = TabletSecureStorageBridge()
  private lazy var pairingBridge = TabletPairingBridge(secureStorage: secureStorage)
  private let micBridge = TabletMicBridge()
  private lazy var h264Bridge = TabletH264SurfaceBridge(secureStorage: secureStorage)
  private lazy var fileShareBridge = TabletFileShareBridge(secureStorage: secureStorage)
  private let httpSessionLock = NSLock()
  private lazy var plainHttpSession: URLSession = Self.makePooledEphemeralSession(delegate: nil)
  private var cachedPinnedSpki: String?
  private var cachedPinnedSession: URLSession?

  override var preferredStatusBarStyle: UIStatusBarStyle {
    isDarkTheme ? .lightContent : .darkContent
  }

  override func viewDidLoad() {
    super.viewDidLoad()
    UIApplication.shared.applicationSupportsShakeToEdit = false
    overrideUserInterfaceStyle = .light
    view.backgroundColor = Self.lightSurfaceColor
    registerKeyboardObservers()
    #if DEBUG
    if startDebugEnvAutoLoginIfConfigured() {
      return
    }
    #endif
    mountWebViewAndLoad()
  }

  private func mountWebViewAndLoad() {
    configureWebView()
    h264Bridge.attachContainerView(view)
    loadDesktopDistEntry()
  }

  #if DEBUG
  private func startDebugEnvAutoLoginIfConfigured() -> Bool {
    guard (secureStorage.readString(key: "bf_auth_token") ?? "").isEmpty else {
      return false
    }
    let env = ProcessInfo.processInfo.environment
    guard let host = env["BF_E2E_HOST"]?.trimmingCharacters(in: .whitespacesAndNewlines),
          let user = env["BF_E2E_USER"]?.trimmingCharacters(in: .whitespacesAndNewlines),
          let pass = env["BF_E2E_PASS"],
          !host.isEmpty, !user.isEmpty, !pass.isEmpty else {
      return false
    }
    pairingBridge.loginWithAccount(host: host, accountName: user, passphrase: pass) { [weak self] _ in
      DispatchQueue.main.async { self?.mountWebViewAndLoad() }
    }
    return true
  }
  #endif

  override func viewDidLayoutSubviews() {
    super.viewDidLayoutSubviews()
    guard let wv = webView else { return }
    if wv.frame != view.bounds {
      wv.frame = view.bounds
    }
    pushSafeAreaInsetsToWeb()
  }

  override func viewSafeAreaInsetsDidChange() {
    super.viewSafeAreaInsetsDidChange()
    pushSafeAreaInsetsToWeb()
  }

  deinit {
    NotificationCenter.default.removeObserver(self)
    releaseActiveHardware()
    invalidateHttpSessions()
    webView?.configuration.userContentController.removeScriptMessageHandler(
      forName: Self.messageHandlerName
    )
  }

  private func endBgTaskOnce() {
    let finish = { [weak self] in
      guard let self = self else { return }
      self.bgSuspendTimeoutWork?.cancel(); self.bgSuspendTimeoutWork = nil
      guard self.bgTaskId != .invalid else { return }
      let tid = self.bgTaskId; self.bgTaskId = .invalid
      UIApplication.shared.endBackgroundTask(tid)
    }
    if Thread.isMainThread { finish() } else { DispatchQueue.main.async(execute: finish) }
  }

  func releaseActiveHardware() { micBridge.stopCapture(flushTail: false); h264Bridge.detach() }

  func notifyBackgroundSuspend() {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      self.bgSuspendGen &+= 1; let gen = self.bgSuspendGen; self.endBgTaskOnce()
      var finished = false
      let complete: (String?) -> Void = { [weak self] reason in
        guard let self = self, !finished, self.bgSuspendGen == gen else { return }
        finished = true
        if let r = reason {
          self.webView?.evaluateJavaScript("window.__bfClientDiagRecord && window.__bfClientDiagRecord('CLI_WS',4,'WS_BG_SUSPEND',{reason:'\(r)'},'tablet_bg_suspend');", completionHandler: nil)
        }
        self.endBgTaskOnce()
      }
      self.bgTaskId = UIApplication.shared.beginBackgroundTask(withName: "bf_tablet_bg_suspend") { DispatchQueue.main.async { complete("bg_expire") } }
      let guardWork = DispatchWorkItem { complete("bg_timeout") }
      self.bgSuspendTimeoutWork = guardWork
      DispatchQueue.main.asyncAfter(deadline: .now() + 2.5, execute: guardWork)
      self.h264Bridge.detach()
      let group = DispatchGroup()
      group.enter(); self.micBridge.stopCapture(flushTail: false) { group.leave() }
      if let wv = self.webView {
        group.enter(); wv.evaluateJavaScript("window.__bfTabletDidEnterBackground && window.__bfTabletDidEnterBackground();") { _, _ in group.leave() }
      }
      group.notify(queue: .main) { complete(nil) }
    }
  }

  func notifyForegroundResume() {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      self.bgSuspendGen &+= 1; self.endBgTaskOnce()
      self.pushSafeAreaInsetsToWeb()
      self.webView?.evaluateJavaScript("window.__bfTabletDidBecomeActive && window.__bfTabletDidBecomeActive();", completionHandler: nil)
    }
  }

  private static func makePooledEphemeralSession(delegate: URLSessionDelegate?) -> URLSession {
    let cfg = URLSessionConfiguration.ephemeral
    cfg.httpMaximumConnectionsPerHost = 6
    cfg.requestCachePolicy = .reloadIgnoringLocalCacheData
    cfg.waitsForConnectivity = false
    cfg.timeoutIntervalForRequest = 60.0
    return URLSession(configuration: cfg, delegate: delegate, delegateQueue: nil)
  }

  private func resolveHttpSession(scheme: String, pinnedSpki: String?) -> URLSession {
    if scheme == "https", let spki = pinnedSpki, TabletPairingBridge.isValidSha256Hex(spki) {
      httpSessionLock.lock()
      defer { httpSessionLock.unlock() }
      if cachedPinnedSpki == spki, let existing = cachedPinnedSession {
        return existing
      }
      cachedPinnedSession?.invalidateAndCancel()
      let delegate = TabletSpkiPinDelegate(expectedSpkiSha256: spki)
      let next = Self.makePooledEphemeralSession(delegate: delegate)
      cachedPinnedSpki = spki
      cachedPinnedSession = next
      return next
    }
    return plainHttpSession
  }

  private func invalidateHttpSessions() {
    httpSessionLock.lock()
    let pinned = cachedPinnedSession
    cachedPinnedSession = nil
    cachedPinnedSpki = nil
    httpSessionLock.unlock()
    pinned?.invalidateAndCancel()
    plainHttpSession.invalidateAndCancel()
  }

  private func configureWebView() {
    let config = WKWebViewConfiguration()
    config.allowsInlineMediaPlayback = true
    config.setURLSchemeHandler(DesktopDistSchemeHandler(), forURLScheme: Self.schemeName)

    let ucc = WKUserContentController()
    ucc.add(self, name: Self.messageHandlerName)

    let bootJson = buildBootPayloadJson()
    let bootScript = WKUserScript(
      source: "window.__BF_TABLET_BOOT__ = \(bootJson);",
      injectionTime: .atDocumentStart,
      forMainFrameOnly: true
    )
    ucc.addUserScript(bootScript)

    if let shimSource = loadBundledShimSource() {
      ucc.addUserScript(
        WKUserScript(
          source: shimSource,
          injectionTime: .atDocumentStart,
          forMainFrameOnly: true
        )
      )
    }

    config.userContentController = ucc
    let wv = WKWebView(frame: view.bounds, configuration: config)
    wv.navigationDelegate = self
    wv.allowsLinkPreview = false
    wv.autoresizingMask = [.flexibleWidth, .flexibleHeight]
    wv.isOpaque = false
    wv.backgroundColor = .clear
    wv.scrollView.contentInsetAdjustmentBehavior = .never
    wv.scrollView.bounces = false
    wv.scrollView.delegate = self
    wv.scrollView.backgroundColor = Self.lightSurfaceColor
    view.addSubview(wv)
    self.webView = wv
  }

  private func loadDesktopDistEntry() {
    guard let url = URL(string: "\(Self.schemeName)://app/index.html") else { return }
    webView?.load(URLRequest(url: url))
  }

  func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
    pushSafeAreaInsetsToWeb()
  }

  func scrollViewDidScroll(_ scrollView: UIScrollView) {
    if scrollView === webView?.scrollView && scrollView.contentOffset != .zero {
      scrollView.contentOffset = .zero
    }
  }

  private func registerKeyboardObservers() {
    let nc = NotificationCenter.default
    nc.addObserver(
      self,
      selector: #selector(handleKeyboardWillChangeFrame(_:)),
      name: UIResponder.keyboardWillChangeFrameNotification,
      object: nil
    )
    nc.addObserver(
      self,
      selector: #selector(handleKeyboardWillHide(_:)),
      name: UIResponder.keyboardWillHideNotification,
      object: nil
    )
  }

  @objc private func handleKeyboardWillChangeFrame(_ notification: Notification) {
    guard let userInfo = notification.userInfo,
          let endFrameScreen = (userInfo[UIResponder.keyboardFrameEndUserInfoKey] as? NSValue)?.cgRectValue else {
      return
    }
    let endFrameInView = view.convert(endFrameScreen, from: nil)
    let intersection = view.bounds.intersection(endFrameInView)
    let overlapHeight: CGFloat
    if intersection.isNull || intersection.isEmpty {
      overlapHeight = 0
    } else {
      let touchesBottom = abs(intersection.maxY - view.bounds.maxY) <= 2.0
      overlapHeight = touchesBottom ? max(0, view.bounds.maxY - intersection.minY) : 0
    }
    applyKeyboardInset(max(0, Int(ceil(overlapHeight))))
  }

  @objc private func handleKeyboardWillHide(_ notification: Notification) {
    applyKeyboardInset(0)
  }

  private func applyKeyboardInset(_ insetPx: Int) {
    let clamped = max(0, insetPx)
    let changed = clamped != currentKeyboardInsetPx
    currentKeyboardInsetPx = clamped
    if let sv = webView?.scrollView, sv.contentOffset != .zero {
      sv.setContentOffset(.zero, animated: false)
    }
    if changed {
      pushSafeAreaInsetsToWeb()
    }
  }

  private func pushSafeAreaInsetsToWeb() {
    guard let wv = webView else { return }
    let insets = view.safeAreaInsets
    let top = max(0, Int(ceil(insets.top)))
    let bottom = max(0, Int(ceil(insets.bottom)))
    let left = max(0, Int(ceil(insets.left)))
    let right = max(0, Int(ceil(insets.right)))
    let kb = max(0, currentKeyboardInsetPx)
    let js = """
    (function(){
      var r = document.documentElement;
      if (!r) return;
      r.style.setProperty('--bf-safe-top', '\(top)px');
      r.style.setProperty('--bf-safe-bottom', '\(bottom)px');
      r.style.setProperty('--bf-safe-left', '\(left)px');
      r.style.setProperty('--bf-safe-right', '\(right)px');
      if (typeof window.__bfTabletSetKeyboardInset === 'function') {
        window.__bfTabletSetKeyboardInset(\(kb));
      } else {
        r.style.setProperty('--bf-kb-inset', '\(kb)px');
      }
    })();
    """
    wv.evaluateJavaScript(js, completionHandler: nil)
  }

  private func applyNativeTheme(_ theme: String) {
    let dark = theme.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() == "dark"
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      self.isDarkTheme = dark
      self.overrideUserInterfaceStyle = dark ? .dark : .light
      let bg = dark ? Self.darkSurfaceColor : Self.lightSurfaceColor
      self.view.backgroundColor = bg
      self.webView?.scrollView.backgroundColor = bg
      self.onThemeChange?(dark)
      self.setNeedsStatusBarAppearanceUpdate()
    }
  }

  private func buildBootPayloadJson() -> String {
    var boot: [String: Any] = ["hostPlatform": "ipad"]
    if let raw = secureStorage.readString(key: "bf_paired_primary_v1"),
       let data = raw.data(using: .utf8),
       let parsed = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
      boot["apiBaseUrl"] = parsed["apiBaseUrl"] as? String ?? ""
      boot["wsUrl"] = parsed["wsUrl"] as? String ?? ""
      boot["primaryDeviceName"] = parsed["primaryDeviceName"] as? String ?? ""
      boot["accountName"] = parsed["accountName"] as? String ?? ""
    }
    if let token = secureStorage.readString(key: "bf_auth_token") {
      boot["authToken"] = token
    }
    guard let data = try? JSONSerialization.data(withJSONObject: boot),
          let text = String(data: data, encoding: .utf8) else {
      return "{\"hostPlatform\":\"ipad\"}"
    }
    return text
  }

  private func loadBundledShimSource() -> String? {
    guard let url = Bundle.main.url(
      forResource: "bf_tablet_host_shim",
      withExtension: "js",
      subdirectory: "desktop_ui"
    ) else {
      return nil
    }
    return try? String(contentsOf: url, encoding: .utf8)
  }

  func userContentController(
    _ userContentController: WKUserContentController,
    didReceive message: WKScriptMessage
  ) {
    guard message.name == Self.messageHandlerName,
          let bodyStr = message.body as? String,
          let data = bodyStr.data(using: .utf8),
          let json = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
          let reqId = json["id"] as? String,
          let method = json["method"] as? String else {
      return
    }
    let params = json["params"] as? [String: Any] ?? [:]
    dispatchBridgeCall(reqId: reqId, method: method, params: params)
  }

  private func dispatchBridgeCall(reqId: String, method: String, params: [String: Any]) {
    switch method {
    case "pair.primary":
      let fallbackHost = params["fallbackHost"] as? String
      let fallbackPort = (params["fallbackPort"] as? NSNumber)?.intValue
      pairingBridge.pairPrimary(
        presentingViewController: self,
        fallbackHost: fallbackHost,
        fallbackPort: fallbackPort
      ) { [weak self] result in
        switch result {
        case .success(let payload):
          self?.resolveJS(reqId: reqId, ok: true, result: payload, error: nil)
        case .failure(let err):
          self?.resolveJS(reqId: reqId, ok: false, result: nil, error: err.localizedDescription)
        }
      }

    case "pair.login":
      let host = params["host"] as? String ?? ""
      let port = (params["port"] as? NSNumber)?.intValue ?? TabletPairingBridge.defaultHttpPort
      let accountName = params["accountName"] as? String ?? ""
      let passphrase = params["passphrase"] as? String ?? ""
      let spkiFingerprint = params["spkiFingerprint"] as? String
      pairingBridge.loginWithAccount(
        host: host,
        port: port,
        accountName: accountName,
        passphrase: passphrase,
        spkiFingerprint: spkiFingerprint
      ) { [weak self] result in
        switch result {
        case .success(let payload):
          self?.resolveJS(reqId: reqId, ok: true, result: payload, error: nil)
        case .failure(let err):
          self?.resolveJS(reqId: reqId, ok: false, result: nil, error: err.localizedDescription)
        }
      }

    case "pair.discover_lan":
      pairingBridge.discoverLanPeers { [weak self] peers in
        self?.resolveJS(reqId: reqId, ok: true, result: ["ok": true, "peers": peers], error: nil)
      }

    case "rpc.http":
      executeNativeHttpRpc(reqId: reqId, params: params)

    case "secure_storage.get":
      let key = params["key"] as? String ?? ""
      let val = secureStorage.readString(key: key)
      resolveJS(reqId: reqId, ok: true, result: val as Any, error: nil)

    case "secure_storage.set":
      let key = params["key"] as? String ?? ""
      let value = params["value"] as? String ?? ""
      let ok = secureStorage.writeString(key: key, value: value)
      resolveJS(
        reqId: reqId,
        ok: ok,
        result: ["ok": ok],
        error: ok ? nil : "Keychain 写入失败或键名非法"
      )

    case "mic.start":
      TabletMicBridge.ensureRecordPermission { [weak self] granted in
        guard let self = self else { return }
        guard granted else {
          self.resolveJS(
            reqId: reqId,
            ok: false,
            result: nil,
            error: "未授予麦克风权限，请在系统设置中开启 BotFlow 麦克风访问"
          )
          return
        }
        self.micBridge.startCapture(onChunk: { [weak self] chunk in
          self?.emitMicChunkToJS(chunk)
        }) { [weak self] err in
          if let err = err {
            self?.resolveJS(reqId: reqId, ok: false, result: nil, error: err.localizedDescription)
          } else {
            self?.resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)
          }
        }
      }

    case "mic.stop":
      // Flush remaining buffered PCM tail onto main queue FIFO strictly BEFORE resolving `mic.stop`.
      micBridge.stopCapture(flushTail: true) { [weak self] in
        self?.resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)
      }

    case "h264.attach":
      let ok = h264Bridge.attach(targetDeviceId: params["targetDeviceId"] as? String ?? "", rect: parseRect(params["rect"] as? [String: Any]))
      resolveJS(reqId: reqId, ok: ok, result: ["ok": ok], error: ok ? nil : "H.264 贴层挂载失败")

    case "h264.update_bounds":
      h264Bridge.updateBounds(rect: parseRect(params["rect"] as? [String: Any]))
      resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)

    case "h264.detach":
      h264Bridge.detach()
      resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)

    case "host.set_window_theme":
      applyNativeTheme(params["theme"] as? String ?? "light")
      resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)

    case "host.clipboard_write":
      guard let text = params["text"] as? String else {
        resolveJS(reqId: reqId, ok: false, result: nil, error: "missing clipboard text"); return
      }
      DispatchQueue.main.async { [weak self] in
        UIPasteboard.general.string = text
        let verified = (UIPasteboard.general.string == text)
        self?.resolveJS(reqId: reqId, ok: verified, result: verified ? ["ok": true] : nil, error: verified ? nil : "pasteboard write rejected")
      }

    case "host.open_external":
      let raw = (params["target"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
      guard let url = URL(string: raw), let scheme = url.scheme?.lowercased(), scheme == "http" || scheme == "https" else {
        resolveJS(reqId: reqId, ok: false, result: nil, error: "仅允许打开 http/https 链接"); return
      }
      UIApplication.shared.open(url, options: [:]) { [weak self] opened in
        self?.resolveJS(reqId: reqId, ok: opened, result: ["ok": opened], error: nil)
      }

    case "host.download_file":
      fileShareBridge.handleDownloadFile(
        params: params,
        sessionProvider: resolveHttpSession,
        presentingViewController: self
      ) { [weak self] ok, payload, err in
        self?.resolveJS(reqId: reqId, ok: ok, result: payload, error: err)
      }

    default:
      resolveJS(reqId: reqId, ok: false, result: nil, error: "未知原生桥接方法")
    }
  }

  /// Native URLSession HTTP RPC transport bypassing WKWebView CORS Origin headers
  /// while supporting optional SPKI pinning for `https://` and sensitive body zeroization.
  private func executeNativeHttpRpc(reqId: String, params: [String: Any]) {
    let rawUrl = (params["url"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    guard let url = URL(string: rawUrl),
          let scheme = url.scheme?.lowercased(),
          scheme == "http" || scheme == "https" else {
      resolveJS(reqId: reqId, ok: false, result: nil, error: "无效的主电脑 RPC 地址")
      return
    }
    let httpMethod = ((params["method"] as? String) ?? "POST").uppercased()
    let headers = params["headers"] as? [String: String] ?? [:]
    let bodyB64 = params["bodyBase64"] as? String ?? ""
    let isSensitive = (params["sensitive"] as? Bool) ?? false
    var bodyData = bodyB64.isEmpty ? Data() : (Data(base64Encoded: bodyB64) ?? Data())

    var req = URLRequest(url: url)
    req.httpMethod = httpMethod
    req.timeoutInterval = TabletFileShareBridge.clampedTimeoutSeconds(from: params, defaultMs: 10000.0)
    for (k, v) in headers {
      req.setValue(v, forHTTPHeaderField: k)
    }
    if !bodyData.isEmpty {
      req.httpBody = bodyData
    }
    if isSensitive {
      TabletPairingBridge.zeroize(&bodyData)
    }

    let session = resolveHttpSession(scheme: scheme, pinnedSpki: fileShareBridge.currentPinnedSpki())
    session.dataTask(with: req) { [weak self] respData, response, err in
      if let err = err {
        let nsErr = err as NSError
        let isTimeout = nsErr.domain == NSURLErrorDomain && nsErr.code == NSURLErrorTimedOut
        self?.resolveJS(
          reqId: reqId,
          ok: true,
          result: [
            "ok": false,
            "status": 0,
            "timeout": isTimeout,
            "error": err.localizedDescription,
          ],
          error: nil
        )
        return
      }
      let status = (response as? HTTPURLResponse)?.statusCode ?? 0
      let bodyText = respData.flatMap { String(data: $0, encoding: .utf8) } ?? ""
      self?.resolveJS(
        reqId: reqId,
        ok: true,
        result: [
          "ok": status >= 200 && status < 300,
          "status": status,
          "bodyText": bodyText,
        ],
        error: nil
      )
    }.resume()
  }

  private func parseRect(_ raw: [String: Any]?) -> CGRect {
    let x = (raw?["x"] as? NSNumber)?.doubleValue ?? 0
    let y = (raw?["y"] as? NSNumber)?.doubleValue ?? 0
    let w = (raw?["width"] as? NSNumber)?.doubleValue ?? 0
    let h = (raw?["height"] as? NSNumber)?.doubleValue ?? 0
    return CGRect(x: x, y: y, width: max(0, w), height: max(0, h))
  }

  private func resolveJS(reqId: String, ok: Bool, result: Any?, error: String?) {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      let idJson = Self.encodeJsonString(reqId)
      let resJson = Self.encodeJsonValue(result)
      let errJson = error.map(Self.encodeJsonString) ?? "null"
      let js = "window.__bfTabletNativeResolve(\(idJson),\(ok ? "true" : "false"),\(resJson),\(errJson));"
      self.webView?.evaluateJavaScript(js, completionHandler: nil)
    }
  }

  private func emitMicChunkToJS(_ chunk: [String: Any]) {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      let payload = Self.encodeJsonValue(chunk)
      self.webView?.evaluateJavaScript("window.__bfTabletNativeMicChunk(\(payload));", completionHandler: nil)
    }
  }

  private static func encodeJsonString(_ value: String) -> String {
    guard let data = try? JSONSerialization.data(withJSONObject: [value]),
          let text = String(data: data, encoding: .utf8),
          text.count >= 2 else {
      return "\"\""
    }
    return String(text.dropFirst().dropLast())
  }

  private static func encodeJsonValue(_ value: Any?) -> String {
    guard let value = value, !(value is NSNull) else { return "null" }
    if let str = value as? String { return encodeJsonString(str) }
    guard JSONSerialization.isValidJSONObject(value),
          let data = try? JSONSerialization.data(withJSONObject: value),
          let text = String(data: data, encoding: .utf8) else {
      return "null"
    }
    return text
  }
}

/// Offline `botflow://app/` WKURLSchemeHandler serving bundled `desktop_ui` static assets
/// with strict path traversal protection, complete image/font MIME types (including `image/webp`),
/// and iPadOS LAN connect-src CSP rewrite for `index.html`.
private final class DesktopDistSchemeHandler: NSObject, WKURLSchemeHandler {
  private static let tabletMetaCsp =
    "default-src 'self' botflow:; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' botflow: data: blob: http: https:; media-src 'self' botflow: data: blob: http: https:; connect-src 'self' botflow: http: https: ws: wss:; frame-src 'self' bfplugin: http: https:; object-src 'none'; base-uri 'self';"

  func webView(_ webView: WKWebView, start urlSchemeTask: WKURLSchemeTask) {
    guard let url = urlSchemeTask.request.url,
          let distRoot = Bundle.main.resourceURL?.appendingPathComponent("desktop_ui").standardizedFileURL else {
      urlSchemeTask.didFailWithError(NSError(domain: "BotFlowScheme", code: 404))
      return
    }
    var relPath = url.path.trimmingCharacters(in: CharacterSet(charactersIn: "/"))
    if relPath.isEmpty { relPath = "index.html" }
    let target = distRoot.appendingPathComponent(relPath).standardizedFileURL
    guard target.path.hasPrefix(distRoot.path + "/"),
          var data = try? Data(contentsOf: target) else {
      urlSchemeTask.didFailWithError(NSError(domain: "BotFlowScheme", code: 404))
      return
    }
    if target.pathExtension.lowercased() == "html",
       let html = String(data: data, encoding: .utf8) {
      let rewritten = Self.rewriteIndexHtmlForTablet(html)
      if let utf8 = rewritten.data(using: .utf8) {
        data = utf8
      }
    }
    let headers: [String: String] = [
      "Content-Type": Self.mimeType(for: target.pathExtension),
      "Content-Security-Policy": Self.tabletMetaCsp,
      "Cache-Control": "no-store",
    ]
    if let resp = HTTPURLResponse(url: url, statusCode: 200, httpVersion: "HTTP/1.1", headerFields: headers) {
      urlSchemeTask.didReceive(resp)
      urlSchemeTask.didReceive(data)
      urlSchemeTask.didFinish()
    }
  }

  func webView(_ webView: WKWebView, stop urlSchemeTask: WKURLSchemeTask) {}

  private static func rewriteIndexHtmlForTablet(_ html: String) -> String {
    var out = html
    if let cspRegex = try? NSRegularExpression(
      pattern: #"<meta\s+http-equiv="Content-Security-Policy"[^>]*>"#,
      options: [.caseInsensitive, .dotMatchesLineSeparators]
    ) {
      let range = NSRange(location: 0, length: out.utf16.count)
      let replacement = "<meta http-equiv=\"Content-Security-Policy\" content=\"\(tabletMetaCsp)\" />"
      out = cspRegex.stringByReplacingMatches(in: out, range: range, withTemplate: replacement)
    }
    if !out.contains("viewport-fit=cover") {
      out = out.replacingOccurrences(
        of: "width=device-width, initial-scale=1.0",
        with: "width=device-width, initial-scale=1.0, viewport-fit=cover"
      )
    }
    return out
  }

  private static func mimeType(for ext: String) -> String {
    switch ext.lowercased() {
    case "html": return "text/html; charset=utf-8"
    case "js", "mjs": return "application/javascript; charset=utf-8"
    case "css": return "text/css; charset=utf-8"
    case "svg": return "image/svg+xml"
    case "png": return "image/png"
    case "webp": return "image/webp"
    case "jpg", "jpeg": return "image/jpeg"
    case "gif": return "image/gif"
    case "ico": return "image/x-icon"
    case "json": return "application/json; charset=utf-8"
    case "woff": return "font/woff"
    case "woff2": return "font/woff2"
    case "ttf": return "font/ttf"
    default: return "application/octet-stream"
    }
  }
}

import AVFoundation
import Foundation
import UIKit
import WebKit

/// Backward-compatible alias for the universal 4-layer (`Z0`/`Z1`/`Z2`/`Z3`) root controller.
typealias TabletWebViewController = BotFlowRootViewController

/// Universal iOS/iPadOS 4-layer root view controller:
/// - `Z0`: Primary Svelte 5 `WKWebView` (`botflow://app/`, privileged `bfTabletBridge`)
/// - `Z1`: Modal `AFStreamViewController` (`BF-1066` 1:1 `Afar_C` engine via `BotFlowAfarStreamAdapter`)
/// - `Z2`: `MobilePreviewWebViewController` (`nonPersistent()`, zero `window.bfHost`)
/// - `Z3`: System modals (`TabletQrScanSheet`, `UIActivityViewController`, `LAContext`)
final class BotFlowRootViewController: UIViewController, WKScriptMessageHandler, WKNavigationDelegate, UIScrollViewDelegate {
  static let schemeName = "botflow"
  static let messageHandlerName = "bfTabletBridge"

  internal static let lightSurfaceColor = UIColor(red: 248.0 / 255.0, green: 249.0 / 255.0, blue: 250.0 / 255.0, alpha: 1.0)
  internal static let darkSurfaceColor = UIColor(red: 13.0 / 255.0, green: 13.0 / 255.0, blue: 13.0 / 255.0, alpha: 1.0)

  internal var webView: WKWebView?
  internal var statusBarBackingView: UIView?
  internal var bootBackdropView: UIView?
  internal var isDarkTheme = false
  internal var themeMode: String = "system"
  internal var currentKeyboardInsetPx: Int = 0
  internal var lastPushedViewportKey: String = ""
  internal var settledOriginWork: DispatchWorkItem?
  internal var isRotatingInterface: Bool = false
  internal var rotationSettleWork: DispatchWorkItem?
  internal var isClampingScrollOrigin: Bool = false
  internal var keyboardOriginDisplayLink: CADisplayLink?
  internal var keyboardOriginLockDeadlineUptime: TimeInterval = 0
  internal var currentLifecycleState: String = "resumed"
  internal var privacyCoverView: UIVisualEffectView?
  private var bootMonotonicMs: Double = ProcessInfo.processInfo.systemUptime * 1000.0
  private static let webContentReloadMinIntervalSec: TimeInterval = 1.5
  private var webContentTerminations: Int = 0
  private var needsWebContentReload: Bool = false
  private var lastWebContentReloadUptime: TimeInterval = 0
  private var bgTaskId: UIBackgroundTaskIdentifier = .invalid
  private var bgSuspendTimeoutWork: DispatchWorkItem?
  private var bgSuspendGen: UInt64 = 0
  var onThemeChange: ((Bool) -> Void)?
  var onThemeModeChange: ((String, Bool) -> Void)?
  internal let secureStorage = TabletSecureStorageBridge()
  internal lazy var pairingBridge = TabletPairingBridge(secureStorage: secureStorage)
  private let micBridge = TabletMicBridge()
  private lazy var h264Bridge = TabletH264SurfaceBridge(secureStorage: secureStorage)
  internal lazy var fileShareBridge = TabletFileShareBridge(secureStorage: secureStorage)
  private let bonjourDiscovery = MobileBonjourDiscovery()
  internal var activePreviewVC: MobilePreviewWebViewController?
  #if BOTFLOW_APPSTORE_DEMO
  internal var activeDemoVC: OfflineDemoModeController?
  internal var offlineDemoPillButton: UIButton?
  #endif
  internal var pocDisplayLayer: AVSampleBufferDisplayLayer?
  internal var remoteDeskBridge: MobileRemoteDeskBridge?
  private let httpSessionLock = NSLock()
  private lazy var plainHttpSession: URLSession = Self.makePooledEphemeralSession(delegate: nil)
  private var cachedPinnedSpki: String?
  private var cachedPinnedSession: URLSession?

  override var preferredStatusBarStyle: UIStatusBarStyle {
    isDarkTheme ? .lightContent : .darkContent
  }

  #if DEBUG && targetEnvironment(simulator)
  override var supportedInterfaceOrientations: UIInterfaceOrientationMask {
    let o = ProcessInfo.processInfo.environment["BF_E2E_ORIENTATION"]?.lowercased()
    return o == "landscape" ? .landscape : (o == "portrait" ? .portrait : .all)
  }
  #endif

  override func viewDidLoad() {
    super.viewDidLoad()
    bootMonotonicMs = ProcessInfo.processInfo.systemUptime * 1000.0
    UIApplication.shared.applicationSupportsShakeToEdit = false
    themeMode = "system"
    overrideUserInterfaceStyle = .unspecified
    isDarkTheme = resolvedIsDark(for: "system")
    view.backgroundColor = resolvedSurfaceColor()
    registerKeyboardObservers()
    installLeftEdgeBackGesture()
    startT3NetworkAndNotificationMonitors()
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
    #if BOTFLOW_APPSTORE_DEMO
    mountUnpairedOfflineDemoPillIfNeeded()
    #endif
    loadDesktopDistEntry()
    #if BOTFLOW_APPSTORE_DEMO
    runDemoShowcaseIfRequested()
    #endif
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

  override func viewDidAppear(_ animated: Bool) {
    super.viewDidAppear(animated)
    applySurfaceChromeTheme(dark: isDarkTheme)
  }

  override func viewDidLayoutSubviews() {
    super.viewDidLayoutSubviews()
    if let wv = webView, wv.frame != view.bounds { wv.frame = view.bounds }
    layoutBootBackdropView()
    layoutStatusBarBackingView()
    if let cover = privacyCoverView, cover.frame != view.bounds { cover.frame = view.bounds }
    pushSafeAreaInsetsToWeb()
  }

  override func viewWillTransition(to size: CGSize, with coordinator: UIViewControllerTransitionCoordinator) {
    super.viewWillTransition(to: size, with: coordinator)
    handleBF1183RotationTransition(to: size, with: coordinator)
  }

  override func viewSafeAreaInsetsDidChange() {
    super.viewSafeAreaInsetsDidChange()
    layoutStatusBarBackingView()
    pushSafeAreaInsetsToWeb()
  }

  override func traitCollectionDidChange(_ previousTraitCollection: UITraitCollection?) {
    super.traitCollectionDidChange(previousTraitCollection)
    syncThemeForTraitChange(previousTraitCollection)
    if previousTraitCollection?.horizontalSizeClass != traitCollection.horizontalSizeClass {
      pushSafeAreaInsetsToWeb()
    }
  }

  deinit {
    stopKeyboardOriginDisplayLinkLock()
    rotationSettleWork?.cancel()
    rotationSettleWork = nil
    settledOriginWork?.cancel()
    settledOriginWork = nil
    NotificationCenter.default.removeObserver(self)
    MobileSystemCapabilitiesBridge.stopNetworkMonitor()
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

  func releaseActiveHardware() {
    micBridge.stopCapture(flushTail: false)
    remoteDeskBridge?.closeSession(reason: "release_hardware")
    h264Bridge.detach()
  }

  func notifyInactive() {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      self.currentLifecycleState = "inactive"
      self.webView?.evaluateJavaScript(
        "window.__bfHostLifecycleState && window.__bfHostLifecycleState('inactive');",
        completionHandler: nil
      )
    }
  }

  func notifyBackgroundSuspend() {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      self.stopKeyboardOriginDisplayLinkLock()
      self.currentLifecycleState = "paused"
      self.setPrivacyCoverVisible(true)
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
      // <100ms emergencyKill on `paused` (B1 + TMR-T3-05): close stream, zeroize keys, stop audio & mic.
      self.h264Bridge.detach(); self.remoteDeskBridge?.closeSession(reason: "lifecycle_paused")
      let group = DispatchGroup()
      group.enter(); self.micBridge.stopCapture(flushTail: false) { group.leave() }
      if let wv = self.webView {
        group.enter(); wv.evaluateJavaScript("window.__bfHostLifecycleState && window.__bfHostLifecycleState('paused'); window.__bfTabletDidEnterBackground && window.__bfTabletDidEnterBackground();") { _, _ in group.leave() }
      }
      group.notify(queue: .main) { complete(nil) }
    }
  }

  func notifyForegroundResume() {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      self.currentLifecycleState = "resumed"
      self.setPrivacyCoverVisible(false)
      self.bgSuspendGen &+= 1; self.endBgTaskOnce()
      self.pushSafeAreaInsetsToWeb()
      if self.needsWebContentReload {
        self.reloadWebContentIfNeeded(reason: "resume_after_jetsam"); return
      }
      self.webView?.evaluateJavaScript("window.__bfHostLifecycleState && window.__bfHostLifecycleState('resumed'); window.__bfTabletDidBecomeActive && window.__bfTabletDidBecomeActive();") { [weak self] _, err in
        guard let self = self, let nsErr = err as NSError?,
              nsErr.domain == WKError.errorDomain,
              nsErr.code == WKError.webContentProcessTerminated.rawValue else { return }
        self.needsWebContentReload = true
        self.reloadWebContentIfNeeded(reason: "resume_eval_terminated", force: true)
      }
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

  internal func resolveHttpSession(scheme: String, pinnedSpki: String?) -> URLSession {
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
    configureWebViewPagePreferences(config)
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
      ucc.addUserScript(WKUserScript(source: shimSource, injectionTime: .atDocumentStart, forMainFrameOnly: true))
    }
    ucc.addUserScript(WKUserScript(source: AppStoreCompliance.buildWebViewComplianceScript(), injectionTime: .atDocumentStart, forMainFrameOnly: true))

    config.userContentController = ucc
    let wv = BotFlowWebView(frame: view.bounds, configuration: config)
    wv.navigationDelegate = self
    wv.allowsLinkPreview = false
    wv.allowsBackForwardNavigationGestures = false
    wv.autoresizingMask = [.flexibleWidth, .flexibleHeight]
    wv.scrollView.delegate = self
    lockWebViewScrollZoom(wv.scrollView)
    configureWebViewSurfaceChrome(wv)
    view.addSubview(wv)
    self.webView = wv
    mountStatusBarBackingView(below: wv)
    mountBootBackdropView(below: wv)
  }

  private func loadDesktopDistEntry() {
    let page = ProcessInfo.processInfo.arguments.contains("-BFStep0PoC") ? "poc_step0.html" : "index.html"
    guard let url = URL(string: "\(Self.schemeName)://app/\(page)") else { return }
    webView?.load(URLRequest(url: url))
  }

  private func reloadWebContentIfNeeded(reason: String, force: Bool = false) {
    guard force || needsWebContentReload else { return }
    let now = ProcessInfo.processInfo.systemUptime
    guard lastWebContentReloadUptime == 0 || (now - lastWebContentReloadUptime) >= Self.webContentReloadMinIntervalSec else { return }
    lastWebContentReloadUptime = now; needsWebContentReload = false
    print("[BF_IOS_LIFECYCLE] reload_web_content reason=\(reason) count=\(webContentTerminations)"); fflush(stdout)
    loadDesktopDistEntry()
  }

  func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
    needsWebContentReload = false
    finalizeWebViewBootChrome(webView)
    resetViewportZoomIfNeeded(); pushSafeAreaInsetsToWeb(force: true)
    let ttiMs = max(0.0, ProcessInfo.processInfo.systemUptime * 1000.0 - bootMonotonicMs)
    webView.evaluateJavaScript("window.__bfHostNativeBootTtiMs = \(String(format: "%.1f", ttiMs)); window.__bfHostWebContentTerminations = \(webContentTerminations);", completionHandler: nil)
    if ProcessInfo.processInfo.arguments.contains("-BFStep0PoC") {
      print(String(format: "[BF_POC] NATIVE_DID_FINISH tti_ms=%.1f form_factor=%@ size_class=%@ phys_mb=%.2f", ttiMs, MobileSystemCapabilitiesBridge.currentFormFactor(), MobileSystemCapabilitiesBridge.currentSizeClassName(for: traitCollection), Double(MobileSystemCapabilitiesBridge.currentPhysFootprintBytes()) / (1024.0 * 1024.0)))
      fflush(stdout)
    }
  }

  func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
    finalizeWebViewBootChrome(webView)
    print("[BF_IOS_LIFECYCLE] webview_did_fail err=\(error.localizedDescription)"); fflush(stdout)
  }

  func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
    finalizeWebViewBootChrome(webView)
    print("[BF_IOS_LIFECYCLE] webview_did_fail_provisional err=\(error.localizedDescription)"); fflush(stdout)
  }

  func webViewWebContentProcessDidTerminate(_ webView: WKWebView) {
    webContentTerminations += 1; needsWebContentReload = true
    print("[BF_POC] WEB_CONTENT_TERMINATED count=\(webContentTerminations)"); fflush(stdout)
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      if UIApplication.shared.applicationState == .active && self.currentLifecycleState == "resumed" {
        self.reloadWebContentIfNeeded(reason: "terminated_active", force: true)
      }
    }
  }

  func scrollViewDidScroll(_ scrollView: UIScrollView) {
    // BF-1155: Re-entrancy-guarded synchronous origin clamp inside CATransaction.setDisableActions(true)
    // defeats physical iOS 27 WebKit animated `_scrollToVisible` stacking 2x atop CSS `--bf-kb-height`.
    clampRootScrollOriginIfNeeded(scrollView)
  }

  func userContentController(
    _ userContentController: WKUserContentController,
    didReceive message: WKScriptMessage
  ) {
    guard message.name == Self.messageHandlerName,
          message.frameInfo.isMainFrame,
          message.frameInfo.request.url?.scheme?.lowercased() == "botflow",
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
      pairingBridge.pairPrimary(
        presentingViewController: self,
        fallbackHost: params["fallbackHost"] as? String,
        fallbackPort: (params["fallbackPort"] as? NSNumber)?.intValue
      ) { [weak self] result in
        switch result {
        case .success(let payload):
          DispatchQueue.main.async {
            #if BOTFLOW_APPSTORE_DEMO
            self?.mountUnpairedOfflineDemoPillIfNeeded()
            #endif
            self?.resetViewportZoomIfNeeded()
          }
          self?.resolveJS(reqId: reqId, ok: true, result: payload, error: nil)
        case .failure(let err):
          self?.resolveJS(reqId: reqId, ok: false, result: nil, error: err.localizedDescription)
        }
      }

    case "pair.login":
      pairingBridge.loginWithAccount(
        host: params["host"] as? String ?? "",
        port: (params["port"] as? NSNumber)?.intValue ?? TabletPairingBridge.defaultHttpPort,
        accountName: params["accountName"] as? String ?? "",
        passphrase: params["passphrase"] as? String ?? "",
        spkiFingerprint: params["spkiFingerprint"] as? String
      ) { [weak self] result in
        switch result {
        case .success(let payload):
          DispatchQueue.main.async {
            #if BOTFLOW_APPSTORE_DEMO
            self?.mountUnpairedOfflineDemoPillIfNeeded()
            #endif
            self?.resetViewportZoomIfNeeded()
          }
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

    case "secure_storage.set", "storage.set":
      let key = params["key"] as? String ?? ""
      let value = params["value"] as? String ?? ""
      let ok = secureStorage.writeString(key: key, value: value)
      if ok && (key == "bf_auth_token" || key == "bf_paired_primary_v1") {
        DispatchQueue.main.async { [weak self] in
          #if BOTFLOW_APPSTORE_DEMO
          self?.mountUnpairedOfflineDemoPillIfNeeded()
          #endif
          self?.resetViewportZoomIfNeeded()
        }
      }
      resolveJS(reqId: reqId, ok: ok, result: ["ok": ok], error: ok ? nil : "Keychain 写入失败或键名非法")

    case "mic.start":
      TabletMicBridge.ensureRecordPermission { [weak self] granted in
        guard let self = self else { return }
        guard granted else {
          self.resolveJS(reqId: reqId, ok: false, result: nil, error: "未授予麦克风权限，请在系统设置中开启 BotFlow 麦克风访问")
          return
        }
        self.micBridge.startCapture(
          onChunk: { [weak self] chunk in self?.emitMicChunkToJS(chunk) },
          onError: { [weak self] errPayload in self?.emitMicErrorToJS(errPayload) }
        ) { [weak self] err in
          if let err = err { self?.resolveJS(reqId: reqId, ok: false, result: nil, error: err.localizedDescription) }
          else { self?.resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil) }
        }
      }

    case "mic.stop":
      // Flush remaining buffered PCM tail onto main queue FIFO strictly BEFORE resolving `mic.stop`.
      micBridge.stopCapture(flushTail: true) { [weak self] in
        self?.resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)
      }

    case "mic.permission_status":
      let perm = TabletMicBridge.currentRecordPermissionString()
      resolveJS(reqId: reqId, ok: true, result: ["ok": true, "permission": perm], error: nil)

    case "host.spki_selfcheck":
      let samplePin = String(repeating: "a", count: 64)
      let validOk = TabletPairingBridge.isValidSha256Hex(samplePin) && !TabletPairingBridge.isValidSha256Hex("short")
      let _ = TabletSpkiPinDelegate(expectedSpkiSha256: samplePin)
      resolveJS(reqId: reqId, ok: validOk, result: ["ok": validOk, "pinValidatorOk": validOk], error: nil)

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
      applyNativeTheme(params["theme"] as? String ?? "system")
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

    case "host.read_clipboard_image":
      MobileSystemCapabilitiesBridge.readClipboardImageAsync { [weak self] payload in
        self?.resolveJS(reqId: reqId, ok: true, result: payload, error: nil)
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

    case "pair.discover_bonjour":
      let sec = (params["timeoutSec"] as? NSNumber)?.doubleValue ?? 1.5
      bonjourDiscovery.browse(timeoutSeconds: sec) { [weak self] hosts in
        self?.resolveJS(reqId: reqId, ok: true, result: ["ok": true, "service": MobileBonjourDiscovery.serviceType, "hosts": hosts], error: nil)
      }

    case "host.haptic_impact", "host.haptic":
      let resolved = MobileSystemCapabilitiesBridge.triggerHaptic(style: params["style"] as? String ?? "medium")
      resolveJS(reqId: reqId, ok: true, result: ["ok": true, "style": resolved], error: nil)
    case "auth.biometric_info":
      resolveJS(reqId: reqId, ok: true, result: MobileSystemCapabilitiesBridge.biometryCapabilityInfo(), error: nil)
    case "auth.biometric_verify":
      let reason = params["reason"] as? String ?? ""; let allowPasscode = (params["allowPasscode"] as? Bool) ?? true
      MobileSystemCapabilitiesBridge.verifyBiometrics(reason: reason, allowDevicePasscode: allowPasscode) { [weak self] ok, kind, err in
        self?.resolveJS(reqId: reqId, ok: ok, result: ["ok": ok, "biometryType": kind], error: err)
      }
    case "host.memory_info":
      let bytes = MobileSystemCapabilitiesBridge.currentPhysFootprintBytes()
      resolveJS(reqId: reqId, ok: true, result: ["ok": true, "physFootprintBytes": bytes, "physFootprintMB": Double(bytes) / (1024.0 * 1024.0)], error: nil)

    case "host.simulate_memory_warning":
      notifyMemoryPressure(level: params["level"] as? String ?? "warning")
      resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)

    case "preview.open":
      handlePreviewOpen(reqId: reqId, params: params)

    case "preview.verify_isolation":
      DispatchQueue.main.async { [weak self] in
        guard let vc = self?.activePreviewVC else {
          self?.resolveJS(reqId: reqId, ok: false, result: nil, error: "no active preview"); return
        }
        vc.verifyIsolation { result in self?.resolveJS(reqId: reqId, ok: true, result: result, error: nil) }
      }

    case "preview.close":
      DispatchQueue.main.async { [weak self] in
        self?.activePreviewVC?.dismiss(animated: true) {
          self?.activePreviewVC = nil
          self?.resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)
        } ?? self?.resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)
      }

    case "host.poc_log":
      let line = params["line"] as? String ?? ""
      print("[BF_POC] \(line)")
      fflush(stdout)
      resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)

    case "h264.probe_display_layer":
      handleProbeDisplayLayer(reqId: reqId, params: params)

    default:
      if !dispatchT3NativeBridgeCall(reqId: reqId, method: method, params: params) &&
         !dispatchNativeAsrBridgeCall(reqId: reqId, method: method, params: params, mic: micBridge) &&
         !dispatchAfarOrDemoBridgeCall(reqId: reqId, method: method, params: params) {
        resolveJS(reqId: reqId, ok: false, result: nil, error: "未知原生桥接方法")
      }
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
    if MobileSystemCapabilitiesBridge.isForbiddenControlOnlyRpc(url: url, bodyData: bodyData) {
      if isSensitive { TabletPairingBridge.zeroize(&bodyData) }
      resolveJS(reqId: reqId, ok: false, result: nil, error: "control_only_rpc_forbidden")
      return
    }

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
        self?.resolveJS(reqId: reqId, ok: true, result: ["ok": false, "status": 0, "timeout": isTimeout, "error": err.localizedDescription], error: nil)
        return
      }
      let status = (response as? HTTPURLResponse)?.statusCode ?? 0
      let bodyText = respData.flatMap { String(data: $0, encoding: .utf8) } ?? ""
      self?.resolveJS(reqId: reqId, ok: true, result: ["ok": status >= 200 && status < 300, "status": status, "bodyText": bodyText], error: nil)
    }.resume()
  }

  internal func parseRect(_ raw: [String: Any]?) -> CGRect {
    let x = (raw?["x"] as? NSNumber)?.doubleValue ?? 0
    let y = (raw?["y"] as? NSNumber)?.doubleValue ?? 0
    let w = (raw?["width"] as? NSNumber)?.doubleValue ?? 0
    let h = (raw?["height"] as? NSNumber)?.doubleValue ?? 0
    return CGRect(x: x, y: y, width: max(0, w), height: max(0, h))
  }

  internal func resolveJS(reqId: String, ok: Bool, result: Any?, error: String?) {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      let idJson = Self.encodeJsonString(reqId)
      let resJson = Self.encodeJsonValue(result)
      let errJson = error.map(Self.encodeJsonString) ?? "null"
      let js = "(window.__bfHostResolve || window.__bfTabletNativeResolve)(\(idJson),\(ok ? "true" : "false"),\(resJson),\(errJson));"
      self.webView?.evaluateJavaScript(js, completionHandler: nil)
    }
  }

  private func emitMicChunkToJS(_ chunk: [String: Any]) {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      let payload = Self.encodeJsonValue(chunk)
      self.webView?.evaluateJavaScript("window.__bfTabletNativeMicChunk && window.__bfTabletNativeMicChunk(\(payload));", completionHandler: nil)
    }
  }

  private func emitMicErrorToJS(_ errPayload: [String: Any]) {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      let payload = Self.encodeJsonValue(errPayload)
      self.webView?.evaluateJavaScript("window.__bfTabletNativeMicError && window.__bfTabletNativeMicError(\(payload));", completionHandler: nil)
    }
  }

  internal static func encodeJsonString(_ value: String) -> String {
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


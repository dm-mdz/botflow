import AVFoundation
import Foundation
import UIKit

/// Extension on `BotFlowRootViewController` wiring:
/// - `Z1` `MobileRemoteDeskBridge` -> `BotFlowAfarStreamAdapter` (`BF-1066` 1:1 `Afar_C` modal `AFStreamViewController`)
/// - Optional `#if BOTFLOW_APPSTORE_DEMO` Offline Demo Mode (`BF-1079`, OFF by default)
/// - Native T3 bridges, WebView viewport/keyboard locks, and Simulator diagnostics.
extension BotFlowRootViewController {
  internal func dispatchAfarOrDemoBridgeCall(reqId: String, method: String, params: [String: Any]) -> Bool {
    switch method {
    #if BOTFLOW_APPSTORE_DEMO
    case "demo.open":
      let mode = params["mode"] as? String ?? "chat"
      presentOfflineDemo(initialMode: mode) { _ in
        self.resolveJS(reqId: reqId, ok: true, result: ["ok": true, "mode": mode], error: nil)
      }
      return true
    #endif
    case "appstore.audit":
      resolveJS(reqId: reqId, ok: true, result: AppStoreCompliance.auditBundleCompliance(), error: nil)
      return true
    case "audio.lifecycle_status":
      MobileAudioLifecycleArbitrator.shared.snapshot { [weak self] arbSnap in
        self?.resolveJS(reqId: reqId, ok: true, result: [
          "ok": true,
          "arbitrator": arbSnap,
          "afarActive": self?.remoteDeskBridge?.isSessionActive ?? false,
        ], error: nil)
      }
      return true
    case "pair.verify_and_enroll":
      let fallbackHost = params["fallbackHost"] as? String
      let fallbackPort = (params["fallbackPort"] as? NSNumber)?.intValue
      pairingBridge.pairPrimary(
        presentingViewController: self,
        fallbackHost: fallbackHost,
        fallbackPort: fallbackPort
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
      return true
    case "pair.unpair":
      let delTok = secureStorage.deleteString(key: "bf_auth_token")
      let delMeta = secureStorage.deleteString(key: "bf_paired_primary_v1")
      DispatchQueue.main.async { [weak self] in
        #if BOTFLOW_APPSTORE_DEMO
        self?.mountUnpairedOfflineDemoPillIfNeeded()
        #endif
        self?.resetViewportZoomIfNeeded()
      }
      resolveJS(reqId: reqId, ok: delTok && delMeta, result: ["ok": delTok && delMeta], error: nil)
      return true
    case "secure_storage.delete", "storage.delete":
      let key = params["key"] as? String ?? ""
      let ok = secureStorage.deleteString(key: key)
      if ok && (key == "bf_auth_token" || key == "bf_paired_primary_v1") {
        DispatchQueue.main.async { [weak self] in
          #if BOTFLOW_APPSTORE_DEMO
          self?.mountUnpairedOfflineDemoPillIfNeeded()
          #endif
          self?.resetViewportZoomIfNeeded()
        }
      }
      resolveJS(reqId: reqId, ok: ok, result: ["ok": ok], error: ok ? nil : "Keychain 删除失败或键名非法")
      return true
    default:
      if method.hasPrefix("remote_desk.") {
        return ensureRemoteDeskBridge().dispatch(reqId: reqId, method: method, params: params)
      }
      return false
    }
  }

  internal func ensureRemoteDeskBridge() -> MobileRemoteDeskBridge {
    if let existing = remoteDeskBridge { return existing }
    let created = MobileRemoteDeskBridge(rootController: self)
    remoteDeskBridge = created
    return created
  }

  #if BOTFLOW_APPSTORE_DEMO
  internal func mountUnpairedOfflineDemoPillIfNeeded() {
    let isPaired = !(secureStorage.readString(key: "bf_auth_token") ?? "").isEmpty
    let isStep0PoC = ProcessInfo.processInfo.arguments.contains("-BFStep0PoC")
    if isPaired || isStep0PoC {
      offlineDemoPillButton?.isHidden = true
      offlineDemoPillButton?.removeFromSuperview()
      offlineDemoPillButton = nil
      return
    }
    if let existing = offlineDemoPillButton {
      existing.isHidden = false
      view.bringSubviewToFront(existing)
      return
    }
    let btn = UIButton(type: .system)
    var cfg = UIButton.Configuration.filled()
    cfg.title = (Locale.preferredLanguages.first?.lowercased().hasPrefix("zh") == true) ? "离线体验" : "Try Offline Demo"
    cfg.image = UIImage(
      systemName: "play.circle.fill",
      withConfiguration: UIImage.SymbolConfiguration(pointSize: 13, weight: .semibold)
    )
    cfg.imagePadding = 6
    cfg.cornerStyle = .capsule
    cfg.baseBackgroundColor = UIColor(red: 0.11, green: 0.14, blue: 0.20, alpha: 0.94)
    cfg.baseForegroundColor = .white
    cfg.contentInsets = NSDirectionalEdgeInsets(top: 8, leading: 14, bottom: 8, trailing: 14)
    cfg.titleTextAttributesTransformer = UIConfigurationTextAttributesTransformer { incoming in
      var out = incoming
      out.font = UIFont.systemFont(ofSize: 13, weight: .semibold)
      return out
    }
    btn.configuration = cfg
    btn.accessibilityIdentifier = "bf_try_offline_demo_pill"
    btn.addTarget(self, action: #selector(handleTryOfflineDemoTap), for: .touchUpInside)
    btn.translatesAutoresizingMaskIntoConstraints = false
    view.addSubview(btn)
    NSLayoutConstraint.activate([
      btn.centerXAnchor.constraint(equalTo: view.centerXAnchor),
      btn.bottomAnchor.constraint(equalTo: view.safeAreaLayoutGuide.bottomAnchor, constant: -112),
    ])
    offlineDemoPillButton = btn
  }

  @objc internal func handleTryOfflineDemoTap() {
    MobileSystemCapabilitiesBridge.triggerHaptic(style: "light")
    presentOfflineDemo(initialMode: "chat")
  }

  internal func presentOfflineDemo(initialMode: String = "chat", completion: ((OfflineDemoModeController) -> Void)? = nil) {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      self.activeDemoVC?.dismiss(animated: false)
      let demoVC = OfflineDemoModeController()
      self.activeDemoVC = demoVC
      self.present(demoVC, animated: true) {
        if initialMode == "z2" {
          demoVC.openDemoPreviewSheetZ2(verifyIsolation: false)
        }
        completion?(demoVC)
      }
    }
  }

  internal func runDemoShowcaseIfRequested() {
    let args = ProcessInfo.processInfo.arguments
    guard let idx = args.firstIndex(of: "-BFDemoShowcase") else { return }
    let mode = (idx + 1 < args.count) ? args[idx + 1] : "chat"
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.6) { [weak self] in
      guard let self = self else { return }
      if mode == "pairing" {
        self.mountUnpairedOfflineDemoPillIfNeeded()
        return
      }
      self.presentOfflineDemo(initialMode: "chat") { demoVC in
        if mode == "chat" {
          demoVC.sendDemoChatPrompt("Verify offline demo chat & native iOS bridges")
        } else if mode == "z2" {
          demoVC.openDemoPreviewSheetZ2(verifyIsolation: true) { _ in }
        }
      }
    }
  }
  #endif

  internal func notifyWebViewEvent(name: String, detail: [String: Any]) {
    guard JSONSerialization.isValidJSONObject(detail),
          let data = try? JSONSerialization.data(withJSONObject: detail),
          let json = String(data: data, encoding: .utf8) else { return }
    let js = "window.dispatchEvent(new CustomEvent('\(name)', { detail: \(json) }));"
    DispatchQueue.main.async { [weak self] in
      self?.webView?.evaluateJavaScript(js, completionHandler: nil)
    }
  }

  // MARK: - WKWebView Viewport Zoom & Scroll-Origin Lock (`#41571` / `BF-793` / `BF-768`)

  internal func lockWebViewScrollOriginIfNeeded(scheduleNextFrame: Bool = false) {
    let applyLock = { [weak self] in
      guard let sv = self?.webView?.scrollView else { return }
      if sv.contentInset != .zero { sv.contentInset = .zero }
      if sv.verticalScrollIndicatorInsets != .zero || sv.horizontalScrollIndicatorInsets != .zero {
        sv.scrollIndicatorInsets = .zero
      }
      if sv.contentOffset != .zero { sv.setContentOffset(.zero, animated: false) }
      if sv.zoomScale != 1.0 { sv.setZoomScale(1.0, animated: false) }
    }
    if Thread.isMainThread { applyLock() } else { DispatchQueue.main.async(execute: applyLock) }
    if scheduleNextFrame {
      DispatchQueue.main.async(execute: applyLock)
    }
  }

  internal func computeDockedKeyboardOverlapHeight(from notification: Notification) -> Int {
    guard let userInfo = notification.userInfo,
          let endFrameScreen = (userInfo[UIResponder.keyboardFrameEndUserInfoKey] as? NSValue)?.cgRectValue else {
      return currentKeyboardInsetPx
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
    return max(0, Int(ceil(overlapHeight)))
  }

  @objc internal func handleKeyboardDidChangeFrame(_ notification: Notification) {
    let insetPx = computeDockedKeyboardOverlapHeight(from: notification)
    applyKeyboardInset(insetPx)
    pushSafeAreaInsetsToWeb()
  }

  internal func handleViewWillTransition(to size: CGSize, with coordinator: UIViewControllerTransitionCoordinator) {
    let hasFirstResponder = findFirstResponder(in: view) != nil
    if !hasFirstResponder {
      currentKeyboardInsetPx = 0
    }
    lockWebViewScrollOriginIfNeeded(scheduleNextFrame: true)
    pushSafeAreaInsetsToWeb()
    coordinator.animate(alongsideTransition: { [weak self] _ in
      self?.lockWebViewScrollOriginIfNeeded()
    }, completion: { [weak self] _ in
      guard let self = self else { return }
      if self.findFirstResponder(in: self.view) == nil {
        self.currentKeyboardInsetPx = 0
      }
      self.lockWebViewScrollOriginIfNeeded(scheduleNextFrame: true)
      self.pushSafeAreaInsetsToWeb()
    })
  }

  private func findFirstResponder(in root: UIView) -> UIView? {
    if root.isFirstResponder { return root }
    for child in root.subviews {
      if let found = findFirstResponder(in: child) { return found }
    }
    return nil
  }

  internal func setPrivacyCoverVisible(_ visible: Bool) {
    if visible {
      if privacyCoverView == nil {
        let blur = UIVisualEffectView(effect: UIBlurEffect(style: .systemMaterial))
        blur.frame = view.bounds
        blur.autoresizingMask = [.flexibleWidth, .flexibleHeight]
        view.addSubview(blur)
        privacyCoverView = blur
      }
      if let cover = privacyCoverView {
        cover.frame = view.bounds
        cover.isHidden = false
        view.bringSubviewToFront(cover)
      }
    } else {
      privacyCoverView?.removeFromSuperview()
      privacyCoverView = nil
    }
  }

  internal func startT3NetworkAndNotificationMonitors() {
    MobileSystemCapabilitiesBridge.startNetworkMonitor { [weak self] netType in
      guard let self = self else { return }
      let lit = "\"\(netType)\""
      DispatchQueue.main.async {
        self.webView?.evaluateJavaScript(
          "window.__bfHostNetworkType && window.__bfHostNetworkType(\(lit));",
          completionHandler: nil
        )
      }
    }
    MobileSystemCapabilitiesBridge.installNotificationTapHandler { [weak self] payload in
      guard let self = self,
            JSONSerialization.isValidJSONObject(payload),
            let data = try? JSONSerialization.data(withJSONObject: payload),
            let json = String(data: data, encoding: .utf8) else { return }
      DispatchQueue.main.async {
        self.webView?.evaluateJavaScript(
          "window.__bfHostNotificationTap && window.__bfHostNotificationTap(\(json));",
          completionHandler: nil
        )
      }
    }
  }

  /// Dispatches the 6 canonical `v3:201` native bridge operations (`B1`):
  /// `qr.scan`, `media.pickAndUpload`, `system.share`, `notif.local`, `system.networkType`, `lifecycle.state`.
  internal func dispatchT3NativeBridgeCall(reqId: String, method: String, params: [String: Any]) -> Bool {
    switch method {
    case "qr.scan":
      handleT3QrScan(reqId: reqId, params: params)
      return true
    case "media.pickAndUpload":
      fileShareBridge.pickAndUploadMedia(
        params: params,
        sessionProvider: resolveHttpSession,
        presentingViewController: self
      ) { [weak self] ok, payload, err in
        self?.resolveJS(reqId: reqId, ok: ok, result: payload, error: err)
      }
      return true
    case "system.share":
      fileShareBridge.presentSystemShare(
        params: params,
        sessionProvider: resolveHttpSession,
        presentingViewController: self
      ) { [weak self] ok, payload, err in
        self?.resolveJS(reqId: reqId, ok: ok, result: payload, error: err)
      }
      return true
    case "notif.local":
      MobileSystemCapabilitiesBridge.postLocalNotification(params: params) { [weak self] payload in
        self?.resolveJS(reqId: reqId, ok: true, result: payload, error: nil)
      }
      return true
    case "system.networkType", "host.network_type":
      let netType = MobileSystemCapabilitiesBridge.currentNetworkType()
      resolveJS(reqId: reqId, ok: true, result: ["ok": true, "networkType": netType], error: nil)
      return true
    case "lifecycle.state":
      resolveJS(reqId: reqId, ok: true, result: ["ok": true, "state": currentLifecycleState], error: nil)
      return true
    default:
      return false
    }
  }

  private func handleT3QrScan(reqId: String, params: [String: Any]) {
    if let provided = params["qrPayload"] as? String, !provided.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
      let check = MobileSystemCapabilitiesBridge.validatePairingQrStrict(
        rawQr: provided,
        ed25519PubHex: params["ed25519Pub"] as? String
      )
      resolveJS(reqId: reqId, ok: true, result: check, error: nil)
      return
    }
    guard MobileSystemCapabilitiesBridge.isCameraCaptureAvailable() else {
      resolveJS(reqId: reqId, ok: true, result: [
        "ok": false,
        "error": "unsupported_on_host",
        "fallback": "manual_pair_code",
        "message": "Camera unavailable on this host; enter pairing code manually",
      ], error: nil)
      return
    }
    let authStatus = AVCaptureDevice.authorizationStatus(for: .video)
    if authStatus == .denied || authStatus == .restricted {
      resolveJS(reqId: reqId, ok: true, result: [
        "ok": false,
        "error": "permission_denied",
        "fallback": "manual_pair_code",
        "message": "Camera permission denied",
      ], error: nil)
      return
    }
    let present = { [weak self] in
      guard let self = self else { return }
      let scanner = TabletQrScanSheet { [weak self] rawQr, scanErr in
        guard let self = self else { return }
        if let scanErr = scanErr {
          self.resolveJS(reqId: reqId, ok: true, result: [
            "ok": false, "error": "unsupported_on_host", "fallback": "manual_pair_code", "message": scanErr,
          ], error: nil)
          return
        }
        guard let qrText = rawQr, !qrText.isEmpty else {
          self.resolveJS(reqId: reqId, ok: true, result: ["ok": false, "error": "cancelled"], error: nil)
          return
        }
        let check = MobileSystemCapabilitiesBridge.validatePairingQrStrict(
          rawQr: qrText,
          ed25519PubHex: params["ed25519Pub"] as? String
        )
        self.resolveJS(reqId: reqId, ok: true, result: check, error: nil)
      }
      scanner.modalPresentationStyle = .fullScreen
      self.present(scanner, animated: true)
    }
    if authStatus == .authorized {
      DispatchQueue.main.async(execute: present)
    } else {
      AVCaptureDevice.requestAccess(for: .video) { [weak self] granted in
        DispatchQueue.main.async {
          if granted {
            present()
          } else {
            self?.resolveJS(reqId: reqId, ok: true, result: [
              "ok": false,
              "error": "permission_denied",
              "fallback": "manual_pair_code",
              "message": "Camera permission denied",
            ], error: nil)
          }
        }
      }
    }
  }

  internal func lockWebViewScrollZoom(_ scrollView: UIScrollView) {
    scrollView.minimumZoomScale = 1.0
    scrollView.maximumZoomScale = 1.0
    scrollView.bouncesZoom = false
    scrollView.pinchGestureRecognizer?.isEnabled = false
    lockWebViewScrollOriginIfNeeded()
  }

  internal func resetViewportZoomIfNeeded() {
    let apply = { [weak self] in
      guard let self = self, let wv = self.webView else { return }
      let sv = wv.scrollView
      sv.minimumZoomScale = 1.0
      sv.maximumZoomScale = 1.0
      sv.bouncesZoom = false
      sv.pinchGestureRecognizer?.isEnabled = false
      self.lockWebViewScrollOriginIfNeeded(scheduleNextFrame: true)
      wv.evaluateJavaScript("window.scrollTo && window.scrollTo(0, 0);", completionHandler: nil)
      #if DEBUG && targetEnvironment(simulator)
      self.applySimulatorOrientationAndWriteTelemetry()
      #endif
    }
    if Thread.isMainThread { apply() } else { DispatchQueue.main.async(execute: apply) }
  }

  #if DEBUG && targetEnvironment(simulator)
  private static var simCmdTimer: Timer?
  private static var simLastSeq: Int = 0
  private static var simBusy: Bool = false

  private func applySimulatorOrientationAndWriteTelemetry() {
    let env = ProcessInfo.processInfo.environment
    if let desired = env["BF_E2E_ORIENTATION"]?.lowercased(), !desired.isEmpty {
      let needLandscape = (desired == "landscape" && view.bounds.width < view.bounds.height)
      let needPortrait = (desired == "portrait" && view.bounds.width > view.bounds.height)
      if needLandscape || needPortrait {
        SimOrientationAppDelegate.applyLockedOrientation(desired)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.8) { [weak self] in
          self?.applySimulatorOrientationAndWriteTelemetry()
        }
      }
    }
    captureSimulatorSnapshot { snapshot in
      if let outData = try? JSONSerialization.data(withJSONObject: snapshot, options: [.sortedKeys]) {
        let dest = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("bf_sim_geom.json")
        try? outData.write(to: dest, options: .atomic)
      }
    }
    if !(env["BF_E2E_HOST"] ?? "").isEmpty && Self.simCmdTimer == nil {
      Self.simCmdTimer = Timer.scheduledTimer(withTimeInterval: 0.15, repeats: true) { [weak self] _ in
        self?.pollSimulatorCommandFile()
      }
    }
  }

  private func captureSimulatorSnapshot(completion: @escaping ([String: Any]) -> Void) {
    guard let wv = webView else { completion([:]); return }
    let sv = wv.scrollView
    let isPaired = !(secureStorage.readString(key: "bf_auth_token") ?? "").isEmpty
    #if BOTFLOW_APPSTORE_DEMO
    let pillVisible = (offlineDemoPillButton != nil && !(offlineDemoPillButton?.isHidden ?? true))
    #else
    let pillVisible = false
    #endif
    var snapshot: [String: Any] = [
      "boundsW": Int(round(view.bounds.width)), "boundsH": Int(round(view.bounds.height)),
      "orientation": view.bounds.width > view.bounds.height ? "landscape" : "portrait",
      "keyboardInsetPx": currentKeyboardInsetPx,
      "contentOffsetX": Double(sv.contentOffset.x), "contentOffsetY": Double(sv.contentOffset.y),
      "contentInsetTop": Double(sv.contentInset.top), "contentInsetBottom": Double(sv.contentInset.bottom),
      "zoomScale": Double(sv.zoomScale), "isPaired": isPaired, "offlinePillVisible": pillVisible,
    ]
    let js = """
      (() => {
        const comp = document.querySelector('[data-testid="composer-bar"], [data-testid="phone-chat-composer"], [data-testid="composer-textarea"], [data-testid="phone-composer-input"]');
        const cr = comp ? comp.getBoundingClientRect() : null;
        const rail = document.querySelector('[data-testid="rail-project-avatar-btn"], aside, nav[aria-label]');
        const rr = rail ? rail.getBoundingClientRect() : null;
        const msgs = document.querySelectorAll('[data-testid^="msg-bubble-"], [data-testid^="phone-msg-user-"], [data-testid^="phone-msg-bot-"]');
        const scroller = document.querySelector('.bf-virtual-list, .bf-vlist, .ph-chat-scroll, [data-testid="chat-pane"] [class*="scroll"], [data-testid="phone-chat-view"] [class*="scroll"]');
        const kbVar = getComputedStyle(document.documentElement).getPropertyValue('--bf-kb-height').trim();
        return JSON.stringify({
          bfNativeKbOwner: document.documentElement.dataset.bfNativeKbOwner || '',
          kbOpen: document.documentElement.dataset.kbOpen || '',
          kbCssVar: kbVar,
          hasMobileSixBridges: Boolean(window.botflow && window.botflow.mobileSixBridges && typeof window.botflow.mobileSixBridges.scanQr === 'function'),
          sixBridgeKeys: window.botflow && window.botflow.mobileSixBridges ? Object.keys(window.botflow.mobileSixBridges).sort() : [],
          innerWidth: window.innerWidth, innerHeight: window.innerHeight,
          bodyLen: (document.body && document.body.innerText ? document.body.innerText.trim().length : 0),
          composerVisible: Boolean(cr && cr.width > 40 && cr.height > 20),
          composerTop: cr ? Math.round(cr.top) : -1, composerBottom: cr ? Math.round(cr.bottom) : -1,
          leftRailLeft: rr ? Math.round(rr.left) : 0, leftRailWidth: rr ? Math.round(rr.width) : 0,
          populatedMsgCount: msgs.length,
          scrollTop: scroller ? Math.round(scroller.scrollTop) : 0,
          maxScrollTop: scroller ? Math.max(0, Math.round(scroller.scrollHeight - scroller.clientHeight)) : 0
        });
      })()
    """
    wv.evaluateJavaScript(js) { res, _ in
      if let raw = res as? String, let data = raw.data(using: .utf8),
         let dom = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
        snapshot["dom"] = dom
      }
      completion(snapshot)
    }
  }

  private func writeSimulatorAck(seq: Int, ok: Bool, extra: [String: Any], snapshot: [String: Any]) {
    var payload: [String: Any] = ["seq": seq, "ok": ok, "geometry": snapshot]
    for (k, v) in extra { payload[k] = v }
    if let data = try? JSONSerialization.data(withJSONObject: payload, options: [.sortedKeys]) {
      let dest = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("bf_sim_ack.json")
      try? data.write(to: dest, options: .atomic)
    }
    Self.simBusy = false
  }

  private func pollSimulatorCommandFile() {
    guard !Self.simBusy else { return }
    let cmdUrl = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("bf_sim_cmd.json")
    guard let data = try? Data(contentsOf: cmdUrl),
          let cmd = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
          let seq = cmd["seq"] as? Int,
          seq > Self.simLastSeq,
          let action = cmd["action"] as? String else { return }
    Self.simLastSeq = seq
    Self.simBusy = true
    switch action {
    case "snapshot":
      captureSimulatorSnapshot { [weak self] snap in
        self?.writeSimulatorAck(seq: seq, ok: true, extra: [:], snapshot: snap)
      }
    case "set_orientation":
      let mode = cmd["orientation"] as? String ?? "landscape"
      SimOrientationAppDelegate.applyLockedOrientation(mode)
      DispatchQueue.main.asyncAfter(deadline: .now() + 0.9) { [weak self] in
        self?.captureSimulatorSnapshot { snap in
          self?.writeSimulatorAck(seq: seq, ok: true, extra: ["requestedOrientation": mode], snapshot: snap)
        }
      }
    case "post_kb":
      let kind = cmd["kind"] as? String ?? "willChange"
      let h = CGFloat((cmd["heightPx"] as? NSNumber)?.doubleValue ?? 0.0)
      let screenBounds = view.window?.screen.bounds ?? view.bounds
      let kbRect = CGRect(x: 0, y: max(0, screenBounds.height - h), width: screenBounds.width, height: h)
      let name: Notification.Name
      switch kind {
      case "didChange": name = UIResponder.keyboardDidChangeFrameNotification
      case "didHide": name = UIResponder.keyboardDidHideNotification
      default: name = UIResponder.keyboardWillChangeFrameNotification
      }
      NotificationCenter.default.post(
        name: name,
        object: nil,
        userInfo: [UIResponder.keyboardFrameEndUserInfoKey: NSValue(cgRect: kbRect)]
      )
      DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { [weak self] in
        self?.captureSimulatorSnapshot { snap in
          self?.writeSimulatorAck(seq: seq, ok: true, extra: ["kbKind": kind, "requestedHeightPx": Int(h)], snapshot: snap)
        }
      }
    case "eval_js":
      let script = cmd["script"] as? String ?? "return null;"
      guard let wv = webView else {
        writeSimulatorAck(seq: seq, ok: false, extra: ["error": "no_webview"], snapshot: [:])
        return
      }
      let wrapped = "return JSON.stringify(await (async () => { \(script) })());"
      wv.callAsyncJavaScript(wrapped, arguments: [:], in: nil, in: .page) { [weak self] (result: Result<Any, Error>) in
        guard let self = self else { return }
        switch result {
        case .success(let val):
          self.captureSimulatorSnapshot { snap in
            self.writeSimulatorAck(seq: seq, ok: true, extra: ["resultJson": val as? String ?? "null"], snapshot: snap)
          }
        case .failure(let err):
          self.captureSimulatorSnapshot { snap in
            self.writeSimulatorAck(seq: seq, ok: false, extra: ["error": err.localizedDescription], snapshot: snap)
          }
        }
      }
    default:
      writeSimulatorAck(seq: seq, ok: false, extra: ["error": "unknown_action"], snapshot: [:])
    }
  }
  #endif

  @objc internal func handleKeyboardDidHide(_ notification: Notification) {
    applyKeyboardInset(0)
    resetViewportZoomIfNeeded()
  }

  func viewForZooming(in scrollView: UIScrollView) -> UIView? {
    nil
  }

  func scrollViewDidZoom(_ scrollView: UIScrollView) {
    guard scrollView === webView?.scrollView else { return }
    if scrollView.zoomScale != 1.0 {
      scrollView.zoomScale = 1.0
    }
    if scrollView.contentOffset.x != 0 || scrollView.contentOffset.y != 0 {
      scrollView.contentOffset = .zero
    }
  }

  func scrollViewDidEndZooming(_ scrollView: UIScrollView, with view: UIView?, atScale scale: CGFloat) {
    guard scrollView === webView?.scrollView else { return }
    resetViewportZoomIfNeeded()
  }
}

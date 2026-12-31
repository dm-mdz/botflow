import Foundation
import UIKit
import WebKit

/// Weak proxy breaking `CADisplayLink` -> `BotFlowRootViewController` retain cycles so
/// `deinit` runs immediately and any orphaned link self-invalidates (0 Hz idle cost).
private final class KeyboardOriginDisplayLinkProxy: NSObject {
  weak var owner: BotFlowRootViewController?

  init(owner: BotFlowRootViewController) {
    self.owner = owner
  }

  @objc func onTick(_ link: CADisplayLink) {
    guard let owner = owner else {
      link.invalidate()
      return
    }
    owner.handleKeyboardOriginDisplayLinkTick(link)
  }
}

/// Extracted iOS/iPadOS keyboard settlement, webpage content mode (`T4-ISS-03`),
/// continuous scroll-origin anti-black-void lock (`T4-ISS-10` + `BF-1145` + `BF-1155`), and
/// 3-state `'system'|'light'|'dark'` theme management (`T4-ISS-12`) for `BotFlowRootViewController`.
extension BotFlowRootViewController {
  internal func configureWebViewPagePreferences(_ config: WKWebViewConfiguration) {
    config.defaultWebpagePreferences.preferredContentMode = .mobile
  }

  internal func installLeftEdgeBackGesture() {
    let pan = UIScreenEdgePanGestureRecognizer(target: self, action: #selector(handleLeftEdgeBackSwipe(_:)))
    pan.edges = .left
    pan.cancelsTouchesInView = false
    view.addGestureRecognizer(pan)
  }

  private var hasBlockingNativeModal: Bool {
    if (remoteDeskBridge?.isSessionActive == true) || activePreviewVC != nil || presentedViewController != nil {
      return true
    }
    #if BOTFLOW_APPSTORE_DEMO
    if activeDemoVC != nil { return true }
    #endif
    return false
  }

  @objc internal func handleLeftEdgeBackSwipe(_ gesture: UIScreenEdgePanGestureRecognizer) {
    guard gesture.state == .ended else { return }
    let translation = gesture.translation(in: view)
    let dx = translation.x
    let dy = translation.y
    let vx = gesture.velocity(in: view).x
    guard dx >= 44.0 || vx >= 320.0 else { return }
    guard abs(dy) <= max(24.0, abs(dx) * 0.85) else { return }
    if hasBlockingNativeModal { return }
    guard let wv = webView else { return }
    let endPt = gesture.location(in: wv)
    let tr = gesture.translation(in: wv)
    let startX = max(0.0, min(wv.bounds.width, endPt.x - tr.x))
    let startY = max(0.0, min(wv.bounds.height, endPt.y - tr.y))
    let probeJs = Self.buildLeftEdgeConflictProbeScript(startX: startX, startY: startY)
    wv.evaluateJavaScript(probeJs) { [weak self] result, _ in
      guard let self = self else { return }
      if (result as? Bool) == true { return }
      if self.hasBlockingNativeModal { return }
      let js = "(function(){try{if(typeof window.__bfHandleSystemBack==='function'){var r=window.__bfHandleSystemBack('ios_edge_swipe');return r===true||Boolean(r&&r.handled===true);}" +
        "var e=new CustomEvent('bf:phone-back',{cancelable:true,detail:{source:'ios_edge_swipe'}});window.dispatchEvent(e);return e.defaultPrevented;}catch(_){return false;}})();"
      self.webView?.evaluateJavaScript(js, completionHandler: nil)
    }
  }

  /// BF-1038: Returns `true` when left-edge back swipe should yield to an open Lightbox
  /// or horizontal carousel/scroller starting at `(startX, startY)`.
  internal static func buildLeftEdgeConflictProbeScript(startX: CGFloat, startY: CGFloat) -> String {
    let sx = Int(round(startX))
    let sy = Int(round(startY))
    return "(function(){try{" +
      "var lb=document.querySelector('[data-testid=\"local-media-gallery\"],.bf-lb,[data-testid=\"media-lightbox\"],[data-testid=\"chat-lightbox\"]');" +
      "if(lb){var lr=lb.getBoundingClientRect();if(lr.width>0&&lr.height>0){return true;}}" +
      "var el=document.elementFromPoint(\(sx),\(sy));" +
      "while(el&&el!==document.body&&el!==document.documentElement){" +
      "if(el.matches&&(el.matches('[data-testid=\"local-media-gallery\"],.bf-lb,[data-horizontal-scroll=\"true\"],[data-swipe-carousel=\"true\"]'))){return true;}" +
      "var cs=window.getComputedStyle?window.getComputedStyle(el):null;" +
      "if(cs&&(cs.overflowX==='auto'||cs.overflowX==='scroll')&&el.scrollWidth>el.clientWidth+4){return true;}" +
      "el=el.parentElement;" +
      "}" +
      "return false;}catch(_){return false;}})();"
  }

  internal func registerKeyboardObservers() {
    let nc = NotificationCenter.default
    nc.addObserver(self, selector: #selector(handleKeyboardWillChangeFrame(_:)), name: UIResponder.keyboardWillShowNotification, object: nil)
    nc.addObserver(self, selector: #selector(handleKeyboardWillChangeFrame(_:)), name: UIResponder.keyboardWillChangeFrameNotification, object: nil)
    nc.addObserver(self, selector: #selector(handleKeyboardDidShowSettled(_:)), name: UIResponder.keyboardDidShowNotification, object: nil)
    nc.addObserver(self, selector: #selector(handleKeyboardDidChangeFrameSettled(_:)), name: UIResponder.keyboardDidChangeFrameNotification, object: nil)
    nc.addObserver(self, selector: #selector(handleKeyboardWillHide(_:)), name: UIResponder.keyboardWillHideNotification, object: nil)
    nc.addObserver(self, selector: #selector(handleKeyboardDidHideSettled(_:)), name: UIResponder.keyboardDidHideNotification, object: nil)
    nc.addObserver(self, selector: #selector(handleDidReceiveMemoryWarning(_:)), name: UIApplication.didReceiveMemoryWarningNotification, object: nil)
  }

  @objc internal func handleDidReceiveMemoryWarning(_ notification: Notification) {
    notifyMemoryPressure(level: "warning")
  }

  func notifyMemoryPressure(level: String) {
    let levelJson = Self.encodeJsonString(level)
    let js = "window.__bfHostMemoryPressure && window.__bfHostMemoryPressure(\(levelJson));"
    DispatchQueue.main.async { [weak self] in
      self?.webView?.evaluateJavaScript(js, completionHandler: nil)
    }
  }

  internal static let maxKeyboardOriginLockDurationSec: TimeInterval = 0.45
  internal static let settledKeyboardOriginGraceSec: TimeInterval = 0.10

  /// BF-1183: Detects genuine Portrait <-> Landscape aspect flips (ignoring same-orientation size tweaks).
  internal static func isOrientationChange(from currentSize: CGSize, to targetSize: CGSize) -> Bool {
    guard currentSize.width > 0, currentSize.height > 0, targetSize.width > 0, targetSize.height > 0 else {
      return false
    }
    return (currentSize.width > currentSize.height) != (targetSize.width > targetSize.height)
  }

  /// BF-1183: Caps reported keyboard overlap to <= 85% of viewport height so a stale portrait
  /// keyboard frame (e.g. 397pt) can never crush a rotated landscape screen (402pt -> 5pt).
  internal static func clampedKeyboardInset(_ rawInsetPx: Int, viewportHeight: CGFloat) -> Int {
    let nonNeg = max(0, rawInsetPx)
    guard viewportHeight > 0 else { return nonNeg }
    let maxReasonable = max(0, Int(floor(viewportHeight * 0.85)))
    return min(nonNeg, maxReasonable)
  }

  /// BF-1183: Resigns orphaned `WKContentView` firstResponder / DOM editable focus and resets
  /// stale keyboard & scroll state BEFORE Svelte swaps `CompactShell` <-> `WideShell` on rotation.
  @discardableResult
  internal func prepareForRotationTransition(to size: CGSize) -> Bool {
    let orientationChanged = Self.isOrientationChange(from: view.bounds.size, to: size)
    isRotatingInterface = true
    rotationSettleWork?.cancel()
    rotationSettleWork = nil
    settledOriginWork?.cancel()
    settledOriginWork = nil
    if orientationChanged {
      stopKeyboardOriginDisplayLinkLock()
      webView?.evaluateJavaScript(
        "(function(){try{var a=document.activeElement;if(a&&typeof a.blur==='function'&&a!==document.body&&a!==document.documentElement){a.blur();}if(window.scrollTo)window.scrollTo(0,0);if(document.documentElement)document.documentElement.scrollTop=0;if(document.body)document.body.scrollTop=0;}catch(_){}})();",
        completionHandler: nil
      )
      view.endEditing(true)
      webView?.endEditing(true)
      currentKeyboardInsetPx = 0
      lastPushedViewportKey = ""
      stabilizeSurfaceChromeForKeyboardTransition()
    }
    lockWebViewScrollOriginIfNeeded(scheduleNextFrame: true)
    pushSafeAreaInsetsToWeb(force: true, overrideSize: size)
    return orientationChanged
  }

  /// BF-1183: Finalizes rotation after `UIViewControllerTransitionCoordinator` completes,
  /// forcing clean frame/scroll/keyboard/viewport sync and notifying JS composers to recover.
  internal func finalizeRotationTransition(orientationChanged: Bool) {
    isRotatingInterface = false
    if orientationChanged {
      stopKeyboardOriginDisplayLinkLock()
      if currentKeyboardInsetPx != 0 {
        currentKeyboardInsetPx = 0
      }
      lastPushedViewportKey = ""
    }
    if let wv = webView, wv.frame != view.bounds {
      wv.frame = view.bounds
    }
    stabilizeSurfaceChromeForKeyboardTransition()
    lockWebViewScrollOriginIfNeeded(scheduleNextFrame: true)
    pushSafeAreaInsetsToWeb(force: true)
    dispatchRotationSettledToWeb(resetKeyboard: orientationChanged)

    rotationSettleWork?.cancel()
    let work = DispatchWorkItem { [weak self] in
      guard let self = self, !self.isRotatingInterface else { return }
      self.rotationSettleWork = nil
      if let wv = self.webView, wv.frame != self.view.bounds {
        wv.frame = self.view.bounds
      }
      self.stabilizeSurfaceChromeForKeyboardTransition()
      self.lockWebViewScrollOriginIfNeeded()
      self.pushSafeAreaInsetsToWeb(force: true)
      self.dispatchRotationSettledToWeb(resetKeyboard: orientationChanged && self.currentKeyboardInsetPx == 0)
    }
    rotationSettleWork = work
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.15, execute: work)
  }

  internal func handleBF1183RotationTransition(to size: CGSize, with coordinator: UIViewControllerTransitionCoordinator) {
    let orientationChanged = prepareForRotationTransition(to: size)
    coordinator.animate(alongsideTransition: { [weak self] _ in
      guard let self = self else { return }
      if let wv = self.webView, wv.frame != self.view.bounds {
        wv.frame = self.view.bounds
      }
      self.lockWebViewScrollOriginIfNeeded()
    }, completion: { [weak self] _ in
      self?.finalizeRotationTransition(orientationChanged: orientationChanged)
    })
  }

  internal func dispatchRotationSettledToWeb(resetKeyboard: Bool) {
    guard let wv = webView else { return }
    let insets = view.safeAreaInsets
    let top = max(0, Int(ceil(insets.top)))
    let bottom = max(0, Int(ceil(insets.bottom)))
    let left = max(0, Int(ceil(insets.left)))
    let right = max(0, Int(ceil(insets.right)))
    let kb = resetKeyboard ? 0 : max(0, currentKeyboardInsetPx)
    let widthPx = max(0, Int(round(view.bounds.width)))
    let heightPx = max(0, Int(round(view.bounds.height)))
    let orientation = widthPx > heightPx ? "landscape" : "portrait"
    let formFactor = MobileSystemCapabilitiesBridge.currentFormFactor()
    let sizeClass = MobileSystemCapabilitiesBridge.currentSizeClassName(for: traitCollection)
    let js = """
    (function(){
      if (typeof window.__bfHostRotationSettled === 'function') {
        window.__bfHostRotationSettled({
          width: \(widthPx), height: \(heightPx),
          formFactor: '\(formFactor)', sizeClass: '\(sizeClass)',
          orientation: '\(orientation)',
          safeAreaTop: \(top), safeAreaBottom: \(bottom),
          safeAreaLeft: \(left), safeAreaRight: \(right),
          keyboardHeight: \(kb),
          resetKeyboard: \(resetKeyboard ? "true" : "false")
        });
      }
    })();
    """
    wv.evaluateJavaScript(js, completionHandler: nil)
  }

  @objc internal func handleKeyboardWillChangeFrame(_ notification: Notification) {
    guard !isRotatingInterface else { return }
    let insetPx = Self.clampedKeyboardInset(computeDockedKeyboardOverlapHeight(from: notification), viewportHeight: view.bounds.height)
    stabilizeSurfaceChromeForKeyboardTransition()
    applyKeyboardInset(insetPx)
    let animDur = (notification.userInfo?[UIResponder.keyboardAnimationDurationUserInfoKey] as? NSNumber)?.doubleValue
    startKeyboardOriginDisplayLinkLock(durationSec: Self.resolvedKeyboardLockDuration(animationDuration: animDur))
    schedulePreSettleScrollOriginGuard()
  }

  @objc internal func handleKeyboardDidShowSettled(_ notification: Notification) {
    guard !isRotatingInterface else { return }
    stabilizeSurfaceChromeForKeyboardTransition()
    let insetPx = Self.clampedKeyboardInset(computeDockedKeyboardOverlapHeight(from: notification), viewportHeight: view.bounds.height)
    applyKeyboardInset(insetPx)
    capKeyboardOriginLockGraceAfterSettle()
    scheduleSettledScrollOriginCheck()
  }

  @objc internal func handleKeyboardDidChangeFrameSettled(_ notification: Notification) {
    guard !isRotatingInterface else { return }
    stabilizeSurfaceChromeForKeyboardTransition()
    let insetPx = Self.clampedKeyboardInset(computeDockedKeyboardOverlapHeight(from: notification), viewportHeight: view.bounds.height)
    applyKeyboardInset(insetPx)
    capKeyboardOriginLockGraceAfterSettle()
    scheduleSettledScrollOriginCheck()
  }

  @objc internal func handleKeyboardWillHide(_ notification: Notification) {
    stabilizeSurfaceChromeForKeyboardTransition()
    applyKeyboardInset(0)
    let animDur = (notification.userInfo?[UIResponder.keyboardAnimationDurationUserInfoKey] as? NSNumber)?.doubleValue
    startKeyboardOriginDisplayLinkLock(durationSec: Self.resolvedKeyboardLockDuration(animationDuration: animDur))
    schedulePreSettleScrollOriginGuard()
  }

  @objc internal func handleKeyboardDidHideSettled(_ notification: Notification) {
    stabilizeSurfaceChromeForKeyboardTransition()
    applyKeyboardInset(0)
    capKeyboardOriginLockGraceAfterSettle()
    scheduleSettledScrollOriginCheck()
  }

  /// BF-1155: Re-entrancy-guarded synchronous origin clamp inside `CATransaction.setDisableActions(true)`.
  /// Strips WebKit CoreAnimation `"bounds"` animations and zeroes root `WKScrollView` inset/offset
  /// without touching child scroll views or starving mid-IME compositor commits.
  internal func clampRootScrollOriginIfNeeded(_ scrollView: UIScrollView) {
    guard scrollView === webView?.scrollView, !isClampingScrollOrigin else { return }
    let hasBoundsAnim = scrollView.layer.animation(forKey: "bounds") != nil
    let needsOriginClamp = Self.shouldResetScrollViewOrigin(
      contentOffset: scrollView.contentOffset,
      contentInset: scrollView.contentInset,
      isDragging: scrollView.isDragging,
      isDecelerating: scrollView.isDecelerating
    )
    guard hasBoundsAnim || needsOriginClamp else { return }
    isClampingScrollOrigin = true
    defer { isClampingScrollOrigin = false }
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    if hasBoundsAnim {
      scrollView.layer.removeAnimation(forKey: "bounds")
    }
    if scrollView.contentInset != .zero {
      scrollView.contentInset = .zero
    }
    if scrollView.verticalScrollIndicatorInsets != .zero || scrollView.horizontalScrollIndicatorInsets != .zero {
      scrollView.scrollIndicatorInsets = .zero
    }
    if scrollView.contentOffset != .zero {
      scrollView.contentOffset = .zero
    }
    CATransaction.commit()
  }

  /// Starts or extends a short-lived `CADisplayLink` strictly across the keyboard animation window
  /// (`<= 450ms`) to defeat physical iOS 27 WebKit animated `_scrollToVisible` drift at `t=40..250ms`,
  /// auto-invalidating on deadline/settle/`deinit` for guaranteed 0 Hz idle cost.
  internal func startKeyboardOriginDisplayLinkLock(durationSec: TimeInterval = BotFlowRootViewController.maxKeyboardOriginLockDurationSec) {
    let clamped = min(max(durationSec, 0.05), Self.maxKeyboardOriginLockDurationSec)
    let deadline = ProcessInfo.processInfo.systemUptime + clamped
    keyboardOriginLockDeadlineUptime = max(keyboardOriginLockDeadlineUptime, deadline)
    if let sv = webView?.scrollView {
      clampRootScrollOriginIfNeeded(sv)
    }
    guard keyboardOriginDisplayLink == nil else { return }
    let proxy = KeyboardOriginDisplayLinkProxy(owner: self)
    let link = CADisplayLink(target: proxy, selector: #selector(KeyboardOriginDisplayLinkProxy.onTick(_:)))
    link.add(to: .main, forMode: .common)
    keyboardOriginDisplayLink = link
  }

  internal func handleKeyboardOriginDisplayLinkTick(_ link: CADisplayLink) {
    if let sv = webView?.scrollView {
      clampRootScrollOriginIfNeeded(sv)
    }
    if ProcessInfo.processInfo.systemUptime >= keyboardOriginLockDeadlineUptime {
      stopKeyboardOriginDisplayLinkLock()
    }
  }

  internal func capKeyboardOriginLockGraceAfterSettle() {
    guard keyboardOriginDisplayLink != nil else { return }
    let graceDeadline = ProcessInfo.processInfo.systemUptime + Self.settledKeyboardOriginGraceSec
    keyboardOriginLockDeadlineUptime = min(keyboardOriginLockDeadlineUptime, graceDeadline)
  }

  internal func stopKeyboardOriginDisplayLinkLock() {
    keyboardOriginDisplayLink?.invalidate()
    keyboardOriginDisplayLink = nil
    keyboardOriginLockDeadlineUptime = 0
  }

  internal static func resolvedKeyboardLockDuration(animationDuration: TimeInterval?) -> TimeInterval {
    let base = (animationDuration ?? 0.25) + 0.15
    return min(max(base, 0.35), maxKeyboardOriginLockDurationSec)
  }

  /// BF-1145: Ensures UIWindow/view/WKWebView/WKScrollView backing stays strictly theme-matched
  /// and keeps root WKScrollView insets zeroed so WebKit never exposes a black void on IME open.
  internal func stabilizeSurfaceChromeForKeyboardTransition() {
    let surface = resolvedSurfaceColor()
    if view.window?.backgroundColor != surface { view.window?.backgroundColor = surface }
    if view.backgroundColor != surface { view.backgroundColor = surface }
    guard let wv = webView else { return }
    if bootBackdropView == nil {
      if !wv.isOpaque { wv.isOpaque = true }
      if wv.backgroundColor != surface { wv.backgroundColor = surface }
      if wv.underPageBackgroundColor != surface { wv.underPageBackgroundColor = surface }
      if wv.scrollView.backgroundColor != surface { wv.scrollView.backgroundColor = surface }
    }
    let sv = wv.scrollView
    if sv.isScrollEnabled { sv.isScrollEnabled = false }
    if sv.contentInset != .zero { sv.contentInset = .zero }
    if sv.verticalScrollIndicatorInsets != .zero || sv.horizontalScrollIndicatorInsets != .zero {
      sv.scrollIndicatorInsets = .zero
    }
  }

  /// Runs a single next-runloop origin clamp alongside the bounded display-link lock (`BF-1145` + `BF-1155`).
  internal func schedulePreSettleScrollOriginGuard() {
    DispatchQueue.main.async { [weak self] in
      guard let self = self, let sv = self.webView?.scrollView else { return }
      self.clampRootScrollOriginIfNeeded(sv)
    }
  }

  internal static func shouldResetScrollViewOrigin(
    contentOffset: CGPoint,
    contentInset: UIEdgeInsets,
    isDragging: Bool,
    isDecelerating: Bool
  ) -> Bool {
    guard !isDragging && !isDecelerating else { return false }
    return contentOffset != .zero || contentInset != .zero
  }

  internal static func resolvedSurfaceColor(isDark: Bool) -> UIColor {
    isDark ? darkSurfaceColor : lightSurfaceColor
  }

  /// Dedupes integer-px keyboard inset pushes and avoids synchronous `scrollView.contentOffset`
  /// mutations during active IME transitions (`T4-ISS-10`).
  internal func applyKeyboardInset(_ insetPx: Int) {
    let clamped = max(0, insetPx)
    guard clamped != currentKeyboardInsetPx else { return }
    currentKeyboardInsetPx = clamped
    pushSafeAreaInsetsToWeb()
  }

  /// Coalesces a single deferred scroll-origin/inset sanity check strictly after `keyboardDidShow`
  /// or `keyboardDidHide` settles, preventing WebKit mid-IME tile-commit starvation.
  internal func scheduleSettledScrollOriginCheck() {
    settledOriginWork?.cancel()
    let work = DispatchWorkItem { [weak self] in
      guard let self = self, let sv = self.webView?.scrollView else { return }
      self.settledOriginWork = nil
      if sv.contentInset != .zero { sv.contentInset = .zero }
      if sv.verticalScrollIndicatorInsets != .zero || sv.horizontalScrollIndicatorInsets != .zero {
        sv.scrollIndicatorInsets = .zero
      }
      if !sv.isDragging && !sv.isDecelerating {
        if sv.contentOffset != .zero { sv.setContentOffset(.zero, animated: false) }
        if sv.zoomScale != 1.0 { sv.setZoomScale(1.0, animated: false) }
      }
    }
    settledOriginWork = work
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.05, execute: work)
  }

  internal func pushSafeAreaInsetsToWeb(force: Bool = false, overrideSize: CGSize? = nil) {
    guard let wv = webView else { return }
    let insets = view.safeAreaInsets
    let top = max(0, Int(ceil(insets.top)))
    let bottom = max(0, Int(ceil(insets.bottom)))
    let left = max(0, Int(ceil(insets.left)))
    let right = max(0, Int(ceil(insets.right)))
    let kb = max(0, currentKeyboardInsetPx)
    let formFactor = MobileSystemCapabilitiesBridge.currentFormFactor()
    let sizeClass = MobileSystemCapabilitiesBridge.currentSizeClassName(for: traitCollection)
    let targetSize = overrideSize ?? view.bounds.size
    let widthPx = max(0, Int(round(targetSize.width)))
    let heightPx = max(0, Int(round(targetSize.height)))
    let orientation = widthPx > heightPx ? "landscape" : "portrait"
    let key = "\(top),\(bottom),\(left),\(right),\(kb),\(widthPx),\(heightPx),\(formFactor),\(sizeClass),\(orientation)"
    if !force && key == lastPushedViewportKey { return }
    lastPushedViewportKey = key
    let js = """
    (function(){
      var r = document.documentElement;
      if (!r) return;
      if (typeof window.__bfHostSetSafeArea === 'function') {
        window.__bfHostSetSafeArea({top:\(top),bottom:\(bottom),left:\(left),right:\(right)});
      } else {
        r.style.setProperty('--bf-safe-top', '\(top)px');
        r.style.setProperty('--bf-safe-bottom', '\(bottom)px');
        r.style.setProperty('--bf-safe-left', '\(left)px');
        r.style.setProperty('--bf-safe-right', '\(right)px');
      }
      r.style.setProperty('--bf-kb-height', '\(kb)px');
      if (typeof window.__bfTabletSetKeyboardInset === 'function') {
        window.__bfTabletSetKeyboardInset(\(kb));
      } else {
        r.style.setProperty('--bf-kb-inset', '\(kb)px');
      }
      if (typeof window.__bfHostViewportMetrics === 'function') {
        window.__bfHostViewportMetrics({
          width: \(widthPx), height: \(heightPx),
          formFactor: '\(formFactor)', sizeClass: '\(sizeClass)',
          orientation: '\(orientation)',
          safeAreaTop: \(top), safeAreaBottom: \(bottom),
          safeAreaLeft: \(left), safeAreaRight: \(right),
          keyboardHeight: \(kb)
        });
      }
    })();
    """
    wv.evaluateJavaScript(js, completionHandler: nil)
  }

  internal func normalizeThemeMode(_ raw: String) -> String {
    switch raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
    case "dark": return "dark"
    case "light": return "light"
    default: return "system"
    }
  }

  internal func resolvedIsDark(for mode: String) -> Bool {
    switch mode {
    case "dark": return true
    case "light": return false
    default:
      let style = view.window?.traitCollection.userInterfaceStyle ?? traitCollection.userInterfaceStyle
      return style == .dark
    }
  }

  internal func resolvedSurfaceColor() -> UIColor {
    isDarkTheme ? Self.darkSurfaceColor : Self.lightSurfaceColor
  }

  internal func applyNativeTheme(_ rawTheme: String) {
    let mode = normalizeThemeMode(rawTheme)
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      self.themeMode = mode
      switch mode {
      case "dark": self.overrideUserInterfaceStyle = .dark
      case "light": self.overrideUserInterfaceStyle = .light
      default: self.overrideUserInterfaceStyle = .unspecified
      }
      let dark = self.resolvedIsDark(for: mode)
      self.isDarkTheme = dark
      self.applySurfaceChromeTheme(dark: dark)
      self.onThemeChange?(dark)
      self.onThemeModeChange?(mode, dark)
      self.setNeedsStatusBarAppearanceUpdate()
    }
  }

  internal func syncThemeForTraitChange(_ previousTraitCollection: UITraitCollection?) {
    guard themeMode == "system",
          previousTraitCollection?.userInterfaceStyle != traitCollection.userInterfaceStyle else {
      return
    }
    let dark = resolvedIsDark(for: "system")
    isDarkTheme = dark
    applySurfaceChromeTheme(dark: dark)
    onThemeChange?(dark)
    onThemeModeChange?("system", dark)
    setNeedsStatusBarAppearanceUpdate()
  }

  internal func buildBootPayloadJson() -> String {
    let formFactor = MobileSystemCapabilitiesBridge.currentFormFactor()
    let sizeClass = MobileSystemCapabilitiesBridge.currentSizeClassName(for: traitCollection)
    var boot: [String: Any] = [
      "hostPlatform": "ios", "formFactor": formFactor, "sizeClass": sizeClass,
      "isControlOnly": true, "appStoreBuild": AppStoreCompliance.isAppStoreBuild,
      "disableSelfUpdate": AppStoreCompliance.shouldHideSelfUpdatePrompts, "offlineDemoAvailable": true,
    ]
    for (key, value) in secureStorage.readBootCredentials() {
      boot[key] = value
    }
    guard let data = try? JSONSerialization.data(withJSONObject: boot),
          let text = String(data: data, encoding: .utf8) else {
      return "{\"hostPlatform\":\"ios\",\"formFactor\":\"\(formFactor)\"}"
    }
    return text
  }

  internal func loadBundledShimSource() -> String? {
    for name in ["bf_mobile_host_shim", "bf_tablet_host_shim"] {
      if let url = Bundle.main.url(forResource: name, withExtension: "js", subdirectory: "desktop_ui"),
         let src = try? String(contentsOf: url, encoding: .utf8) {
        return src
      }
    }
    return nil
  }
}

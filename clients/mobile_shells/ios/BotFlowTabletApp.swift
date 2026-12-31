import SwiftUI
import UIKit
import WebKit
#if DEBUG && targetEnvironment(simulator)

final class SimOrientationAppDelegate: NSObject, UIApplicationDelegate {
  static var lockedMask: UIInterfaceOrientationMask? = {
    switch ProcessInfo.processInfo.environment["BF_E2E_ORIENTATION"]?.lowercased() {
    case "landscape": return .landscapeRight
    case "portrait": return .portrait
    default: return nil
    }
  }()

  func application(
    _ application: UIApplication,
    supportedInterfaceOrientationsFor window: UIWindow?
  ) -> UIInterfaceOrientationMask {
    Self.lockedMask ?? .all
  }

  static func applyLockedOrientation(_ mode: String) {
    let mask: UIInterfaceOrientationMask
    switch mode.lowercased() {
    case "landscape": mask = .landscapeRight
    case "portrait": mask = .portrait
    default: mask = .all
    }
    lockedMask = (mask == .all) ? nil : mask
    for scene in UIApplication.shared.connectedScenes {
      guard let ws = scene as? UIWindowScene else { continue }
      for win in ws.windows {
        win.rootViewController?.setNeedsUpdateOfSupportedInterfaceOrientations()
      }
      ws.requestGeometryUpdate(.iOS(interfaceOrientations: mask)) { _ in }
    }
  }
}
#endif

/// BotFlow iPadOS Thin Native Shell entry point (pure control-only client).
/// Hosts `clients/desktop/ui/dist` offline in a single edge-to-edge WKWebView with zero local business logic.
@main
struct BotFlowTabletApp: App {
  #if DEBUG && targetEnvironment(simulator)
  @UIApplicationDelegateAdaptor(SimOrientationAppDelegate.self) private var simAppDelegate
  #endif
  @Environment(\.scenePhase) private var scenePhase
  @StateObject private var shellCoordinator = TabletShellCoordinator()

  private static let lightSurfaceBg = Color(red: 248.0 / 255.0, green: 249.0 / 255.0, blue: 250.0 / 255.0)
  private static let darkSurfaceBg = Color(red: 13.0 / 255.0, green: 13.0 / 255.0, blue: 13.0 / 255.0)

  var body: some Scene {
    WindowGroup {
      TabletWebViewContainer(coordinator: shellCoordinator)
        .background(shellCoordinator.isDarkTheme ? Self.darkSurfaceBg : Self.lightSurfaceBg)
        .ignoresSafeArea([.container, .keyboard], edges: .all)
        .preferredColorScheme(shellCoordinator.preferredColorScheme)
        .onChange(of: scenePhase) { prevPhase, nextPhase in
          if nextPhase == .background {
            shellCoordinator.notifyBackgroundSuspend()
          } else if nextPhase == .inactive {
            // B1 lifecycle.state invariant: `.inactive` (notification shade / call / app switcher)
            // MUST retain active remote desk session, keys, and audio with 0 kill.
            shellCoordinator.notifyInactive()
          } else if nextPhase == .active && prevPhase != .active {
            shellCoordinator.notifyForegroundResume(fromDidBecomeActive: true)
          }
        }
    }
  }
}

final class TabletShellCoordinator: ObservableObject {
  private static let resumeDedupWindowSec: TimeInterval = 0.35
  @Published var themeMode: String = "system"
  @Published var isDarkTheme = (UITraitCollection.current.userInterfaceStyle == .dark)
  var preferredColorScheme: ColorScheme? {
    themeMode == "dark" ? .dark : (themeMode == "light" ? .light : nil)
  }
  weak var controller: TabletWebViewController?
  private var uiObservers: [NSObjectProtocol] = []
  private var lastLifecycleState: String = "active"
  private var lastResumeUptime: TimeInterval = 0
  private var deliveredDidBecomeActiveSinceBackground: Bool = true

  init() {
    let nc = NotificationCenter.default
    uiObservers.append(nc.addObserver(forName: UIApplication.willEnterForegroundNotification, object: nil, queue: .main) { [weak self] _ in self?.notifyForegroundResume(fromDidBecomeActive: false) })
    uiObservers.append(nc.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main) { [weak self] _ in self?.notifyForegroundResume(fromDidBecomeActive: true) })
    uiObservers.append(nc.addObserver(forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: .main) { [weak self] _ in self?.notifyBackgroundSuspend() })
  }

  deinit { uiObservers.forEach { NotificationCenter.default.removeObserver($0) } }

  func notifyInactive() {
    deliveredDidBecomeActiveSinceBackground = false
    guard lastLifecycleState != "inactive" else { return }
    lastLifecycleState = "inactive"
    controller?.notifyInactive()
  }

  func releaseHardwareOnBackground() { controller?.releaseActiveHardware() }

  func notifyBackgroundSuspend() {
    deliveredDidBecomeActiveSinceBackground = false
    guard lastLifecycleState != "background" else { return }
    lastLifecycleState = "background"
    controller?.notifyBackgroundSuspend()
  }

  func notifyForegroundResume(fromDidBecomeActive: Bool = false) {
    let now = ProcessInfo.processInfo.systemUptime
    let needsPostActiveNudge = fromDidBecomeActive && !deliveredDidBecomeActiveSinceBackground
    if !needsPostActiveNudge && lastLifecycleState == "active" && (now - lastResumeUptime) < Self.resumeDedupWindowSec { return }
    lastLifecycleState = "active"
    lastResumeUptime = now
    if fromDidBecomeActive { deliveredDidBecomeActiveSinceBackground = true }
    controller?.notifyForegroundResume()
  }
}

struct TabletWebViewContainer: UIViewControllerRepresentable {
  let coordinator: TabletShellCoordinator

  func makeUIViewController(context: Context) -> TabletWebViewController {
    let vc = TabletWebViewController()
    coordinator.controller = vc
    vc.onThemeChange = { [weak coordinator] isDark in
      coordinator?.isDarkTheme = isDark
    }
    vc.onThemeModeChange = { [weak coordinator] mode, isDark in
      coordinator?.themeMode = mode
      coordinator?.isDarkTheme = isDark
    }
    return vc
  }

  func updateUIViewController(_ uiViewController: TabletWebViewController, context: Context) {}
}

extension BotFlowRootViewController {
  private static let lightStatusBarColor = UIColor(red: 1.0, green: 1.0, blue: 1.0, alpha: 1.0)

  /// Configures WKWebView transparent during initial cold boot (`BF-1011`) so the native
  /// adaptive surface (`#F8F9FA` Light / `#0D0D0D` Dark, matching `LaunchBackground`) shows
  /// with zero `#FFFFFF` blank flash, while disabling iOS 26+/27+ Liquid Glass bleed.
  internal func configureWebViewSurfaceChrome(_ wv: WKWebView) {
    let surface = resolvedSurfaceColor()
    wv.isOpaque = false
    wv.backgroundColor = .clear
    wv.underPageBackgroundColor = surface
    wv.scrollView.contentInsetAdjustmentBehavior = .never
    wv.scrollView.automaticallyAdjustsScrollIndicatorInsets = false
    wv.scrollView.bounces = false
    wv.scrollView.alwaysBounceVertical = false
    wv.scrollView.alwaysBounceHorizontal = false
    wv.scrollView.isScrollEnabled = false
    wv.scrollView.keyboardDismissMode = .none
    wv.scrollView.backgroundColor = .clear
    if #available(iOS 26.0, *) {
      wv.scrollView.topEdgeEffect.isHidden = true
      wv.scrollView.bottomEdgeEffect.isHidden = true
      wv.scrollView.leftEdgeEffect.isHidden = true
      wv.scrollView.rightEdgeEffect.isHidden = true
    }
  }

  /// Mounts an adaptive cold-boot surface backdrop (`BF-1011`, zero lonely slit) beneath
  /// `webView` and removes it cleanly in `finalizeWebViewBootChrome(_:)` on `didFinish`.
  internal func mountBootBackdropView(below wv: WKWebView) {
    bootBackdropView?.removeFromSuperview()
    let backdrop = UIView(frame: view.bounds)
    backdrop.isOpaque = true
    backdrop.isUserInteractionEnabled = false
    backdrop.backgroundColor = resolvedSurfaceColor()
    backdrop.accessibilityIdentifier = "bf_ios_boot_backdrop"
    view.insertSubview(backdrop, belowSubview: wv)
    bootBackdropView = backdrop
    layoutBootBackdropView()
  }

  internal func layoutBootBackdropView() {
    guard let backdrop = bootBackdropView else { return }
    if backdrop.frame != view.bounds {
      backdrop.frame = view.bounds
    }
  }

  internal func finalizeWebViewBootChrome(_ wv: WKWebView) {
    let surface = resolvedSurfaceColor()
    view.window?.backgroundColor = surface
    view.backgroundColor = surface
    wv.isOpaque = true
    wv.backgroundColor = surface
    wv.underPageBackgroundColor = surface
    wv.scrollView.backgroundColor = surface
    bootBackdropView?.removeFromSuperview()
    bootBackdropView = nil
    statusBarBackingView?.backgroundColor = isDarkTheme ? Self.darkSurfaceColor : Self.lightStatusBarColor
  }

  /// Mounts a non-interactive safe-area backing strip strictly BELOW `webView` (`BF-1006`) and
  /// below `bootBackdropView` (matching `#F8F9FA` until boot finalizes so Light boot has 0 seam).
  internal func mountStatusBarBackingView(below wv: WKWebView) {
    statusBarBackingView?.removeFromSuperview()
    let strip = UIView(frame: .zero)
    strip.isOpaque = true
    strip.isUserInteractionEnabled = false
    strip.backgroundColor = (bootBackdropView != nil)
      ? resolvedSurfaceColor()
      : (isDarkTheme ? Self.darkSurfaceColor : Self.lightStatusBarColor)
    strip.accessibilityIdentifier = "bf_ios_status_bar_backing"
    if let backdrop = bootBackdropView, backdrop.superview === view {
      view.insertSubview(strip, belowSubview: backdrop)
    } else {
      view.insertSubview(strip, belowSubview: wv)
    }
    statusBarBackingView = strip
    layoutStatusBarBackingView()
  }

  internal func layoutStatusBarBackingView() {
    guard let strip = statusBarBackingView else { return }
    let topInset = max(0.0, view.safeAreaInsets.top)
    let targetFrame = CGRect(x: 0.0, y: 0.0, width: view.bounds.width, height: topInset)
    if strip.frame != targetFrame {
      strip.frame = targetFrame
    }
    strip.isHidden = (topInset <= 0.0)
  }

  internal func applySurfaceChromeTheme(dark: Bool) {
    let bg = dark ? Self.darkSurfaceColor : Self.lightSurfaceColor
    view.window?.backgroundColor = bg
    view.backgroundColor = bg
    bootBackdropView?.backgroundColor = bg
    webView?.underPageBackgroundColor = bg
    if bootBackdropView == nil {
      webView?.isOpaque = true
      webView?.backgroundColor = bg
      webView?.scrollView.backgroundColor = bg
    }
    statusBarBackingView?.backgroundColor = (bootBackdropView != nil)
      ? bg
      : (dark ? Self.darkSurfaceColor : Self.lightStatusBarColor)
  }
}

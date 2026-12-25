import SwiftUI

/// BotFlow iPadOS Thin Native Shell entry point (pure control-only client).
/// Hosts `clients/desktop/ui/dist` offline in a single edge-to-edge WKWebView with zero local business logic.
@main
struct BotFlowTabletApp: App {
  @Environment(\.scenePhase) private var scenePhase
  @StateObject private var shellCoordinator = TabletShellCoordinator()

  private static let lightSurfaceBg = Color(
    red: 248.0 / 255.0,
    green: 249.0 / 255.0,
    blue: 250.0 / 255.0
  )
  private static let darkSurfaceBg = Color(
    red: 13.0 / 255.0,
    green: 13.0 / 255.0,
    blue: 13.0 / 255.0
  )

  var body: some Scene {
    WindowGroup {
      TabletWebViewContainer(coordinator: shellCoordinator)
        .background(shellCoordinator.isDarkTheme ? Self.darkSurfaceBg : Self.lightSurfaceBg)
        .ignoresSafeArea()
        .preferredColorScheme(shellCoordinator.isDarkTheme ? .dark : .light)
        .onChange(of: scenePhase) { prevPhase, nextPhase in
          if nextPhase == .background {
            shellCoordinator.notifyBackgroundSuspend()
          } else if nextPhase == .inactive {
            shellCoordinator.releaseHardwareOnBackground()
          } else if nextPhase == .active && prevPhase != .active {
            shellCoordinator.notifyForegroundResume()
          }
        }
    }
  }
}

final class TabletShellCoordinator: ObservableObject {
  @Published var isDarkTheme = false
  weak var controller: TabletWebViewController?

  func releaseHardwareOnBackground() {
    controller?.releaseActiveHardware()
  }

  func notifyBackgroundSuspend() {
    controller?.notifyBackgroundSuspend()
  }

  func notifyForegroundResume() {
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
    return vc
  }

  func updateUIViewController(_ uiViewController: TabletWebViewController, context: Context) {}
}

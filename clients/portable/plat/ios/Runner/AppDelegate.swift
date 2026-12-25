import Flutter
import UIKit

/// BotFlow iOS / iPadOS Runner entry delegate.
/// Pure portable controller (`role_tier = 1`): registers only the 5 native bridge
/// channels and supports iPadOS multi-window / Split View scenes via FlutterSceneDelegate.
@main
@objc class AppDelegate: FlutterAppDelegate, FlutterImplicitEngineDelegate {
  override func application(
    _ application: UIApplication,
    didFinishLaunchingWithOptions launchOptions: [UIApplication.LaunchOptionsKey: Any]?
  ) -> Bool {
    return super.application(application, didFinishLaunchingWithOptions: launchOptions)
  }

  override func applicationWillTerminate(_ application: UIApplication) {
    BfAudioRecordBridge.shutdownShared()
    super.applicationWillTerminate(application)
  }

  func didInitializeImplicitFlutterEngine(_ engineBridge: FlutterImplicitEngineBridge) {
    let registry = engineBridge.pluginRegistry
    GeneratedPluginRegistrant.register(with: registry)
    registerBotFlowNativePlugins(with: registry)
  }

  private func registerBotFlowNativePlugins(with registry: FlutterPluginRegistry) {
    if let qrRegistrar = registry.registrar(forPlugin: "QrScannerPlugin") {
      QrScannerPlugin.register(with: qrRegistrar)
    }
    if let h264Registrar = registry.registrar(forPlugin: "H264DecoderPlugin") {
      H264DecoderPlugin.register(with: h264Registrar)
    }
    if let lifecycleRegistrar = registry.registrar(forPlugin: "LifecyclePrivacyPlugin") {
      LifecyclePrivacyPlugin.register(with: lifecycleRegistrar)
    }
    if let secureRegistrar = registry.registrar(forPlugin: "SecureStoragePlugin") {
      SecureStoragePlugin.register(with: secureRegistrar)
    }
    if let networkRegistrar = registry.registrar(forPlugin: "NetworkTypePlugin") {
      NetworkTypePlugin.register(with: networkRegistrar)
    }
    if let externalUrlRegistrar = registry.registrar(forPlugin: "BfExternalUrlPlugin") {
      BfExternalUrlPlugin.register(with: externalUrlRegistrar)
    }
    if let audioRegistrar = registry.registrar(forPlugin: "BfAudioRecordBridge") {
      BfAudioRecordBridge.register(with: audioRegistrar)
    }
    if let fileShareRegistrar = registry.registrar(forPlugin: "BfFileShareBridge") {
      BfFileShareBridge.register(with: fileShareRegistrar)
    }
  }
}

/// Independent MethodChannel (`botflow/external_url`) opening http/https URLs in Safari.
final class BfExternalUrlPlugin: NSObject, FlutterPlugin {
  static let channelName = "botflow/external_url"

  static func register(with registrar: FlutterPluginRegistrar) {
    let channel = FlutterMethodChannel(
      name: channelName,
      binaryMessenger: registrar.messenger()
    )
    let instance = BfExternalUrlPlugin()
    registrar.addMethodCallDelegate(instance, channel: channel)
  }

  func handle(_ call: FlutterMethodCall, result: @escaping FlutterResult) {
    guard call.method == "openUrl" else {
      result(FlutterMethodNotImplemented)
      return
    }
    let args = call.arguments as? [String: Any] ?? [:]
    let rawUrl = (args["url"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
    guard let url = URL(string: rawUrl),
          let scheme = url.scheme?.lowercased(),
          (scheme == "http" || scheme == "https"),
          let host = url.host,
          !host.isEmpty else {
      result(false)
      return
    }
    DispatchQueue.main.async {
      UIApplication.shared.open(url, options: [:]) { opened in
        result(opened)
      }
    }
  }
}

/// UISceneDelegate supporting iPadOS Split View, Slide Over, and multiple windows.
@objc final class SceneDelegate: FlutterSceneDelegate {}

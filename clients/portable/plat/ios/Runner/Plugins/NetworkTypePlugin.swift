import Flutter
import Foundation
import Network

/// Native network transport monitor plugin for channel `botflow.native/network_type`.
/// Uses Apple `NWPathMonitor` to classify active transport as:
/// `"wifi"`, `"cellular"`, `"ethernet"`, or `"none"`.
final class NetworkTypePlugin: NSObject, FlutterPlugin {
  static let channelName = "botflow.native/network_type"

  private let monitor: NWPathMonitor
  private let monitorQueue = DispatchQueue(label: "com.botflow.portable.network_type")
  private let stateLock = NSLock()
  private let initialReadySemaphore = DispatchSemaphore(value: 0)

  private var currentType: String = "none"
  private var hasInitialUpdate: Bool = false

  override init() {
    self.monitor = NWPathMonitor()
    super.init()
    monitor.pathUpdateHandler = { [weak self] path in
      guard let self = self else { return }
      let classified = Self.classify(path: path)
      var shouldSignal = false
      self.stateLock.lock()
      self.currentType = classified
      if !self.hasInitialUpdate {
        self.hasInitialUpdate = true
        shouldSignal = true
      }
      self.stateLock.unlock()
      if shouldSignal {
        self.initialReadySemaphore.signal()
      }
    }
    monitor.start(queue: monitorQueue)
  }

  deinit {
    monitor.cancel()
  }

  static func register(with registrar: FlutterPluginRegistrar) {
    let channel = FlutterMethodChannel(
      name: channelName,
      binaryMessenger: registrar.messenger()
    )
    let instance = NetworkTypePlugin()
    registrar.addMethodCallDelegate(instance, channel: channel)
  }

  func handle(_ call: FlutterMethodCall, result: @escaping FlutterResult) {
    switch call.method {
    case "getNetworkType":
      DispatchQueue.global(qos: .userInitiated).async { [weak self] in
        guard let self = self else {
          DispatchQueue.main.async { result("none") }
          return
        }
        let type = self.resolveCurrentType()
        DispatchQueue.main.async {
          result(type)
        }
      }
    default:
      result(FlutterMethodNotImplemented)
    }
  }

  private func resolveCurrentType() -> String {
    stateLock.lock()
    let ready = hasInitialUpdate
    let cached = currentType
    stateLock.unlock()

    if ready {
      return cached
    }

    let waitResult = initialReadySemaphore.wait(timeout: .now() + .milliseconds(150))
    stateLock.lock()
    let isReadyNow = hasInitialUpdate
    let updated = isReadyNow ? currentType : Self.classify(path: monitor.currentPath)
    stateLock.unlock()
    if waitResult == .success && isReadyNow {
      // Relay signal so any concurrent initial waiters wake immediately.
      initialReadySemaphore.signal()
    }
    return updated
  }

  private static func classify(path: NWPath) -> String {
    guard path.status == .satisfied else {
      return "none"
    }
    if path.usesInterfaceType(.wifi) {
      return "wifi"
    }
    if path.usesInterfaceType(.wiredEthernet) {
      return "ethernet"
    }
    if path.usesInterfaceType(.cellular) {
      return "cellular"
    }
    return "wifi"
  }
}

import Flutter
import Foundation
import UIKit

/// Native lifecycle plugin for channels (`BF-667`: privacy blur curtain removed):
/// - MethodChannel: `botflow.native/lifecycle_privacy`
/// - EventChannel:  `botflow.native/lifecycle_privacy/events`
///
/// Policy:
/// - `willResignActive` (`UIScene.willDeactivateNotification`): emits `"inactive"`
///   WITHOUT disconnecting sockets or applying blur curtain.
/// - `didEnterBackground` (`UIScene.didEnterBackgroundNotification`): acquires a
///   short `< 200ms` `UIApplication.shared.beginBackgroundTask` grace window,
///   stops active mic capture, and emits `"paused"` so Dart sends `< 100ms` `0x04 MEDIA_KILL`.
/// - `didBecomeActive` (`UIScene.didActivateNotification`): emits `"resumed"`.
final class LifecyclePrivacyPlugin: NSObject, FlutterPlugin, FlutterStreamHandler {
  static let methodChannelName = "botflow.native/lifecycle_privacy"
  static let eventChannelName = "botflow.native/lifecycle_privacy/events"
  private static let maxGraceWindowMs: Int = 200

  private var eventSink: FlutterEventSink?
  private var nextTaskId: Int = 1
  private var bgTasks: [Int: UIBackgroundTaskIdentifier] = [:]
  private var bgGraceTimers: [Int: DispatchWorkItem] = [:]
  private var autoBackgroundTaskId: Int?
  private var lastEmittedState: String?

  static func register(with registrar: FlutterPluginRegistrar) {
    let methodChannel = FlutterMethodChannel(
      name: methodChannelName,
      binaryMessenger: registrar.messenger()
    )
    let eventChannel = FlutterEventChannel(
      name: eventChannelName,
      binaryMessenger: registrar.messenger()
    )
    let instance = LifecyclePrivacyPlugin()
    registrar.addMethodCallDelegate(instance, channel: methodChannel)
    eventChannel.setStreamHandler(instance)
    instance.registerSceneLifecycleObservers()
  }

  deinit {
    NotificationCenter.default.removeObserver(self)
    endAllBackgroundTasks()
  }

  // MARK: - FlutterPlugin

  func handle(_ call: FlutterMethodCall, result: @escaping FlutterResult) {
    switch call.method {
    case "requestBgGrace":
      let args = call.arguments as? [String: Any]
      let requestedMs = (args?["maxMs"] as? NSNumber)?.intValue ?? Self.maxGraceWindowMs
      let clampedMs = max(20, min(requestedMs, Self.maxGraceWindowMs))
      let reason = (args?["reason"] as? String) ?? "bf_media_kill"
      DispatchQueue.main.async { [weak self] in
        guard let self = self else {
          result(nil)
          return
        }
        let taskId = self.beginGraceTask(reason: reason, maxMs: clampedMs)
        result(["requestId": taskId, "taskId": taskId])
      }

    case "endBgGrace":
      let args = call.arguments as? [String: Any]
      let taskId = (args?["taskId"] as? NSNumber)?.intValue
        ?? (args?["requestId"] as? NSNumber)?.intValue
      DispatchQueue.main.async { [weak self] in
        guard let self = self else {
          result(nil)
          return
        }
        if let tid = taskId {
          self.endGraceTask(id: tid)
        }
        if let autoId = self.autoBackgroundTaskId {
          self.autoBackgroundTaskId = nil
          self.endGraceTask(id: autoId)
        }
        result(nil)
      }

    default:
      result(FlutterMethodNotImplemented)
    }
  }

  // MARK: - FlutterStreamHandler

  func onListen(withArguments arguments: Any?, eventSink events: @escaping FlutterEventSink) -> FlutterError? {
    self.eventSink = events
    return nil
  }

  func onCancel(withArguments arguments: Any?) -> FlutterError? {
    self.eventSink = nil
    return nil
  }

  // MARK: - UIScene / UIApplication Lifecycle

  private func registerSceneLifecycleObservers() {
    let center = NotificationCenter.default
    center.addObserver(
      self,
      selector: #selector(handleWillResignActive),
      name: UIScene.willDeactivateNotification,
      object: nil
    )
    center.addObserver(
      self,
      selector: #selector(handleDidEnterBackground),
      name: UIScene.didEnterBackgroundNotification,
      object: nil
    )
    center.addObserver(
      self,
      selector: #selector(handleDidBecomeActive),
      name: UIScene.didActivateNotification,
      object: nil
    )
  }

  @objc private func handleWillResignActive(_ notification: Notification) {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      self.emitStateIfChanged("inactive")
    }
  }

  @objc private func handleDidEnterBackground(_ notification: Notification) {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      // Reserve < 200ms background execution grace so Dart finishes < 100ms 0x04 MEDIA_KILL.
      if self.autoBackgroundTaskId == nil {
        self.autoBackgroundTaskId = self.beginGraceTask(
          reason: "bf_media_kill_bg",
          maxMs: Self.maxGraceWindowMs
        )
      }
      BfAudioRecordBridge.shutdownShared()
      self.emitStateIfChanged("paused")
    }
  }

  @objc private func handleDidBecomeActive(_ notification: Notification) {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      if let autoId = self.autoBackgroundTaskId {
        self.autoBackgroundTaskId = nil
        self.endGraceTask(id: autoId)
      }
      self.emitStateIfChanged("resumed")
    }
  }

  private func emitStateIfChanged(_ state: String) {
    guard lastEmittedState != state else { return }
    lastEmittedState = state
    eventSink?(state)
  }

  // MARK: - Background Grace Window (< 200ms)

  private func beginGraceTask(reason: String, maxMs: Int) -> Int {
    let id = nextTaskId
    nextTaskId += 1

    var bgId: UIBackgroundTaskIdentifier = .invalid
    bgId = UIApplication.shared.beginBackgroundTask(withName: reason) { [weak self] in
      DispatchQueue.main.async {
        self?.endGraceTask(id: id)
      }
    }
    bgTasks[id] = bgId

    let timeoutItem = DispatchWorkItem { [weak self] in
      self?.endGraceTask(id: id)
    }
    bgGraceTimers[id] = timeoutItem
    DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(maxMs), execute: timeoutItem)
    return id
  }

  private func endGraceTask(id: Int) {
    bgGraceTimers.removeValue(forKey: id)?.cancel()
    guard let bgId = bgTasks.removeValue(forKey: id) else { return }
    if bgId != .invalid {
      UIApplication.shared.endBackgroundTask(bgId)
    }
  }

  private func endAllBackgroundTasks() {
    let keys = Array(bgTasks.keys)
    for key in keys {
      endGraceTask(id: key)
    }
  }
}

import Foundation

/// Active audio pipeline owner coordinated across BotFlow's single serial audio lifecycle queue.
enum MobileAudioOwner: String {
  case idle = "idle"
  case asrMic = "asr_mic"
  case afarDuplex = "afar_duplex"
}

/// Single shared serial `com.botflow.audio.lifecycle` arbitrator guaranteeing that
/// `TabletMicBridge` (16 kHz ASR capture) and `AfarStreamAudioCoordinator` (48 kHz Afar
/// downlink / VPIO full-duplex uplink) NEVER contend on `AVAudioSession` simultaneously.
final class MobileAudioLifecycleArbitrator {
  static let queueLabel = "com.botflow.audio.lifecycle"
  static let shared = MobileAudioLifecycleArbitrator()

  /// Single serial queue shared by `TabletMicBridge` and `AfarStreamAudioCoordinator`.
  let queue = DispatchQueue(label: MobileAudioLifecycleArbitrator.queueLabel, qos: .userInitiated)
  private let queueKey = DispatchSpecificKey<UInt8>()

  // State accessed strictly on `queue`.
  private var activeOwner: MobileAudioOwner = .idle
  private var yieldHandlers: [MobileAudioOwner: (_ reason: String) -> Void] = [:]
  private var handoffCount: Int = 0
  private var collisionCount: Int = 0
  private var lastTransitionReason: String = "init"

  private init() {
    queue.setSpecific(key: queueKey, value: 1)
  }

  var isOnLifecycleQueue: Bool {
    DispatchQueue.getSpecific(key: queueKey) == 1
  }

  /// Registers a synchronous yield callback invoked on `com.botflow.audio.lifecycle` whenever
  /// another pipeline claims exclusive `AVAudioSession` ownership.
  func registerYieldHandler(
    for owner: MobileAudioOwner,
    handler: @escaping (_ reason: String) -> Void
  ) {
    let work: () -> Void = { [weak self] in
      self?.yieldHandlers[owner] = handler
    }
    if isOnLifecycleQueue { work() } else { queue.async(execute: work) }
  }

  /// Claims exclusive audio lifecycle ownership on `com.botflow.audio.lifecycle`.
  /// If a different owner is currently active, yields it synchronously BEFORE returning so
  /// `AVAudioSession` configuration and AudioUnit teardown/startup are strictly serialized.
  func claimOwnerOnQueue(_ nextOwner: MobileAudioOwner, reason: String) {
    precondition(isOnLifecycleQueue, "claimOwnerOnQueue must execute on \(Self.queueLabel)")
    if activeOwner != .idle && activeOwner != nextOwner {
      let previous = activeOwner
      if let yieldPrevious = yieldHandlers[previous] {
        yieldPrevious("preempted_by_\(nextOwner.rawValue):\(reason)")
        handoffCount += 1
      } else {
        collisionCount += 1
      }
    }
    activeOwner = nextOwner
    lastTransitionReason = "\(nextOwner.rawValue):\(reason)"
  }

  /// Releases ownership when a pipeline stops cleanly (no-op if another owner already took over).
  func releaseOwnerOnQueue(_ owner: MobileAudioOwner, reason: String) {
    precondition(isOnLifecycleQueue, "releaseOwnerOnQueue must execute on \(Self.queueLabel)")
    guard activeOwner == owner else { return }
    activeOwner = .idle
    lastTransitionReason = "released_\(owner.rawValue):\(reason)"
  }

  /// Non-blocking snapshot for diagnostics and real-hardware verification.
  func snapshot(completion: @escaping ([String: Any]) -> Void) {
    let build: () -> [String: Any] = { [weak self] in
      guard let self = self else {
        return ["queueLabel": Self.queueLabel, "activeOwner": MobileAudioOwner.idle.rawValue]
      }
      return [
        "queueLabel": Self.queueLabel,
        "activeOwner": self.activeOwner.rawValue,
        "handoffCount": self.handoffCount,
        "collisionCount": self.collisionCount,
        "lastTransitionReason": self.lastTransitionReason,
        "registeredOwners": self.yieldHandlers.keys.map { $0.rawValue }.sorted(),
      ]
    }
    if isOnLifecycleQueue {
      let snap = build()
      DispatchQueue.main.async { completion(snap) }
    } else {
      queue.async {
        let snap = build()
        DispatchQueue.main.async { completion(snap) }
      }
    }
  }
}

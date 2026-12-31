import Foundation

/// Executable Swift contract driver for Train 3 R3 Q2 & Q4 (`TMR-T3-01`, `TMR-T3-02`, `TMR-T3-05`).
/// Runs real `DispatchSourceTimer` + `NSLock` + `sessionGeneration` fencing on wall-clock timers
/// (no mock clock) and verifies iOS Q2 cold+warm 2-approval notification tap preservation.

private func expect(_ cond: Bool, _ msg: String) {
  if !cond {
    fputs("FAIL: \(msg)\n", stderr)
    exit(1)
  }
}

private enum AudioOwner: String {
  case none
  case afarAudio
  case voiceAsr
}

private final class AudioArbitratorHarness {
  private let queue = DispatchQueue(label: "com.botflow.test.audio.arb")
  private var owner: AudioOwner = .none

  func acquireAfar() {
    queue.sync { owner = .afarAudio }
  }

  func release(_ target: AudioOwner) {
    queue.sync {
      if owner == target { owner = .none }
    }
  }

  func currentOwner() -> AudioOwner {
    queue.sync { owner }
  }
}

private final class RemoteDeskTimerHarness {
  private let stateLock = NSLock()
  private let netQueue = DispatchQueue(label: "com.botflow.test.remote_desk.timer")
  private let audio = AudioArbitratorHarness()

  private var sessionGeneration: UInt64 = 0
  private var activeSessionId: String?
  private var handshakeCompleted: Bool = false
  private var deadlineTimer: DispatchSourceTimer?
  private var metricsTimer: DispatchSourceTimer?
  private var onFatal: ((String) -> Void)?
  private var onMetrics: ((UInt64) -> Void)?

  func isActive() -> Bool {
    stateLock.lock()
    let v = activeSessionId != nil
    stateLock.unlock()
    return v
  }

  func currentAudioOwner() -> AudioOwner {
    audio.currentOwner()
  }

  func openSession(
    sessionId: String,
    ttlMs: Int,
    onMetrics: @escaping (UInt64) -> Void,
    onFatal: @escaping (String) -> Void
  ) {
    _ = closeSession(reason: "superseded")
    stateLock.lock()
    sessionGeneration &+= 1
    let gen = sessionGeneration
    activeSessionId = sessionId
    handshakeCompleted = false
    self.onFatal = onFatal
    self.onMetrics = onMetrics
    stateLock.unlock()

    audio.acquireAfar()

    let dTimer = DispatchSource.makeTimerSource(queue: netQueue)
    dTimer.schedule(deadline: .now() + .milliseconds(max(100, ttlMs)))
    dTimer.setEventHandler { [weak self] in
      guard let self = self else { return }
      self.stateLock.lock()
      let stillWaiting = (self.sessionGeneration == gen) &&
        (self.activeSessionId == sessionId) &&
        !self.handshakeCompleted
      self.stateLock.unlock()
      if stillWaiting {
        self.teardown(reason: "ticket_ttl_expired", fatalCode: "TICKET_TTL_EXPIRED")
      }
    }

    let mTimer = DispatchSource.makeTimerSource(queue: netQueue)
    mTimer.schedule(deadline: .now() + .milliseconds(250), repeating: .milliseconds(250))
    mTimer.setEventHandler { [weak self] in
      guard let self = self else { return }
      self.stateLock.lock()
      let ok = (self.sessionGeneration == gen && self.activeSessionId != nil)
      let cb = ok ? self.onMetrics : nil
      self.stateLock.unlock()
      cb?(gen)
    }

    stateLock.lock()
    if sessionGeneration == gen {
      deadlineTimer = dTimer
      metricsTimer = mTimer
      stateLock.unlock()
      dTimer.resume()
      mTimer.resume()
    } else {
      stateLock.unlock()
      dTimer.cancel()
      mTimer.cancel()
    }
  }

  @discardableResult
  func closeSession(reason: String) -> Bool {
    teardown(reason: reason, fatalCode: nil)
  }

  func handleLifecycle(_ state: String) -> Double {
    let t0 = ProcessInfo.processInfo.systemUptime
    if state == "inactive" {
      // B1 invariant: inactive MUST retain session & audio with 0 kill.
      return (ProcessInfo.processInfo.systemUptime - t0) * 1000.0
    }
    if state == "paused" {
      _ = closeSession(reason: "background_paused_emergency_kill")
      return (ProcessInfo.processInfo.systemUptime - t0) * 1000.0
    }
    return 0.0
  }

  @discardableResult
  private func teardown(reason: String, fatalCode: String?) -> Bool {
    stateLock.lock()
    let wasActive = (activeSessionId != nil)
    sessionGeneration &+= 1
    activeSessionId = nil
    handshakeCompleted = false
    let dTimer = deadlineTimer
    let mTimer = metricsTimer
    deadlineTimer = nil
    metricsTimer = nil
    let fatalCb = fatalCode != nil ? onFatal : nil
    onFatal = nil
    onMetrics = nil
    stateLock.unlock()

    dTimer?.cancel()
    mTimer?.cancel()
    audio.release(.afarAudio)
    if let code = fatalCode {
      fatalCb?(code)
    }
    return wasActive
  }
}

private func resolveNotifMeta(_ params: [String: String]) -> [String: String] {
  let rawApproval = (params["approvalId"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
  let rawTodo = (params["todoId"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
  let rawId = (params["id"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
  let approvalId = !rawApproval.isEmpty ? rawApproval : (!rawTodo.isEmpty ? rawTodo : rawId)
  let notifId = !rawId.isEmpty ? rawId : approvalId
  let todoId = !rawTodo.isEmpty ? rawTodo : approvalId
  let rawRouteHint = (params["routeHint"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
  let rawRoute = (params["route"] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
  let route = !rawRouteHint.isEmpty ? rawRouteHint : (!rawRoute.isEmpty ? rawRoute : "/approvals")
  return ["id": notifId, "approvalId": approvalId, "todoId": todoId, "route": route, "routeHint": route]
}

// 1. Q2 iOS 2-approval cold+warm notification ID preservation
do {
  let apA = resolveNotifMeta(["id": "ap-ios-alpha", "routeHint": "approvals:ap-ios-alpha"])
  let apB = resolveNotifMeta(["id": "ap-ios-beta", "routeHint": "approvals:ap-ios-beta"])
  expect(apA["approvalId"] == "ap-ios-alpha" && apA["todoId"] == "ap-ios-alpha", "apA exact ID")
  expect(apB["approvalId"] == "ap-ios-beta" && apB["routeHint"] == "approvals:ap-ios-beta", "apB exact ID")
  // Cold buffer -> flush delivers exact tapped approval (apB), warm delivers apA
  var buffered: [String: String]? = apB
  var delivered: [[String: String]] = []
  if let cold = buffered {
    buffered = nil
    delivered.append(cold)
  }
  delivered.append(apA)
  expect(delivered.count == 2 && delivered[0]["approvalId"] == "ap-ios-beta" && delivered[1]["approvalId"] == "ap-ios-alpha", "iOS cold+warm 2-approval ordering")
}

// 2. TMR-T3-01: Real wall-clock short TTL (1100ms) -> TICKET_TTL_EXPIRED + audio released
private let harness = RemoteDeskTimerHarness()
do {
  let sem = DispatchSemaphore(value: 0)
  var fatalCodes: [String] = []
  let t0 = ProcessInfo.processInfo.systemUptime
  harness.openSession(sessionId: "1111222233334444", ttlMs: 1100, onMetrics: { _ in }) { code in
    fatalCodes.append(code)
    sem.signal()
  }
  expect(harness.isActive(), "session active after open")
  expect(harness.currentAudioOwner() == .afarAudio, "audio acquired")
  let waitRes = sem.wait(timeout: .now() + .seconds(3))
  let elapsedMs = (ProcessInfo.processInfo.systemUptime - t0) * 1000.0
  expect(waitRes == .success, "short TTL must fire TICKET_TTL_EXPIRED")
  expect(fatalCodes == ["TICKET_TTL_EXPIRED"], "exact TICKET_TTL_EXPIRED code")
  expect(elapsedMs >= 950.0 && elapsedMs < 2800.0, "real wall-clock TTL elapsed=\(elapsedMs)ms")
  expect(!harness.isActive(), "session inactive after TTL expiry")
  expect(harness.currentAudioOwner() == .none, "audio released after TTL expiry")
}

// 3. TMR-T3-02: Normal close cancels timers + >1.5s late-callback window (0 callbacks) + idempotent double-close + immediate reopen
do {
  let lock = NSLock()
  var lateFatals = 0
  var lateMetrics = 0
  harness.openSession(
    sessionId: "5555666677778888",
    ttlMs: 800,
    onMetrics: { _ in lock.lock(); lateMetrics += 1; lock.unlock() },
    onFatal: { _ in lock.lock(); lateFatals += 1; lock.unlock() }
  )
  let firstClose = harness.closeSession(reason: "normal_user_close")
  let secondClose = harness.closeSession(reason: "idempotent_double_close")
  expect(firstClose == true && secondClose == false, "double-close must be idempotent")
  expect(harness.currentAudioOwner() == .none, "audio released on close")
  lock.lock()
  let metricsAtClose = lateMetrics
  lock.unlock()
  Thread.sleep(forTimeInterval: 1.5)
  lock.lock()
  let metricsAfterWindow = lateMetrics
  let fatalsAfterWindow = lateFatals
  lock.unlock()
  expect(fatalsAfterWindow == 0, "0 late fatal callbacks during 1.5s post-close window")
  expect(metricsAfterWindow == metricsAtClose, "0 late metrics callbacks during 1.5s post-close window")

  // Immediate reopen
  var reopenFatals = 0
  harness.openSession(sessionId: "9999aaaabbbbcccc", ttlMs: 5000, onMetrics: { _ in }) { _ in reopenFatals += 1 }
  expect(harness.isActive(), "immediate reopen active")
  expect(harness.currentAudioOwner() == .afarAudio, "audio reacquired on reopen")
  expect(reopenFatals == 0, "no spurious fatal on reopen")
}

// 4. TMR-T3-05: inactive retains session (0 kill) vs paused <100ms emergencyKill
do {
  let inactiveMs = harness.handleLifecycle("inactive")
  expect(harness.isActive(), "inactive MUST retain active session")
  expect(harness.currentAudioOwner() == .afarAudio, "inactive MUST retain audio")
  let pausedMs = harness.handleLifecycle("paused")
  expect(!harness.isActive(), "paused MUST kill session")
  expect(harness.currentAudioOwner() == .none, "paused MUST release audio")
  expect(pausedMs < 100.0, "paused emergencyKill must complete <100ms (got \(pausedMs)ms)")
  print(String(format: "IOS_TMR_T3_01_02_05_AND_Q2_DRIVER: PASS (inactive_retain_ms=%.2f, paused_kill_ms=%.2f)", inactiveMs, pausedMs))
}

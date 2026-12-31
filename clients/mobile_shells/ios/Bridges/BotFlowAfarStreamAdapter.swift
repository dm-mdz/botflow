import Foundation
import UIKit

/// Input ownership mode aligned with `RemoteInputMode`.
enum MobileRemoteInputMode: String {
  case humanExclusive = "human_exclusive"
  case sharedYield = "shared_yield"
  case viewOnly = "view_only"

  static func parse(_ raw: String?) -> MobileRemoteInputMode? {
    guard let s = raw?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() else { return nil }
    return MobileRemoteInputMode(rawValue: s)
  }
}

/// Validated, secret-free ticket metadata parsed from `NativeRemoteDeskTicket`.
/// `masterKeyB64` is NEVER stored on this struct and NEVER logged.
struct MobileRemoteDeskTicketMeta {
  let sessionId: String
  let protocolName: String
  let ticketExpiresAtMs: Int64
  let hostAddrs: [String]
  let videoPort: UInt16
  let inputPort: UInt16
  let audioPort: UInt16
  let width: Int
  let height: Int
  let fps: Int
  let audioDown: Bool
  let audioUp: Bool
  let audioUpAvailable: Bool
  let inputMode: MobileRemoteInputMode
  let viewProfile: String
  let clipboardSync: Bool
  let skipClipboardSync: Bool
  let relaySubtype: UInt8
  let isMacHost: Bool
  let hostLabel: String
  let axTrusted: Bool?
  let screenCaptureAllowed: Bool?
  let permHint: String?
}

enum MobileRemoteDeskError: Error, Equatable {
  case missingTicket
  case unsupportedProtocol(String)
  case invalidSessionId
  case replayedSessionId
  case ticketExpired
  case missingMasterKey
  case invalidMasterKey
  case invalidHostAddrs
  case invalidPorts
  case invalidDimensions
  case invalidInputMode
  case noActiveSession

  var code: String {
    switch self {
    case .missingTicket: return "REMOTE_DESK_MISSING_TICKET"
    case .unsupportedProtocol: return "REMOTE_DESK_PROTOCOL_UNSUPPORTED"
    case .invalidSessionId: return "REMOTE_DESK_INVALID_SESSION_ID"
    case .replayedSessionId: return "REMOTE_DESK_SESSION_REPLAYED"
    case .ticketExpired: return "REMOTE_DESK_TICKET_EXPIRED"
    case .missingMasterKey: return "REMOTE_DESK_MISSING_KEY"
    case .invalidMasterKey: return "REMOTE_DESK_INVALID_KEY"
    case .invalidHostAddrs: return "REMOTE_DESK_NO_HOST_ADDRS"
    case .invalidPorts: return "REMOTE_DESK_INVALID_PORTS"
    case .invalidDimensions: return "REMOTE_DESK_INVALID_DIMENSIONS"
    case .invalidInputMode: return "REMOTE_DESK_INVALID_INPUT_MODE"
    case .noActiveSession: return "REMOTE_DESK_NO_ACTIVE_SESSION"
    }
  }
}

/// Thin BotFlow adapter bridging `643x` `NativeRemoteDeskTicket` directly into verbatim
/// `Afar_C/ipad/ios` `AFStreamViewController` (presented modally `.fullScreen`),
/// with single-use `sessionId`, 60s TTL, Vault clipboard guard, and serial audio arbitration.
final class BotFlowAfarStreamAdapter {
  static let protocolName = "af_direct_proto_v6"
  static let ticketMaxTtlMs: Int64 = 60_000
  static let relaySubtypeAfar: UInt8 = 0x21
  static let displaySettingsEventName = "bf-remote-desk-display-set"
  static let audioSettingsEventName = "bf-remote-desk-audio-set"

  static func displaySettingsEventDetail(maxWidth: Int, maxHeight: Int, fps: Int) -> [String: Any] {
    ["maxWidth": maxWidth, "maxHeight": maxHeight, "fps": fps, "source": "native_hud"]
  }

  static func axPermissionWarningText(meta: MobileRemoteDeskTicketMeta, useChineseUI: Bool) -> String? {
    guard meta.axTrusted == false else { return nil }
    if let hint = meta.permHint, !hint.isEmpty { return hint }
    return useChineseUI
      ? "Mac 未授予辅助功能权限，无法操作，请在系统设置中允许 BotFlow"
      : "Mac Accessibility permission not granted — allow BotFlow in System Settings to control"
  }

  private weak var rootController: BotFlowRootViewController?
  private let stateLock = NSLock()
  private var activeVC: AFStreamViewController?
  private var activeMeta: MobileRemoteDeskTicketMeta?
  private var activeInputMode: MobileRemoteInputMode = .humanExclusive
  private var activeSkipClipboardSync = false
  private var activeClipboardSync = false
  private var activeAudioDown = false
  private var activeAudioUp = false
  private var usedSessionIds: [String] = []
  private var usedSessionIdSet: Set<String> = []
  private var hasActiveAudioClaim = false

  var isSessionActive: Bool {
    stateLock.lock()
    defer { stateLock.unlock() }
    return activeVC != nil && !(activeVC?.closed ?? true)
  }

  init(rootController: BotFlowRootViewController?) {
    self.rootController = rootController
    MobileAudioLifecycleArbitrator.shared.registerYieldHandler(for: .afarDuplex) { [weak self] _ in
      guard let self = self else { return }
      self.stateLock.lock()
      let vc = self.activeVC
      self.hasActiveAudioClaim = false
      self.stateLock.unlock()
      if let vc = vc, !vc.closed {
        DispatchQueue.main.async { vc.applyRemoteAudioDown(false, micUp: false) }
      }
    }
  }

  deinit {
    closeActiveSession(reason: "adapter_deinit")
  }

  // MARK: - Pure Validation & AFStreamSessionConfig Construction (Unit-Testable)

  /// Strips `:port` from IPv4 `ip:port` and `[ipv6]:port` host_addrs & deprioritizes loopback.
  static func normalizeBareHostAddrs(_ raw: [String]) -> [String] {
    var seen = Set<String>()
    var nonLoop: [String] = []
    var loop: [String] = []
    for item in raw {
      let s = item.trimmingCharacters(in: .whitespacesAndNewlines)
      guard !s.isEmpty else { continue }
      let bare: String
      if s.hasPrefix("["), let end = s.firstIndex(of: "]") {
        bare = String(s[s.index(after: s.startIndex)..<end])
      } else if s.filter({ $0 == ":" }).count == 1, let colon = s.firstIndex(of: ":") {
        bare = String(s[..<colon])
      } else {
        bare = s
      }
      guard !bare.isEmpty, seen.insert(bare).inserted else { continue }
      let lower = bare.lowercased()
      if lower == "::1" || lower == "localhost" || lower.hasPrefix("127.") { loop.append(bare) } else { nonLoop.append(bare) }
    }
    return nonLoop.isEmpty ? loop : nonLoop
  }

  static func isValidSessionIdHex(_ hex: String) -> Bool {
    guard hex.count == 16 else { return false }
    return hex.unicodeScalars.allSatisfy {
      ($0.value >= 48 && $0.value <= 57) || ($0.value >= 97 && $0.value <= 102)
    }
  }

  static func buildSessionConfig(
    ticketDict: [String: Any],
    nowMs: Int64 = Int64(Date().timeIntervalSince1970 * 1000.0),
    usedSessionIds: Set<String> = [],
    useChineseUI: Bool = (Locale.preferredLanguages.first?.lowercased().hasPrefix("zh") == true)
  ) throws -> (meta: MobileRemoteDeskTicketMeta, config: AFStreamSessionConfig, effectiveTtlMs: Int64) {
    let proto = (ticketDict["protocol"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    guard proto == protocolName else { throw MobileRemoteDeskError.unsupportedProtocol(proto) }
    let sid = (ticketDict["sessionId"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    guard isValidSessionIdHex(sid) else { throw MobileRemoteDeskError.invalidSessionId }
    guard !usedSessionIds.contains(sid) else { throw MobileRemoteDeskError.replayedSessionId }
    let expiresAtMs = (ticketDict["ticketExpiresAtMs"] as? NSNumber)?.int64Value
      ?? (ticketDict["ticket_expires_at_ms"] as? NSNumber)?.int64Value ?? 0
    let explicitTtlNum = (ticketDict["ticketTtlMs"] as? NSNumber) ?? (ticketDict["ticket_ttl_ms"] as? NSNumber)
    let effectiveTtlMs: Int64
    if let explicitTtl = explicitTtlNum?.int64Value {
      guard explicitTtl > 0 && explicitTtl <= 300_000 else { throw MobileRemoteDeskError.ticketExpired }
      effectiveTtlMs = min(explicitTtl, ticketMaxTtlMs)
    } else {
      let remainingMs = expiresAtMs - nowMs
      guard remainingMs > 0 else { throw MobileRemoteDeskError.ticketExpired }
      effectiveTtlMs = min(remainingMs, ticketMaxTtlMs)
    }
    guard let rawKeyB64 = ticketDict["masterKeyB64"] as? String else { throw MobileRemoteDeskError.missingMasterKey }
    let trimmedKey = rawKeyB64.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !trimmedKey.isEmpty else { throw MobileRemoteDeskError.missingMasterKey }
    guard let decodedKey = Data(base64Encoded: trimmedKey), decodedKey.count == 32 else {
      throw MobileRemoteDeskError.invalidMasterKey
    }
    let rawAddrs = normalizeBareHostAddrs(ticketDict["hostAddrs"] as? [String] ?? [])
    guard let primaryHost = rawAddrs.first else { throw MobileRemoteDeskError.invalidHostAddrs }
    let vPortInt = (ticketDict["videoPort"] as? NSNumber)?.intValue ?? 0
    let iPortInt = (ticketDict["inputPort"] as? NSNumber)?.intValue ?? 0
    let aPortInt = (ticketDict["audioPort"] as? NSNumber)?.intValue ?? 0
    guard (1...65535).contains(vPortInt), (1...65535).contains(iPortInt), (0...65535).contains(aPortInt) else {
      throw MobileRemoteDeskError.invalidPorts
    }
    let width = (ticketDict["width"] as? NSNumber)?.intValue ?? 0
    let height = (ticketDict["height"] as? NSNumber)?.intValue ?? 0
    let fps = (ticketDict["fps"] as? NSNumber)?.intValue ?? 0
    guard width >= 320 && width <= 7680 && height >= 240 && height <= 4320 && fps >= 1 && fps <= 240 else {
      throw MobileRemoteDeskError.invalidDimensions
    }
    let caps = ticketDict["capabilities"] as? [String: Any]
    let inputMode = MobileRemoteInputMode.parse(ticketDict["inputMode"] as? String ?? ticketDict["input_mode"] as? String) ?? .humanExclusive
    let audioDown = (ticketDict["audioDown"] as? Bool) ?? (ticketDict["audio_down"] as? Bool) ?? true
    let audioUp = (ticketDict["audioUp"] as? Bool) ?? (ticketDict["audio_up"] as? Bool) ?? false
    let viewProfile = ((ticketDict["viewProfile"] as? String ?? ticketDict["view_profile"] as? String ?? "full").lowercased() == "mini") ? "mini" : "full"
    let skipClip = (ticketDict["skipClipboardSync"] as? Bool) ?? (ticketDict["skip_clipboard_sync"] as? Bool) ?? false
    let clipSync = !skipClip && ((ticketDict["clipboardSync"] as? Bool) ?? (ticketDict["clipboard_sync"] as? Bool) ?? false)
    let relaySub = UInt8(clamping: (ticketDict["relaySubtype"] as? NSNumber)?.intValue ?? Int(relaySubtypeAfar))
    let hostOs = (
      ticketDict["hostOs"] as? String
      ?? ticketDict["host_os"] as? String
      ?? caps?["host_os"] as? String
      ?? ""
    ).trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    let isMacHost = hostOs.isEmpty ? true : (hostOs.contains("mac") || hostOs.contains("darwin"))
    let hostLabel = (
      ticketDict["hostName"] as? String
      ?? ticketDict["host_name"] as? String
      ?? ticketDict["deviceName"] as? String
      ?? ticketDict["device_name"] as? String
      ?? ticketDict["hostLabel"] as? String
      ?? primaryHost
    )
    let rawLang = (ticketDict["lang"] as? String ?? ticketDict["locale"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    let resolvedZh: Bool = {
      if let b = ticketDict["useChineseUI"] as? Bool { return b }
      if let b = ticketDict["use_zh"] as? Bool { return b }
      if !rawLang.isEmpty { return rawLang.hasPrefix("zh") }
      return useChineseUI
    }()
    let rawAudioUpAvail = (ticketDict["audioUpAvailable"] as? Bool)
      ?? (ticketDict["audio_up_available"] as? Bool)
      ?? (caps?["audio_up_available"] as? Bool)
    let audioUpAvailable = (aPortInt > 0) && (rawAudioUpAvail ?? (audioUp || isMacHost))
    let supportsVirtualDisplay = (ticketDict["supportsVirtualDisplay"] as? Bool)
      ?? (ticketDict["supports_virtual_display"] as? Bool)
      ?? (caps?["virtual_display"] as? Bool)
      ?? true
    // BF-1121 P0-1: nativeTouch defaults FALSE (1:1 Afar_C AFStreamTypes.m:495 & AFBridgeDirect.m:460)
    // so iOS AFDirectFingerStateMachine handles Mac mouse click/drag/hold-right-click/2-finger scroll.
    let nativeTouch = (ticketDict["nativeTouch"] as? Bool)
      ?? (ticketDict["native_touch"] as? Bool)
      ?? (caps?["native_touch"] as? Bool)
      ?? false
    let noCursor = (ticketDict["noCursor"] as? Bool)
      ?? (ticketDict["no_cursor"] as? Bool)
      ?? true
    let axTrusted = (ticketDict["axTrusted"] as? Bool)
      ?? (ticketDict["ax_trusted"] as? Bool)
      ?? (ticketDict["perm_ax"] as? Bool)
      ?? (caps?["ax_trusted"] as? Bool)
    let screenCaptureAllowed = (ticketDict["screenCapture"] as? Bool)
      ?? (ticketDict["screen_capture"] as? Bool)
      ?? (ticketDict["perm_sc"] as? Bool)
      ?? (caps?["screen_capture"] as? Bool)
    let rawPermHint = (ticketDict["permHint"] as? String ?? ticketDict["perm_hint"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let permHint: String? = rawPermHint.isEmpty ? nil : rawPermHint

    let meta = MobileRemoteDeskTicketMeta(
      sessionId: sid, protocolName: proto, ticketExpiresAtMs: expiresAtMs, hostAddrs: rawAddrs,
      videoPort: UInt16(vPortInt), inputPort: UInt16(iPortInt), audioPort: UInt16(aPortInt),
      width: width, height: height, fps: fps, audioDown: audioDown, audioUp: audioUp,
      audioUpAvailable: audioUpAvailable, inputMode: inputMode, viewProfile: viewProfile,
      clipboardSync: clipSync, skipClipboardSync: skipClip, relaySubtype: relaySub,
      isMacHost: isMacHost, hostLabel: hostLabel, axTrusted: axTrusted,
      screenCaptureAllowed: screenCaptureAllowed, permHint: permHint
    )

    let cfg = AFStreamSessionConfig()
    cfg.macId = sid
    cfg.macName = hostLabel
    cfg.host = primaryHost
    cfg.videoPort = UInt16(vPortInt)
    cfg.inputPort = UInt16(iPortInt)
    cfg.audioPort = UInt16(aPortInt)
    cfg.audioDownAvailable = (aPortInt > 0 && audioDown)
    cfg.audioUpAvailable = audioUpAvailable
    cfg.sessionIdHex = sid
    cfg.masterKeyB64 = trimmedKey
    cfg.width = UInt16(clamping: width)
    cfg.height = UInt16(clamping: height)
    cfg.fps = UInt16(clamping: fps)
    cfg.chroma444 = (ticketDict["chroma444"] as? Bool) ?? false
    cfg.noCursor = noCursor
    cfg.useChineseUI = resolvedZh
    cfg.isMacHost = isMacHost
    cfg.supportsSidecar = false
    cfg.supportsVirtualDisplay = supportsVirtualDisplay
    cfg.nativeTouch = nativeTouch
    cfg.micEnabled = audioUp
    cfg.pairedDeviceCount = 1
    return (meta, cfg, effectiveTtlMs)
  }

  // MARK: - Modal AFStreamViewController Lifecycle

  func openSession(ticketDict: [String: Any], completion: @escaping ([String: Any]) -> Void) {
    stateLock.lock()
    let usedSnapshot = usedSessionIdSet
    stateLock.unlock()

    let built: (meta: MobileRemoteDeskTicketMeta, config: AFStreamSessionConfig, effectiveTtlMs: Int64)
    do {
      built = try Self.buildSessionConfig(ticketDict: ticketDict, usedSessionIds: usedSnapshot)
    } catch let err as MobileRemoteDeskError {
      completion(["ok": false, "error": err.code]); return
    } catch {
      completion(["ok": false, "error": "REMOTE_DESK_OPEN_FAILED"]); return
    }

    closeActiveSession(reason: "replaced_by_new_session")
    AFStreamSetPreferredChinese(built.config.useChineseUI)

    // Preempt ASR mic cleanly on the shared serial audio lifecycle queue before presenting AFStreamVC
    let wantAudio = (built.meta.audioPort > 0 && (built.meta.audioDown || built.meta.audioUp))
    if wantAudio {
      MobileAudioLifecycleArbitrator.shared.queue.sync {
        MobileAudioLifecycleArbitrator.shared.claimOwnerOnQueue(.afarDuplex, reason: "afar_session_open")
      }
    }

    stateLock.lock()
    recordUsedSessionIdLocked(built.meta.sessionId)
    activeMeta = built.meta
    activeInputMode = built.meta.inputMode
    activeSkipClipboardSync = built.meta.skipClipboardSync
    activeClipboardSync = built.meta.clipboardSync
    activeAudioDown = built.meta.audioDown
    activeAudioUp = built.meta.audioUp
    hasActiveAudioClaim = wantAudio
    stateLock.unlock()

    DispatchQueue.main.async { [weak self] in
      guard let self = self, let root = self.rootController else {
        built.config.clearSecrets()
        completion(["ok": false, "error": "REMOTE_DESK_NO_ROOT"]); return
      }
      let useZh = built.config.useChineseUI
      let vc = AFStreamViewController(config: built.config)
      built.config.clearSecrets()
      self.wireCallbacks(on: vc, meta: built.meta)
      self.stateLock.lock(); self.activeVC = vc; self.stateLock.unlock()

      let onPresented: () -> Void = {
        if built.meta.inputMode == .viewOnly { vc.setRemoteInputSuspended(true) }
        if let axWarn = Self.axPermissionWarningText(meta: built.meta, useChineseUI: useZh) {
          vc.showRemoteBannerText(axWarn, autoHideSec: 0.0)
        }
      }
      if let presented = root.presentedViewController, presented !== vc {
        presented.dismiss(animated: false) {
          root.present(vc, animated: true, completion: onPresented)
        }
      } else {
        root.present(vc, animated: true, completion: onPresented)
      }

      completion([
        "ok": true,
        "sessionId": built.meta.sessionId,
        "protocol": built.meta.protocolName,
        "connectedAddr": built.meta.hostAddrs.first ?? "",
        "inputMode": built.meta.inputMode.rawValue,
        "viewProfile": "full",
        "presentation": "fullscreen",
        "modalPresentation": true,
        "clipboardSync": built.meta.clipboardSync,
        "relaySubtype": Int(built.meta.relaySubtype),
        "supportsHardwareHevc": true,
      ])
    }
  }

  private func wireCallbacks(on vc: AFStreamViewController, meta: MobileRemoteDeskTicketMeta) {
    vc.onMetricsSample = { [weak self] fps, rttMs, audioActive in
      self?.emitJsCallback(fnName: "__bfHostRemoteDeskMetrics", payload: [
        "connectedAddr": meta.hostAddrs.first ?? "",
        "decodeFps": (fps * 10.0).rounded() / 10.0,
        "rttMs": (rttMs * 10.0).rounded() / 10.0,
        "packetLossPct": 0.0,
        "audioActive": audioActive,
      ])
    }
    vc.onApplyLayout = { [weak self] payload, done in
      let maxW = (payload["maxWidth"] as? NSNumber)?.intValue ?? 0
      let maxH = (payload["maxHeight"] as? NSNumber)?.intValue ?? 0
      let fps = (payload["fps"] as? NSNumber)?.intValue ?? meta.fps
      self?.rootController?.notifyWebViewEvent(
        name: Self.displaySettingsEventName,
        detail: Self.displaySettingsEventDetail(maxWidth: maxW, maxHeight: maxH, fps: fps)
      )
      done(payload, nil, nil)
    }
    vc.onSetMicEnabled = { [weak self] enabled in
      guard let self = self else { return }
      self.stateLock.lock()
      self.activeAudioUp = enabled
      let downSnap = self.activeAudioDown
      self.stateLock.unlock()
      self.rootController?.notifyWebViewEvent(
        name: Self.audioSettingsEventName,
        detail: [
          "audioDown": downSnap,
          "audioUp": enabled,
          "source": "native_hud",
          "sessionId": meta.sessionId,
        ]
      )
    }
    vc.onSyncClipboardPng = { [weak self] _, done in
      guard let self = self else { done(false, "closed"); return }
      self.stateLock.lock()
      let blocked = self.activeSkipClipboardSync || !self.activeClipboardSync
      self.stateLock.unlock()
      if blocked {
        done(false, "vault_clipboard_guarded")
      } else {
        done(true, nil)
      }
    }
    vc.onRequestMinimizeToHome = { [weak self, weak vc] in
      guard let self = self, let vc = vc else { return }
      vc.forceClose(with: .user, message: nil)
      _ = self
    }
    vc.onDismiss = { [weak self, weak vc] reason, message in
      guard let self = self else { return }
      let isCurrent = self.clearActiveStateIfMatching(vc)
      guard isCurrent else { return }
      let reasonStr = Self.exitReasonCode(reason)
      if reason != .user {
        self.emitJsCallback(fnName: "__bfHostRemoteDeskFatalError", payload: [
          "code": reasonStr.code,
          "message": message ?? reasonStr.defaultMessage,
          "reason": reasonStr.reason,
        ])
      }
      self.rootController?.notifyWebViewEvent(
        name: "bf-remote-desk-closed",
        detail: [
          "reason": reasonStr.reason,
          "source": "native_afar_vc",
          "sessionId": meta.sessionId,
        ]
      )
    }
  }

  func setPresentationMode(_ raw: String?) -> [String: Any] {
    stateLock.lock()
    let sid = activeMeta?.sessionId
    let vc = activeVC
    stateLock.unlock()
    guard let activeSid = sid, let streamVC = vc, !streamVC.closed else {
      return ["ok": false, "error": MobileRemoteDeskError.noActiveSession.code]
    }
    let normalized = (raw ?? "fullscreen").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    if normalized == "fullscreen" && streamVC.minimizedToHome {
      DispatchQueue.main.async { [weak self] in
        streamVC.resumeFromHomePresentation()
        if streamVC.presentingViewController == nil {
          self?.rootController?.present(streamVC, animated: true)
        }
      }
    }
    return ["ok": true, "sessionId": activeSid, "presentation": "fullscreen", "viewProfile": "full"]
  }

  func setInputMode(_ raw: String?) -> [String: Any] {
    guard let mode = MobileRemoteInputMode.parse(raw) else {
      return ["ok": false, "error": MobileRemoteDeskError.invalidInputMode.code]
    }
    stateLock.lock()
    let vc = activeVC
    activeInputMode = mode
    stateLock.unlock()
    guard let streamVC = vc, !streamVC.closed else {
      return ["ok": false, "error": MobileRemoteDeskError.noActiveSession.code]
    }
    DispatchQueue.main.async { streamVC.setRemoteInputSuspended(mode == .viewOnly) }
    return ["ok": true, "inputMode": mode.rawValue]
  }

  func setClipboardSync(enabled: Bool, skip: Bool) -> [String: Any] {
    let effective = !skip && enabled
    stateLock.lock()
    activeSkipClipboardSync = skip
    activeClipboardSync = effective
    stateLock.unlock()
    return ["ok": true, "clipboardSync": effective, "skipClipboardSync": skip]
  }

  func setAudio(down: Bool, up: Bool, completion: @escaping ([String: Any]) -> Void) {
    stateLock.lock()
    let vc = activeVC
    activeAudioDown = down
    activeAudioUp = up
    stateLock.unlock()
    MobileAudioLifecycleArbitrator.shared.queue.async { [weak self] in
      if down || up {
        MobileAudioLifecycleArbitrator.shared.claimOwnerOnQueue(.afarDuplex, reason: "afar_set_audio")
        self?.stateLock.lock(); self?.hasActiveAudioClaim = true; self?.stateLock.unlock()
      } else {
        MobileAudioLifecycleArbitrator.shared.releaseOwnerOnQueue(.afarDuplex, reason: "afar_mute_all")
        self?.stateLock.lock(); self?.hasActiveAudioClaim = false; self?.stateLock.unlock()
      }
      DispatchQueue.main.async {
        vc?.applyRemoteAudioDown(down, micUp: up)
        completion(["ok": true, "audioDown": down, "audioUp": up])
      }
    }
  }

  func sendReleaseAll() -> [String: Any] {
    stateLock.lock(); let vc = activeVC; stateLock.unlock()
    DispatchQueue.main.async { vc?.sendRemoteReleaseAll() }
    return ["ok": true, "releaseAllSent": true]
  }

  @discardableResult
  func closeActiveSession(reason: String) -> Bool {
    stateLock.lock()
    let vc = activeVC
    let wasActive = (vc != nil || activeMeta != nil)
    activeVC = nil
    activeMeta = nil
    activeAudioDown = false
    activeAudioUp = false
    let releaseAudio = hasActiveAudioClaim
    hasActiveAudioClaim = false
    stateLock.unlock()

    if releaseAudio {
      MobileAudioLifecycleArbitrator.shared.queue.async {
        MobileAudioLifecycleArbitrator.shared.releaseOwnerOnQueue(.afarDuplex, reason: reason)
      }
    }
    if let streamVC = vc, !streamVC.closed {
      streamVC.onDismiss = nil
      streamVC.forceClose(with: .user, message: nil)
    }
    return wasActive
  }

  private func clearActiveStateIfMatching(_ vc: AFStreamViewController?) -> Bool {
    stateLock.lock()
    let matches = (vc != nil && activeVC === vc)
    var releaseAudio = false
    if matches {
      activeVC = nil
      activeMeta = nil
      activeAudioDown = false
      activeAudioUp = false
      releaseAudio = hasActiveAudioClaim
      hasActiveAudioClaim = false
    }
    stateLock.unlock()
    if releaseAudio {
      MobileAudioLifecycleArbitrator.shared.queue.async {
        MobileAudioLifecycleArbitrator.shared.releaseOwnerOnQueue(.afarDuplex, reason: "afar_vc_dismissed")
      }
    }
    return matches
  }

  private func recordUsedSessionIdLocked(_ sid: String) {
    usedSessionIdSet.insert(sid)
    usedSessionIds.append(sid)
    if usedSessionIds.count > 256 {
      let evicted = usedSessionIds.removeFirst()
      usedSessionIdSet.remove(evicted)
    }
  }

  private static func exitReasonCode(_ reason: AFStreamExitReason) -> (code: String, reason: String, defaultMessage: String) {
    switch reason {
    case .user: return ("REMOTE_DESK_USER_CLOSED", "user_close", "Remote desk closed by user")
    case .authFailed: return ("REMOTE_DESK_AUTH_FAILED", "auth_failed", "Remote desk authentication failed")
    case .disconnected: return ("REMOTE_DESK_DISCONNECTED", "disconnected", "Remote desk disconnected")
    case .fallback420: return ("REMOTE_DESK_FALLBACK_420", "fallback_420", "Decoder requested 4:2:0 fallback")
    default: return ("REMOTE_DESK_ERROR", "stream_error", "Remote desk stream error")
    }
  }

  private func emitJsCallback(fnName: String, payload: [String: Any]) {
    guard JSONSerialization.isValidJSONObject(payload),
          let data = try? JSONSerialization.data(withJSONObject: payload),
          let json = String(data: data, encoding: .utf8) else { return }
    let js = "window.\(fnName) && window.\(fnName)(\(json));"
    DispatchQueue.main.async { [weak self] in
      self?.rootController?.webView?.evaluateJavaScript(js, completionHandler: nil)
    }
  }
}

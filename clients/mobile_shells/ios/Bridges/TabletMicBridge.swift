import AVFoundation
import Darwin
import Foundation

/// iOS/iPadOS native microphone bridge (`BF-827` / `EX-07`):
/// - Input-only `AVAudioEngine` (`inputNode.installTap`) + `AVAudioConverter` (`HW -> 16000Hz/1ch/Int16`)
///   replacing the VPIO Bus-0 silence render hack.
/// - `AVAudioSession`: `.playAndRecord`, mode `.spokenAudio`, `[.defaultToSpeaker, .allowBluetooth, .allowBluetoothA2DP]`.
/// - Serialized on `MobileAudioLifecycleArbitrator.shared.queue` with debounced `routeChange` retry (`<= 2`),
///   `__bfTabletNativeMicError` push via `onError`, iOS 17+ `AVAudioApplication.shared.recordPermission`,
///   and non-PII `CLI_ASR` counts/status logging only.
final class TabletMicBridge {
  static let targetSampleRate: Double = 16000
  static let preferredSampleRate: Double = 48000
  static let preferredIOBufferDurationSec: TimeInterval = 0.020
  static let frameSamples: Int = 1600 // 100ms @ 16kHz
  static let meterIntervalSec: TimeInterval = 0.052
  static let maxRouteRetries: Int = 2
  static let routeDebounceSec: TimeInterval = 0.15

  private static let desiredSessionOptions: AVAudioSession.CategoryOptions = [
    .defaultToSpeaker, .allowBluetooth, .allowBluetoothA2DP,
  ]
  private static let targetPcmFormat = AVAudioFormat(
    commonFormat: .pcmFormatInt16, sampleRate: targetSampleRate, channels: 1, interleaved: true
  )!

  private var lifecycleQueue: DispatchQueue { MobileAudioLifecycleArbitrator.shared.queue }
  private let micQueue = DispatchQueue(label: "com.botflow.tablet.mic.dsp", qos: .userInitiated)

  // Accessed strictly on `lifecycleQueue`
  private var lifecycleGen: UInt64 = 0
  private var desiredCapturing = false
  private var sessionActivated = false
  private var audioEngine: AVAudioEngine?
  private var tapInstalled = false
  private var routeRetryCount = 0
  private var routeDebounceWork: DispatchWorkItem?
  private var sessionObservers: [NSObjectProtocol] = []
  private var activeChunkHandler: (([String: Any]) -> Void)?
  private var activeErrorHandler: (([String: Any]) -> Void)?
  private lazy var nativeAsr = AppleNativeAsrCore()

  // Accessed strictly on `micQueue`
  private var audioConverter: AVAudioConverter?
  private var pcm16Buffer = [Int16]()
  private var startedAt = Date()
  private var lastMeterEmitUptime: TimeInterval = 0
  private var queueChunkHandler: (([String: Any]) -> Void)?
  private var tapCount = 0, chunkCount = 0, droppedCount = 0

  init() {
    pcm16Buffer.reserveCapacity(Self.frameSamples * 2)
    MobileAudioLifecycleArbitrator.shared.registerYieldHandler(for: .asrMic) { [weak self] _ in
      self?.yieldCaptureOnLifecycleQueue()
    }
  }

  deinit {
    cancelRouteDebounceOnQueue(); removeSessionObserversOnQueue()
    desiredCapturing = false; activeChunkHandler = nil; activeErrorHandler = nil
    teardownEngineAndDrainOnQueue(flushTail: false, syncMicQueue: false)
    deactivateSessionToPlaybackOnQueue()
  }

  static func currentRecordPermissionString() -> String {
    if #available(iOS 17.0, *) {
      switch AVAudioApplication.shared.recordPermission {
      case .granted: return "granted"
      case .denied: return "denied"
      default: return "undetermined"
      }
    }
    switch AVAudioSession.sharedInstance().recordPermission {
    case .granted: return "granted"
    case .denied: return "denied"
    default: return "undetermined"
    }
  }

  static func ensureRecordPermission(completion: @escaping (Bool) -> Void) {
    if #available(iOS 17.0, *) {
      switch AVAudioApplication.shared.recordPermission {
      case .granted: completion(true)
      case .denied: completion(false)
      case .undetermined: AVAudioApplication.requestRecordPermission { ok in DispatchQueue.main.async { completion(ok) } }
      @unknown default: completion(false)
      }
      return
    }
    let s = AVAudioSession.sharedInstance()
    switch s.recordPermission {
    case .granted: completion(true)
    case .denied: completion(false)
    case .undetermined: s.requestRecordPermission { ok in DispatchQueue.main.async { completion(ok) } }
    @unknown default: completion(false)
    }
  }

  func startCapture(
    onChunk: @escaping ([String: Any]) -> Void,
    onError: (([String: Any]) -> Void)? = nil,
    completion: @escaping (Error?) -> Void
  ) {
    lifecycleQueue.async { [weak self] in
      guard let self = self else { DispatchQueue.main.async { completion(nil) }; return }
      self.lifecycleGen &+= 1; let gen = self.lifecycleGen
      self.cancelRouteDebounceOnQueue(); self.routeRetryCount = 0
      MobileAudioLifecycleArbitrator.shared.claimOwnerOnQueue(.asrMic, reason: "mic_start")
      self.teardownEngineAndDrainOnQueue(flushTail: false)
      self.desiredCapturing = true; self.activeChunkHandler = onChunk; self.activeErrorHandler = onError
      self.registerSessionObserversOnQueue()
      do {
        try self.configureAndActivateSessionOnQueue()
        guard gen == self.lifecycleGen, self.desiredCapturing else { DispatchQueue.main.async { completion(nil) }; return }
        try self.startAudioEnginePipelineOnQueue(onChunk: onChunk, gen: gen)
        DispatchQueue.main.async { completion(nil) }
      } catch {
        self.logAsrStatus("start_err", code: "MIC_START_FAILED")
        self.emitMicErrorOnQueue(code: "MIC_START_FAILED", detail: error.localizedDescription)
        self.abortCaptureOnQueue(releaseReason: "mic_start_err")
        DispatchQueue.main.async { completion(error) }
      }
    }
  }

  /// Stops capture on `lifecycleQueue`, flushes buffered PCM tail when `flushTail == true`,
  /// restores `.playback` session, and invokes `completion` on main queue.
  func stopCapture(flushTail: Bool = false, completion: (() -> Void)? = nil) {
    lifecycleQueue.async { [weak self] in
      guard let self = self else {
        if let completion = completion { DispatchQueue.main.async { completion() } }
        return
      }
      self.lifecycleGen &+= 1; self.desiredCapturing = false
      self.cancelRouteDebounceOnQueue(); self.removeSessionObserversOnQueue()
      self.teardownEngineAndDrainOnQueue(flushTail: flushTail)
      self.activeChunkHandler = nil; self.activeErrorHandler = nil
      self.deactivateSessionToPlaybackOnQueue()
      MobileAudioLifecycleArbitrator.shared.releaseOwnerOnQueue(.asrMic, reason: "mic_stop")
      if let completion = completion { DispatchQueue.main.async { completion() } }
    }
  }

  private func abortCaptureOnQueue(releaseReason: String) {
    desiredCapturing = false; activeChunkHandler = nil; activeErrorHandler = nil
    cancelRouteDebounceOnQueue(); removeSessionObserversOnQueue()
    teardownEngineAndDrainOnQueue(flushTail: false)
    deactivateSessionToPlaybackOnQueue()
    MobileAudioLifecycleArbitrator.shared.releaseOwnerOnQueue(.asrMic, reason: releaseReason)
  }

  private func yieldCaptureOnLifecycleQueue() {
    lifecycleGen &+= 1; desiredCapturing = false
    cancelRouteDebounceOnQueue(); removeSessionObserversOnQueue()
    teardownEngineAndDrainOnQueue(flushTail: false)
    activeChunkHandler = nil; activeErrorHandler = nil; sessionActivated = false
  }

  // MARK: - AVAudioSession (.playAndRecord + .spokenAudio)

  private func configureAndActivateSessionOnQueue() throws {
    let s = AVAudioSession.sharedInstance()
    let matches = sessionActivated && s.category == .playAndRecord
      && s.mode == .spokenAudio && s.categoryOptions == Self.desiredSessionOptions
    if !matches {
      try s.setCategory(.playAndRecord, mode: .spokenAudio, options: Self.desiredSessionOptions)
      try? s.setPreferredSampleRate(Self.preferredSampleRate)
      try? s.setPreferredIOBufferDuration(Self.preferredIOBufferDurationSec)
      try s.setActive(true)
      sessionActivated = true
    }
  }

  private func deactivateSessionToPlaybackOnQueue() {
    let s = AVAudioSession.sharedInstance(), wasActive = sessionActivated
    sessionActivated = false
    if wasActive || s.category == .playAndRecord { try? s.setCategory(.playback, mode: .default, options: []) }
    if wasActive { try? s.setActive(false, options: .notifyOthersOnDeactivation) }
  }

  // MARK: - Input-Only AVAudioEngine + AVAudioConverter (HW -> 16000Hz / 1ch / Int16)

  private func startAudioEnginePipelineOnQueue(onChunk: @escaping ([String: Any]) -> Void, gen: UInt64) throws {
    let engine = AVAudioEngine(), inputNode = engine.inputNode
    let rawOutFmt = inputNode.outputFormat(forBus: 0)
    let hwFormat = (rawOutFmt.sampleRate > 0 && rawOutFmt.channelCount > 0) ? rawOutFmt : inputNode.inputFormat(forBus: 0)
    guard hwFormat.sampleRate > 0, hwFormat.channelCount > 0 else {
      throw Self.makeError(code: -10863, message: "MIC_HW_FORMAT_INVALID")
    }
    guard let converter = AVAudioConverter(from: hwFormat, to: Self.targetPcmFormat) else {
      throw Self.makeError(code: -10868, message: "MIC_CONVERTER_INIT_FAILED")
    }
    micQueue.sync {
      self.audioConverter = converter; self.pcm16Buffer.removeAll(keepingCapacity: true)
      self.startedAt = Date(); self.lastMeterEmitUptime = 0; self.queueChunkHandler = onChunk
      self.tapCount = 0; self.chunkCount = 0; self.droppedCount = 0
    }
    let tapFrames = AVAudioFrameCount(max(512, Int((hwFormat.sampleRate * 0.04).rounded())))
    inputNode.installTap(onBus: 0, bufferSize: tapFrames, format: hwFormat) { [weak self] buffer, _ in
      guard let self = self, buffer.frameLength > 0, let copy = Self.copyPcmBuffer(buffer) else { return }
      self.micQueue.async { [weak self] in self?.processCopiedInputBufferOnMicQueue(copy, gen: gen) }
    }
    tapInstalled = true; audioEngine = engine; engine.prepare()
    do { try engine.start() } catch { teardownEngineAndDrainOnQueue(flushTail: false); throw error }
    logAsrStatus("started", sr: Int(hwFormat.sampleRate), ch: Int(hwFormat.channelCount))
  }

  private func teardownEngineAndDrainOnQueue(flushTail: Bool, syncMicQueue: Bool = true) {
    if let engine = audioEngine {
      if tapInstalled { engine.inputNode.removeTap(onBus: 0); tapInstalled = false }
      engine.stop(); engine.reset(); audioEngine = nil
    } else {
      tapInstalled = false
    }
    let finalize = {
      if flushTail, let handler = self.queueChunkHandler, !self.pcm16Buffer.isEmpty {
        let tail = self.pcm16Buffer; self.pcm16Buffer.removeAll(keepingCapacity: true)
        self.emitPcmSlice(tail, handler: handler)
      }
      let taps = self.tapCount, chunks = self.chunkCount, drops = self.droppedCount
      self.pcm16Buffer.removeAll(keepingCapacity: true)
      self.audioConverter = nil; self.queueChunkHandler = nil
      if taps > 0 || chunks > 0 || drops > 0 { print("[CLI_ASR] status=stopped taps=\(taps) chunks=\(chunks) drops=\(drops)") }
    }
    if syncMicQueue { micQueue.sync(execute: finalize) } else { finalize() }
  }

  private static func copyPcmBuffer(_ src: AVAudioPCMBuffer) -> AVAudioPCMBuffer? {
    let frames = src.frameLength
    guard frames > 0, let dst = AVAudioPCMBuffer(pcmFormat: src.format, frameCapacity: frames) else { return nil }
    dst.frameLength = frames
    let srcList = UnsafeMutableAudioBufferListPointer(UnsafeMutablePointer(mutating: src.audioBufferList))
    let dstList = UnsafeMutableAudioBufferListPointer(dst.mutableAudioBufferList)
    for idx in 0..<min(srcList.count, dstList.count) {
      let bytes = Int(min(srcList[idx].mDataByteSize, dstList[idx].mDataByteSize))
      if bytes > 0, let sPtr = srcList[idx].mData, let dPtr = dstList[idx].mData {
        memcpy(dPtr, sPtr, bytes); dstList[idx].mDataByteSize = UInt32(bytes)
      }
    }
    return dst
  }

  private func processCopiedInputBufferOnMicQueue(_ inputBuffer: AVAudioPCMBuffer, gen: UInt64) {
    guard let handler = queueChunkHandler, let converter = audioConverter else { return }
    tapCount += 1
    let ratio = Self.targetSampleRate / max(1.0, inputBuffer.format.sampleRate)
    let outCap = AVAudioFrameCount(max(64, Int(ceil(Double(inputBuffer.frameLength) * ratio)) + 64))
    guard let outBuf = AVAudioPCMBuffer(pcmFormat: Self.targetPcmFormat, frameCapacity: outCap) else {
      droppedCount += 1; return
    }
    var supplied = false, convErr: NSError?
    let status = converter.convert(to: outBuf, error: &convErr) { _, outStatus in
      if supplied { outStatus.pointee = .noDataNow; return nil }
      supplied = true; outStatus.pointee = .haveData; return inputBuffer
    }
    guard status != .error, convErr == nil, outBuf.frameLength > 0, let ch0 = outBuf.int16ChannelData?[0] else {
      droppedCount += 1
      if let desc = convErr?.localizedDescription {
        lifecycleQueue.async { [weak self] in
          guard let self = self, self.lifecycleGen == gen, self.desiredCapturing else { return }
          self.emitMicErrorOnQueue(code: "MIC_CONVERT_FAILED", detail: desc)
        }
      }
      return
    }
    let outCount = Int(outBuf.frameLength)
    let latestLevel = Self.calcYiweiLevel(samples: ch0, count: outCount)
    pcm16Buffer.append(contentsOf: UnsafeBufferPointer(start: ch0, count: outCount))
    var emittedFullChunk = false
    while pcm16Buffer.count >= Self.frameSamples {
      let slice = Array(pcm16Buffer.prefix(Self.frameSamples))
      pcm16Buffer.removeFirst(Self.frameSamples)
      emitPcmSlice(slice, handler: handler)
      chunkCount += 1; emittedFullChunk = true; lastMeterEmitUptime = ProcessInfo.processInfo.systemUptime
      if chunkCount == 2 { lifecycleQueue.async { [weak self] in if self?.lifecycleGen == gen { self?.routeRetryCount = 0 } } }
    }
    if !emittedFullChunk {
      let nowUptime = ProcessInfo.processInfo.systemUptime
      if nowUptime - lastMeterEmitUptime >= Self.meterIntervalSec {
        lastMeterEmitUptime = nowUptime
        handler([
          "pcm16leBase64": "", "sampleRate": Int(Self.targetSampleRate),
          "rmsLevel": latestLevel, "elapsedMs": Int(Date().timeIntervalSince(startedAt) * 1000), "meterOnly": true,
        ])
      }
    }
  }

  private func emitPcmSlice(_ samples: [Int16], handler: ([String: Any]) -> Void) {
    guard !samples.isEmpty else { return }
    let level = samples.withUnsafeBufferPointer { Self.calcYiweiLevel(samples: $0.baseAddress!, count: $0.count) }
    let data = samples.withUnsafeBufferPointer { Data(bytes: $0.baseAddress!, count: $0.count * MemoryLayout<Int16>.size) }
    handler([
      "pcm16leBase64": data.base64EncodedString(), "sampleRate": Int(Self.targetSampleRate),
      "rmsLevel": level, "elapsedMs": Int(Date().timeIntervalSince(startedAt) * 1000), "meterOnly": false,
    ])
  }

  /// 1:1 `Yiwei_C` `yw__audio_calc_level` normalized to `0.0...1.0`.
  static func calcYiweiLevel(samples: UnsafePointer<Int16>, count: Int) -> Double {
    guard count > 0 else { return 0 }
    var sumSq: Double = 0
    for i in 0..<count { let v = Double(samples[i]); sumSq += v * v }
    if sumSq <= 0 { return 0 }
    let rms = sqrt(sumSq / Double(count))
    if rms <= 1e-6 { return 0 }
    let lin = (20.0 * log10(rms / 32768.0) + 50.0) / 30.0
    if lin <= 0 { return 0 }
    if lin >= 1 { return 1.0 }
    return Double(min(100, Int(floor(pow(lin, 0.55) * 100.0 + 0.5)))) / 100.0
  }

  // MARK: - Interruption, Debounced Route Change (Retry <= 2) & Media Services Reset

  private func registerSessionObserversOnQueue() {
    guard sessionObservers.isEmpty else { return }
    let nc = NotificationCenter.default, s = AVAudioSession.sharedInstance()
    let intr = nc.addObserver(forName: AVAudioSession.interruptionNotification, object: s, queue: nil) { [weak self] n in
      self?.lifecycleQueue.async { self?.handleInterruptionOnQueue(n) }
    }
    let route = nc.addObserver(forName: AVAudioSession.routeChangeNotification, object: s, queue: nil) { [weak self] n in
      self?.lifecycleQueue.async { self?.handleRouteChangeOnQueue(n) }
    }
    let reset = nc.addObserver(forName: AVAudioSession.mediaServicesWereResetNotification, object: s, queue: nil) { [weak self] _ in
      self?.lifecycleQueue.async { self?.handleMediaServicesResetOnQueue() }
    }
    sessionObservers = [intr, route, reset]
  }

  private func removeSessionObserversOnQueue() {
    for obs in sessionObservers { NotificationCenter.default.removeObserver(obs) }
    sessionObservers.removeAll()
  }

  private func cancelRouteDebounceOnQueue() { routeDebounceWork?.cancel(); routeDebounceWork = nil }

  private func handleInterruptionOnQueue(_ note: Notification) {
    guard desiredCapturing,
          let raw = note.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt,
          let type = AVAudioSession.InterruptionType(rawValue: raw) else { return }
    sessionActivated = false
    if type == .began { teardownEngineAndDrainOnQueue(flushTail: false); logAsrStatus("interrupted") }
    else if type == .ended { scheduleDebouncedRecoveryOnQueue(reason: "interruption_ended") }
  }

  private func handleRouteChangeOnQueue(_ note: Notification) {
    guard desiredCapturing else { return }
    let reason = AVAudioSession.RouteChangeReason(rawValue: (note.userInfo?[AVAudioSessionRouteChangeReasonKey] as? UInt) ?? 0) ?? .unknown
    let alive = audioEngine?.isRunning == true, s = AVAudioSession.sharedInstance()
    if reason == .categoryChange && alive && sessionActivated
      && s.category == .playAndRecord && s.mode == .spokenAudio && s.categoryOptions == Self.desiredSessionOptions { return }
    let switched = (reason == .oldDeviceUnavailable || reason == .newDeviceAvailable || reason == .override || reason == .categoryChange)
    if !alive || switched { scheduleDebouncedRecoveryOnQueue(reason: "route_\(reason.rawValue)") }
  }

  private func handleMediaServicesResetOnQueue() {
    guard desiredCapturing else { return }
    sessionActivated = false; teardownEngineAndDrainOnQueue(flushTail: false)
    scheduleDebouncedRecoveryOnQueue(reason: "media_reset")
  }

  private func scheduleDebouncedRecoveryOnQueue(reason: String) {
    cancelRouteDebounceOnQueue()
    let gen = lifecycleGen
    let work = DispatchWorkItem { [weak self] in
      guard let self = self, self.lifecycleGen == gen, self.desiredCapturing else { return }
      self.routeDebounceWork = nil; self.attemptRouteRecoveryOnQueue(reason: reason, gen: gen)
    }
    routeDebounceWork = work
    lifecycleQueue.asyncAfter(deadline: .now() + Self.routeDebounceSec, execute: work)
  }

  private func attemptRouteRecoveryOnQueue(reason: String, gen: UInt64) {
    guard desiredCapturing, let onChunk = activeChunkHandler else { return }
    routeRetryCount += 1
    guard routeRetryCount <= Self.maxRouteRetries else {
      logAsrStatus("route_retry_exhausted", code: "MIC_ROUTE_RECOVERY_EXHAUSTED", retries: routeRetryCount)
      emitMicErrorOnQueue(code: "MIC_ROUTE_RECOVERY_EXHAUSTED", detail: "reason=\(reason) retries=\(routeRetryCount)")
      abortCaptureOnQueue(releaseReason: "mic_route_exhausted")
      return
    }
    teardownEngineAndDrainOnQueue(flushTail: false)
    do {
      sessionActivated = false
      try configureAndActivateSessionOnQueue()
      try startAudioEnginePipelineOnQueue(onChunk: onChunk, gen: gen)
      logAsrStatus("route_recovered", retries: routeRetryCount)
    } catch {
      sessionActivated = false
      logAsrStatus("route_recover_err", code: "MIC_ROUTE_REBUILD_FAILED", retries: routeRetryCount)
      if routeRetryCount >= Self.maxRouteRetries {
        emitMicErrorOnQueue(code: "MIC_ROUTE_RECOVERY_EXHAUSTED", detail: error.localizedDescription)
        abortCaptureOnQueue(releaseReason: "mic_route_err")
      } else {
        scheduleDebouncedRecoveryOnQueue(reason: "\(reason)_retry")
      }
    }
  }

  private func emitMicErrorOnQueue(code: String, detail: String) {
    guard let cb = activeErrorHandler else { return }
    let payload: [String: Any] = ["code": code, "message": detail, "retries": routeRetryCount]
    DispatchQueue.main.async { cb(payload) }
  }

  private func logAsrStatus(_ status: String, code: String = "", sr: Int = 0, ch: Int = 0, retries: Int = 0) {
    print("[CLI_ASR] status=\(status) code=\(code) sr=\(sr) ch=\(ch) retries=\(retries)")
  }

  private static func makeError(code: Int, message: String) -> NSError {
    NSError(domain: "BotFlowTabletMic", code: code, userInfo: [NSLocalizedDescriptionKey: message])
  }

  // MARK: - T4-ISS-14 Native On-Device Streaming ASR Bridge (`AppleNativeAsrCore`)

  func probeNativeAsr(locale: String?, completion: @escaping ([String: Any]) -> Void) {
    Task { [weak self] in
      guard let self = self else {
        DispatchQueue.main.async { completion(["ok": true, "supported": false, "engine": "none", "supportsStreamingPartial": false, "supportsOffline": false]) }
        return
      }
      let res = await self.nativeAsr.probe(locale: locale)
      DispatchQueue.main.async { completion(res) }
    }
  }

  func startNativeAsr(
    sessionId: String,
    locale: String?,
    preferOffline: Bool,
    onEvent: @escaping ([String: Any]) -> Void,
    completion: @escaping ([String: Any]) -> Void
  ) {
    lifecycleQueue.async { [weak self] in
      guard let self = self else { return }
      MobileAudioLifecycleArbitrator.shared.claimOwnerOnQueue(.asrMic, reason: "native_asr_start")
      self.teardownEngineAndDrainOnQueue(flushTail: false)
      Task {
        let res = await self.nativeAsr.start(sessionId: sessionId, locale: locale, preferOffline: preferOffline) { ev in
          DispatchQueue.main.async { onEvent(ev) }
        }
        if (res["ok"] as? Bool) != true {
          self.lifecycleQueue.async {
            MobileAudioLifecycleArbitrator.shared.releaseOwnerOnQueue(.asrMic, reason: "native_asr_start_err")
          }
        }
        DispatchQueue.main.async { completion(res) }
      }
    }
  }

  func stopNativeAsr(sessionId: String?, cancel: Bool = false, completion: @escaping ([String: Any]) -> Void) {
    Task { [weak self] in
      guard let self = self else {
        DispatchQueue.main.async { completion(["ok": true]) }
        return
      }
      let res = cancel ? await self.nativeAsr.cancel(sessionId: sessionId) : await self.nativeAsr.stop(sessionId: sessionId)
      self.lifecycleQueue.async {
        MobileAudioLifecycleArbitrator.shared.releaseOwnerOnQueue(.asrMic, reason: cancel ? "native_asr_cancel" : "native_asr_stop")
      }
      DispatchQueue.main.async { completion(res) }
    }
  }
}

extension BotFlowRootViewController {
  internal func emitAsrEventToJS(_ payload: [String: Any]) {
    guard JSONSerialization.isValidJSONObject(payload),
          let data = try? JSONSerialization.data(withJSONObject: payload),
          let json = String(data: data, encoding: .utf8) else { return }
    DispatchQueue.main.async { [weak self] in
      self?.webView?.evaluateJavaScript("window.__bfHostAsrEvent && window.__bfHostAsrEvent(\(json));", completionHandler: nil)
    }
  }

  internal func dispatchNativeAsrBridgeCall(
    reqId: String,
    method: String,
    params: [String: Any],
    mic: TabletMicBridge
  ) -> Bool {
    switch method {
    case "asr.probe":
      mic.probeNativeAsr(locale: params["locale"] as? String ?? params["language"] as? String) { [weak self] res in
        self?.resolveJS(reqId: reqId, ok: true, result: res, error: nil)
      }
      return true
    case "asr.start":
      let sid = (params["sessionId"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines)
      let sessionId = (sid?.isEmpty == false) ? sid! : "ios_\(Int(Date().timeIntervalSince1970 * 1000))"
      let loc = (params["locale"] as? String) ?? (params["language"] as? String)
      let offline = (params["preferOffline"] as? Bool) ?? true
      mic.startNativeAsr(sessionId: sessionId, locale: loc, preferOffline: offline, onEvent: { [weak self] ev in
        self?.emitAsrEventToJS(ev)
      }) { [weak self] res in
        let ok = (res["ok"] as? Bool) == true
        self?.resolveJS(reqId: reqId, ok: ok, result: res, error: ok ? nil : (res["error"] as? String))
      }
      return true
    case "asr.stop", "asr.cancel":
      mic.stopNativeAsr(sessionId: params["sessionId"] as? String, cancel: method == "asr.cancel") { [weak self] res in
        self?.resolveJS(reqId: reqId, ok: true, result: res, error: nil)
      }
      return true
    default:
      return false
    }
  }
}

import AVFoundation
import Foundation
import Speech

/// Shared Apple on-device streaming ASR engine compiled for BOTH iOS/iPadOS (`BotFlowTablet`)
/// and macOS arm64 (`botflow-macos-asr`): `SpeechAnalyzer` + `SpeechTranscriber` on OS 26+,
/// with automatic `SFSpeechRecognizer` fallback on OS 17–25 / macOS 13–25.
final class AppleNativeAsrCore {
  static var platformTag: String {
    #if os(iOS)
    return "ios"
    #else
    return "macos"
    #endif
  }

  private let stateQueue = DispatchQueue(label: "com.botflow.apple.native.asr")
  private var activeSessionId: String?
  private var seqCounter = 0, utteranceCounter = 0
  private var activeEventCb: (([String: Any]) -> Void)?
  private var audioEngine: AVAudioEngine?
  private var tapInstalled = false
  private var lastLevelUptime: TimeInterval = 0
  private var sfRequest: SFSpeechAudioBufferRecognitionRequest?
  private var sfTask: SFSpeechRecognitionTask?
  private var stopAnalyzerBlock: ((Bool) async -> Void)?
  private var analyzerTask: Task<Void, Never>?

  deinit { teardownAudioEngineSync() }

  static func normalizeLocale(_ raw: String?) -> Locale {
    let trimmed = (raw ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    if trimmed.isEmpty || trimmed.lowercased() == "auto" { return Locale(identifier: "zh-CN") }
    return Locale(identifier: trimmed.replacingOccurrences(of: "_", with: "-"))
  }

  @available(iOS 26.0, macOS 26.0, *)
  private static func resolveInstalledAnalyzerLocale(_ loc: Locale) async -> Locale? {
    guard SpeechTranscriber.isAvailable,
          let eq = await SpeechTranscriber.supportedLocale(equivalentTo: loc) else { return nil }
    let target = eq.identifier(.bcp47).lowercased()
    let installed = await SpeechTranscriber.installedLocales
    return installed.contains { $0.identifier(.bcp47).lowercased() == target } ? eq : nil
  }

  func probe(locale rawLocale: String? = nil) async -> [String: Any] {
    let loc = Self.normalizeLocale(rawLocale)
    if #available(iOS 26.0, macOS 26.0, *), await Self.resolveInstalledAnalyzerLocale(loc) != nil {
      return ["ok": true, "supported": true, "engine": "apple_speech_analyzer", "platform": Self.platformTag, "supportsStreamingPartial": true, "supportsOffline": true]
    }
    if let recognizer = SFSpeechRecognizer(locale: loc), recognizer.isAvailable {
      return ["ok": true, "supported": true, "engine": "apple_sf_speech", "platform": Self.platformTag, "supportsStreamingPartial": true, "supportsOffline": recognizer.supportsOnDeviceRecognition]
    }
    return ["ok": true, "supported": false, "engine": "none", "platform": Self.platformTag, "supportsStreamingPartial": false, "supportsOffline": false, "reason": "UNAVAILABLE"]
  }

  private static func requestPermissions() async -> Bool {
    let speechOk: Bool = await withCheckedContinuation { cont in
      switch SFSpeechRecognizer.authorizationStatus() {
      case .authorized: cont.resume(returning: true)
      case .denied, .restricted: cont.resume(returning: false)
      case .notDetermined: SFSpeechRecognizer.requestAuthorization { st in cont.resume(returning: st == .authorized) }
      @unknown default: cont.resume(returning: false)
      }
    }
    guard speechOk else { return false }
    #if os(iOS)
    return await withCheckedContinuation { cont in
      if #available(iOS 17.0, *) {
        switch AVAudioApplication.shared.recordPermission {
        case .granted: cont.resume(returning: true)
        case .denied: cont.resume(returning: false)
        default: AVAudioApplication.requestRecordPermission { ok in cont.resume(returning: ok) }
        }
      } else { AVAudioSession.sharedInstance().requestRecordPermission { ok in cont.resume(returning: ok) } }
    }
    #else
    switch AVCaptureDevice.authorizationStatus(for: .audio) {
    case .authorized: return true
    case .denied, .restricted: return false
    case .notDetermined: return await AVCaptureDevice.requestAccess(for: .audio)
    @unknown default: return false
    }
    #endif
  }

  func start(sessionId: String, locale rawLocale: String?, preferOffline: Bool, onEvent: @escaping ([String: Any]) -> Void) async -> [String: Any] {
    _ = await cancel(sessionId: nil)
    guard await Self.requestPermissions() else { return ["ok": false, "code": "PERMISSION_DENIED", "error": "speech_or_mic_permission_denied"] }
    let loc = Self.normalizeLocale(rawLocale)
    stateQueue.sync { self.activeSessionId = sessionId; self.seqCounter = 0; self.utteranceCounter = 1; self.activeEventCb = onEvent; self.lastLevelUptime = 0 }
    #if os(iOS)
    do {
      let s = AVAudioSession.sharedInstance()
      try s.setCategory(.playAndRecord, mode: .spokenAudio, options: [.defaultToSpeaker, .allowBluetooth, .allowBluetoothA2DP])
      try s.setActive(true)
    } catch { return ["ok": false, "code": "UNAVAILABLE", "error": error.localizedDescription] }
    #endif
    if #available(iOS 26.0, macOS 26.0, *), let eq = await Self.resolveInstalledAnalyzerLocale(loc) {
      do { try await startSpeechAnalyzer(sessionId: sessionId, locale: eq); return ["ok": true, "sessionId": sessionId, "engine": "apple_speech_analyzer"] }
      catch { teardownAudioEngineSync() }
    }
    do { try startSfSpeech(sessionId: sessionId, locale: loc, preferOffline: preferOffline); return ["ok": true, "sessionId": sessionId, "engine": "apple_sf_speech"] }
    catch { teardownAudioEngineSync(); deactivateIosSession(); return ["ok": false, "code": "UNAVAILABLE", "error": error.localizedDescription] }
  }

  func stop(sessionId: String?) async -> [String: Any] {
    let active = stateQueue.sync { self.activeSessionId }
    if let sid = sessionId, !sid.isEmpty, active != sid { return ["ok": true] }
    let sid = active ?? sessionId ?? ""
    teardownAudioEngineSync()
    if let stopper = stateQueue.sync(execute: { let b = self.stopAnalyzerBlock; self.stopAnalyzerBlock = nil; return b }) { await stopper(false) }
    else { sfRequest?.endAudio(); try? await Task.sleep(nanoseconds: 250_000_000); sfTask?.finish() }
    emit(sessionId: sid, kind: "end", extra: [:]); clearSessionState(); deactivateIosSession()
    return ["ok": true]
  }

  func cancel(sessionId: String?) async -> [String: Any] {
    let active = stateQueue.sync { self.activeSessionId }
    if let sid = sessionId, !sid.isEmpty, active != sid { return ["ok": true] }
    let sid = active ?? ""
    teardownAudioEngineSync()
    if let stopper = stateQueue.sync(execute: { let b = self.stopAnalyzerBlock; self.stopAnalyzerBlock = nil; return b }) { await stopper(true) }
    sfRequest?.endAudio(); sfTask?.cancel()
    if !sid.isEmpty { emit(sessionId: sid, kind: "end", extra: [:]) }
    clearSessionState(); deactivateIosSession()
    return ["ok": true]
  }

  @available(iOS 26.0, macOS 26.0, *)
  private func startSpeechAnalyzer(sessionId: String, locale: Locale) async throws {
    let transcriber = SpeechTranscriber(locale: locale, preset: .progressiveTranscription)
    let (stream, continuation) = AsyncStream<AnalyzerInput>.makeStream()
    let engine = AVAudioEngine(), inputNode = engine.inputNode, hwFmt = inputNode.outputFormat(forBus: 0)
    guard hwFmt.sampleRate > 0, hwFmt.channelCount > 0 else { throw NSError(domain: "AppleNativeAsr", code: -1, userInfo: [NSLocalizedDescriptionKey: "invalid_hw_audio_format"]) }
    let analyzerFmt = await SpeechAnalyzer.bestAvailableAudioFormat(compatibleWith: [transcriber], considering: hwFmt) ?? hwFmt
    let converter = (hwFmt == analyzerFmt) ? nil : AVAudioConverter(from: hwFmt, to: analyzerFmt)
    let analyzer = SpeechAnalyzer(inputSequence: stream, modules: [transcriber])
    try await analyzer.prepareToAnalyze(in: analyzerFmt)
    let tapFrames = AVAudioFrameCount(max(512, Int((hwFmt.sampleRate * 0.04).rounded())))
    inputNode.installTap(onBus: 0, bufferSize: tapFrames, format: hwFmt) { [weak self] buffer, _ in
      self?.emitLevelIfDue(sessionId: sessionId, buffer: buffer)
      if let conv = converter, let outBuf = Self.convertBuffer(buffer, using: conv, targetFormat: analyzerFmt) { continuation.yield(AnalyzerInput(buffer: outBuf)) }
      else if converter == nil { continuation.yield(AnalyzerInput(buffer: buffer)) }
    }
    stateQueue.sync {
      self.audioEngine = engine; self.tapInstalled = true
      self.stopAnalyzerBlock = { [weak self] isCancel in
        continuation.finish()
        if isCancel { await analyzer.cancelAndFinishNow() } else { try? await analyzer.finalizeAndFinishThroughEndOfInput() }
        self?.analyzerTask?.cancel(); self?.analyzerTask = nil
      }
    }
    engine.prepare(); try engine.start()
    analyzerTask = Task { [weak self] in
      do {
        for try await res in transcriber.results {
          guard let self = self else { break }
          let uttId = self.stateQueue.sync { "u\(self.utteranceCounter)" }
          self.emit(sessionId: sessionId, kind: res.isFinal ? "final" : "partial", extra: ["utteranceId": uttId, "text": String(res.text.characters)])
          if res.isFinal { self.stateQueue.sync { self.utteranceCounter += 1 } }
        }
      } catch { self?.emit(sessionId: sessionId, kind: "error", extra: ["errorCode": "UNKNOWN", "errorMessage": error.localizedDescription, "fallbackSuggested": true]) }
    }
  }

  private func startSfSpeech(sessionId: String, locale: Locale, preferOffline: Bool) throws {
    guard let recognizer = SFSpeechRecognizer(locale: locale), recognizer.isAvailable else {
      throw NSError(domain: "AppleNativeAsr", code: -2, userInfo: [NSLocalizedDescriptionKey: "sf_speech_unavailable"])
    }
    let req = SFSpeechAudioBufferRecognitionRequest(); req.shouldReportPartialResults = true; req.addsPunctuation = true
    if preferOffline && recognizer.supportsOnDeviceRecognition { req.requiresOnDeviceRecognition = true }
    let engine = AVAudioEngine(), inputNode = engine.inputNode, hwFmt = inputNode.outputFormat(forBus: 0)
    guard hwFmt.sampleRate > 0, hwFmt.channelCount > 0 else { throw NSError(domain: "AppleNativeAsr", code: -1, userInfo: [NSLocalizedDescriptionKey: "invalid_hw_audio_format"]) }
    let tapFrames = AVAudioFrameCount(max(512, Int((hwFmt.sampleRate * 0.04).rounded())))
    inputNode.installTap(onBus: 0, bufferSize: tapFrames, format: hwFmt) { [weak self] buffer, _ in
      req.append(buffer); self?.emitLevelIfDue(sessionId: sessionId, buffer: buffer)
    }
    let task = recognizer.recognitionTask(with: req) { [weak self] result, err in
      guard let self = self else { return }
      if let res = result {
        let uttId = self.stateQueue.sync { "u\(self.utteranceCounter)" }
        self.emit(sessionId: sessionId, kind: res.isFinal ? "final" : "partial", extra: ["utteranceId": uttId, "text": res.bestTranscription.formattedString])
        if res.isFinal { self.stateQueue.sync { self.utteranceCounter += 1 } }
      }
      if let err = err, self.stateQueue.sync(execute: { self.activeSessionId == sessionId }) {
        self.emit(sessionId: sessionId, kind: "error", extra: ["errorCode": "UNKNOWN", "errorMessage": err.localizedDescription, "fallbackSuggested": true])
      }
    }
    stateQueue.sync { self.audioEngine = engine; self.tapInstalled = true; self.sfRequest = req; self.sfTask = task }
    engine.prepare(); try engine.start()
  }

  private static func convertBuffer(_ src: AVAudioPCMBuffer, using converter: AVAudioConverter, targetFormat: AVAudioFormat) -> AVAudioPCMBuffer? {
    let ratio = targetFormat.sampleRate / max(1.0, src.format.sampleRate)
    let cap = AVAudioFrameCount(max(64, Int(ceil(Double(src.frameLength) * ratio)) + 64))
    guard let dst = AVAudioPCMBuffer(pcmFormat: targetFormat, frameCapacity: cap) else { return nil }
    var fed = false, convErr: NSError?
    let st = converter.convert(to: dst, error: &convErr) { _, outStatus in
      if fed { outStatus.pointee = .noDataNow; return nil }
      fed = true; outStatus.pointee = .haveData; return src
    }
    return (st != .error && convErr == nil && dst.frameLength > 0) ? dst : nil
  }

  private func emitLevelIfDue(sessionId: String, buffer: AVAudioPCMBuffer) {
    let now = ProcessInfo.processInfo.systemUptime
    let due = stateQueue.sync { () -> Bool in
      guard self.activeSessionId == sessionId, (now - self.lastLevelUptime) >= 0.06 else { return false }
      self.lastLevelUptime = now; return true
    }
    guard due else { return }
    let lv = Self.calcNormalizedLevel(buffer)
    emit(sessionId: sessionId, kind: "level", extra: ["level": lv, "speechActive": lv >= 0.06])
  }

  private func emit(sessionId: String, kind: String, extra: [String: Any]) {
    let (seq, cb): (Int, (([String: Any]) -> Void)?) = stateQueue.sync { self.seqCounter += 1; return (self.seqCounter, self.activeEventCb) }
    guard let cb = cb else { return }
    var payload: [String: Any] = ["sessionId": sessionId, "kind": kind, "seq": seq]
    for (k, v) in extra { payload[k] = v }
    cb(payload)
  }

  private func teardownAudioEngineSync() {
    stateQueue.sync {
      if let eng = self.audioEngine {
        if self.tapInstalled { eng.inputNode.removeTap(onBus: 0); self.tapInstalled = false }
        eng.stop(); eng.reset(); self.audioEngine = nil
      }
    }
  }

  private func clearSessionState() {
    stateQueue.sync { self.activeSessionId = nil; self.activeEventCb = nil; self.sfRequest = nil; self.sfTask = nil; self.stopAnalyzerBlock = nil; self.analyzerTask?.cancel(); self.analyzerTask = nil }
  }

  private func deactivateIosSession() {
    #if os(iOS)
    let s = AVAudioSession.sharedInstance()
    try? s.setCategory(.playback, mode: .default, options: [])
    try? s.setActive(false, options: .notifyOthersOnDeactivation)
    #endif
  }

  private static func calcNormalizedLevel(_ buffer: AVAudioPCMBuffer) -> Double {
    let n = Int(buffer.frameLength)
    guard n > 0 else { return 0 }
    var sumSq: Double = 0
    if let ch = buffer.floatChannelData?[0] { for i in 0..<n { let v = Double(ch[i]); sumSq += v * v } }
    else if let ch = buffer.int16ChannelData?[0] { for i in 0..<n { let v = Double(ch[i]) / 32768.0; sumSq += v * v } }
    else { return 0 }
    let rms = sqrt(sumSq / Double(n))
    guard rms > 1e-6 else { return 0 }
    let lin = (20.0 * log10(rms) + 50.0) / 30.0
    if lin <= 0 { return 0 }
    if lin >= 1 { return 1.0 }
    return Double(min(100, Int(floor(pow(lin, 0.55) * 100.0 + 0.5)))) / 100.0
  }
}

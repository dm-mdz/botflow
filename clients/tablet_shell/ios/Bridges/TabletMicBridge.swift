import AudioToolbox
import AVFoundation
import Darwin
import Foundation

/// Unmanaged C-layout RT context shared between CoreAudio RT callbacks and `micQueue`.
/// Pre-allocated in `init`, freed strictly in `deinit` after `AudioOutputUnitStop` returns.
/// RT callbacks touch ONLY this struct with Darwin `OSMemoryBarrier()`: 0 ARC, 0 locks, 0 allocs, 0 logs.
private struct MicRtContext {
  var unit: AudioComponentInstance?
  var signalSourceRaw: UnsafeMutableRawPointer?
  var renderBuf: UnsafeMutablePointer<Int16>
  var ring: UnsafeMutablePointer<Int16>
  var running: Int32
  var overflowed: Int32
  var writePos: UInt32
  var readPos: UInt32
}

private let kMicRenderBufFrames: UInt32 = 4096
private let kMicRingCapacity: UInt32 = 16384
private let kMicRingMask: UInt32 = 16383

private final class RtSignalHandle {
  let source: DispatchSourceUserDataAdd
  init(_ source: DispatchSourceUserDataAdd) { self.source = source }
}

/// CoreAudio RT Bus 1 input callback (1:1 `Afar_C` `af_mic_input_cb`): 0 ARC/locks/allocs/logs.
private let tabletMicInputCallback: AURenderCallback = {
  inRefCon, ioActionFlags, inTimeStamp, inBusNumber, inNumberFrames, _ in
  let ctx = inRefCon.assumingMemoryBound(to: MicRtContext.self)
  OSMemoryBarrier()
  guard ctx.pointee.running != 0, let unit = ctx.pointee.unit,
        inNumberFrames > 0, inNumberFrames <= kMicRenderBufFrames else { return noErr }
  var abl = AudioBufferList(
    mNumberBuffers: 1,
    mBuffers: AudioBuffer(
      mNumberChannels: 1,
      mDataByteSize: inNumberFrames * UInt32(MemoryLayout<Int16>.size),
      mData: UnsafeMutableRawPointer(ctx.pointee.renderBuf)
    )
  )
  let st = AudioUnitRender(unit, ioActionFlags, inTimeStamp, inBusNumber, inNumberFrames, &abl)
  guard st == noErr else { return st }
  let rendered = min(inNumberFrames, abl.mBuffers.mDataByteSize / UInt32(MemoryLayout<Int16>.size))
  guard rendered > 0 else { return noErr }

  let w = ctx.pointee.writePos
  OSMemoryBarrier()
  let r = ctx.pointee.readPos
  if rendered > kMicRingCapacity &- (w &- r) {
    ctx.pointee.overflowed = 1
    OSMemoryBarrier()
  } else {
    let idx = Int(w & kMicRingMask), count = Int(rendered)
    let first = min(count, Int(kMicRingCapacity) - idx)
    ctx.pointee.ring.advanced(by: idx).update(from: ctx.pointee.renderBuf, count: first)
    if count > first {
      ctx.pointee.ring.update(from: ctx.pointee.renderBuf.advanced(by: first), count: count - first)
    }
    OSMemoryBarrier()
    ctx.pointee.writePos = w &+ rendered
    OSMemoryBarrier()
  }
  if let rawSig = ctx.pointee.signalSourceRaw {
    Unmanaged<RtSignalHandle>.fromOpaque(rawSig).takeUnretainedValue().source.add(data: 1)
  }
  return noErr
}

/// CoreAudio RT Bus 0 silence render callback for VPIO clock & AEC reference (1:1 `af_mic_zero_output_buffers`).
private let tabletMicSilenceOutputCallback: AURenderCallback = { _, ioActionFlags, _, _, _, ioData in
  if let ioData = ioData {
    let buffers = UnsafeMutableAudioBufferListPointer(ioData)
    for idx in 0..<buffers.count {
      if let data = buffers[idx].mData, buffers[idx].mDataByteSize > 0 {
        memset(data, 0, Int(buffers[idx].mDataByteSize))
      }
    }
  }
  ioActionFlags.pointee.insert(.unitRenderAction_OutputIsSilence)
  return noErr
}

/// iPadOS native mic bridge (1:1 `Afar_C` CoreAudio `VoiceProcessingIO` + `RemoteIO` fallback & `Yiwei_C` level).
final class TabletMicBridge {
  static let captureSampleRate: Double = 48000
  static let targetSampleRate: Double = 16000
  static let preferredIOBufferDurationSec: TimeInterval = 0.010 // 10ms (1:1 Afar_C)
  static let captureFrameSamples: Int = 960 // 20ms @ 48kHz -> 320 @ 16kHz
  static let frameSamples: Int = 1600 // 100ms @ 16kHz
  static let meterIntervalSec: TimeInterval = 0.052

  /// Unity-gain 48kHz mic cleanup DSP (1:1 `AFStreamMicCapture.m:31-35, 76-98`).
  private struct MicCleanupDsp48k {
    static let hpfAlpha: Float = 0.9896365 // 80Hz 1st-order HPF @ 48kHz (kAFDspHpfAlpha)
    static let limitThresh: Float = 0.90
    static let limitHeadroom: Float = 0.08
    private var prevX: Float = 0, prevY: Float = 0

    mutating func reset() { prevX = 0; prevY = 0 }

    private static func softLimit(_ v: Float) -> Float {
      guard v.isFinite else { return 0 }
      let av = fabsf(v)
      if av <= limitThresh { return v }
      let excess = (av - limitThresh) / limitHeadroom
      let shaped = limitThresh + limitHeadroom * tanhf(excess)
      return v < 0 ? -shaped : shaped
    }

    mutating func processInPlace(samples: UnsafeMutablePointer<Int16>, count: Int) {
      guard count > 0 else { return }
      var px = prevX, py = prevY
      for i in 0..<count {
        let x = Float(samples[i]) * (1.0 / 32768.0)
        let y = Self.hpfAlpha * (py + x - px)
        px = x; py = y
        let scaled = max(-32768.0, min(32767.0, Self.softLimit(y) * 32767.0))
        samples[i] = Int16(lrintf(scaled))
      }
      prevX = px; prevY = py
    }
  }

  private let lifecycleQueue = DispatchQueue(label: "com.botflow.tablet.mic.lifecycle", qos: .userInitiated)
  private let micQueue = DispatchQueue(label: "com.botflow.tablet.mic.dsp", qos: .userInitiated)
  private let rtCtx: UnsafeMutablePointer<MicRtContext>
  private let renderBuf: UnsafeMutablePointer<Int16>
  private let ringBuf: UnsafeMutablePointer<Int16>

  // Accessed strictly on `lifecycleQueue`
  private var lifecycleGen: UInt64 = 0
  private var desiredCapturing = false
  private var sessionActivated = false
  private var unitInitialized = false
  private var usingVoiceProcessing = false
  private var signalHandle: RtSignalHandle?
  private var sessionObservers: [NSObjectProtocol] = []
  private var activeChunkHandler: (([String: Any]) -> Void)?

  // Accessed strictly on `micQueue`
  private var dspState = MicCleanupDsp48k()
  private var scratch48k = [Int16](repeating: 0, count: 960)
  private var scratch16k = [Int16](repeating: 0, count: 320)
  private var pcm16Buffer = [Int16]()
  private var startedAt = Date()
  private var lastMeterEmitUptime: TimeInterval = 0
  private var queueChunkHandler: (([String: Any]) -> Void)?

  init() {
    renderBuf = .allocate(capacity: Int(kMicRenderBufFrames))
    renderBuf.initialize(repeating: 0, count: Int(kMicRenderBufFrames))
    ringBuf = .allocate(capacity: Int(kMicRingCapacity))
    ringBuf.initialize(repeating: 0, count: Int(kMicRingCapacity))
    rtCtx = .allocate(capacity: 1)
    rtCtx.initialize(to: MicRtContext(
      unit: nil, signalSourceRaw: nil, renderBuf: renderBuf, ring: ringBuf,
      running: 0, overflowed: 0, writePos: 0, readPos: 0
    ))
    pcm16Buffer.reserveCapacity(Self.frameSamples * 2)
  }

  deinit {
    removeSessionObserversOnQueue(); desiredCapturing = false; activeChunkHandler = nil
    teardownUnitAndDrainOnQueue(flushTail: false, syncMicQueue: false)
    deactivateSessionToPlaybackOnQueue()
    assert(rtCtx.pointee.running == 0 && rtCtx.pointee.unit == nil)
    rtCtx.deinitialize(count: 1); rtCtx.deallocate()
    ringBuf.deinitialize(count: Int(kMicRingCapacity)); ringBuf.deallocate()
    renderBuf.deinitialize(count: Int(kMicRenderBufFrames)); renderBuf.deallocate()
  }

  static func ensureRecordPermission(completion: @escaping (Bool) -> Void) {
    if #available(iOS 17.0, *) {
      switch AVAudioApplication.shared.recordPermission {
      case .granted: completion(true)
      case .denied: completion(false)
      case .undetermined: AVAudioApplication.requestRecordPermission { ok in DispatchQueue.main.async { completion(ok) } }
      @unknown default: completion(false)
      }
    } else {
      let s = AVAudioSession.sharedInstance()
      switch s.recordPermission {
      case .granted: completion(true)
      case .denied: completion(false)
      case .undetermined: s.requestRecordPermission { ok in DispatchQueue.main.async { completion(ok) } }
      @unknown default: completion(false)
      }
    }
  }

  func startCapture(onChunk: @escaping ([String: Any]) -> Void, completion: @escaping (Error?) -> Void) {
    lifecycleQueue.async { [weak self] in
      guard let self = self else { DispatchQueue.main.async { completion(nil) }; return }
      self.lifecycleGen &+= 1; let gen = self.lifecycleGen
      self.teardownUnitAndDrainOnQueue(flushTail: false)
      self.desiredCapturing = true; self.activeChunkHandler = onChunk
      self.registerSessionObserversOnQueue()
      do {
        try self.configureAndActivateSessionOnQueue()
        guard gen == self.lifecycleGen, self.desiredCapturing else {
          DispatchQueue.main.async { completion(nil) }; return
        }
        try self.startAudioUnitPipelineOnQueue(onChunk: onChunk)
        DispatchQueue.main.async { completion(nil) }
      } catch {
        self.desiredCapturing = false; self.activeChunkHandler = nil
        self.removeSessionObserversOnQueue()
        self.teardownUnitAndDrainOnQueue(flushTail: false)
        self.deactivateSessionToPlaybackOnQueue()
        DispatchQueue.main.async { completion(error) }
      }
    }
  }

  /// Stops capture on `lifecycleQueue`, drains ring (incl. `<960` partial tail when `flushTail == true`)
  /// onto main-queue FIFO via `onChunk`, restores `.playback`, then invokes `completion` on main queue.
  func stopCapture(flushTail: Bool = false, completion: (() -> Void)? = nil) {
    lifecycleQueue.async { [weak self] in
      guard let self = self else {
        if let completion = completion { DispatchQueue.main.async { completion() } }
        return
      }
      self.lifecycleGen &+= 1; self.desiredCapturing = false
      self.removeSessionObserversOnQueue()
      self.teardownUnitAndDrainOnQueue(flushTail: flushTail)
      self.activeChunkHandler = nil
      self.deactivateSessionToPlaybackOnQueue()
      if let completion = completion { DispatchQueue.main.async { completion() } }
    }
  }

  // MARK: - AVAudioSession (1:1 Afar_C AFStreamAudioEngine.m:460-516)

  private static let desiredSessionOptions: AVAudioSession.CategoryOptions = [.defaultToSpeaker, .allowBluetoothA2DP]

  private func configureAndActivateSessionOnQueue() throws {
    let s = AVAudioSession.sharedInstance()
    let matches = sessionActivated && s.category == .playAndRecord && s.mode == .default && s.categoryOptions == Self.desiredSessionOptions
    if !matches {
      try s.setCategory(.playAndRecord, mode: .default, options: Self.desiredSessionOptions)
      try? s.setPreferredSampleRate(Self.captureSampleRate)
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

  // MARK: - CoreAudio VoiceProcessingIO + RemoteIO Fallback (1:1 AFStreamMicCapture.m:236-450)

  private static func setProp<T>(_ u: AudioComponentInstance, _ p: AudioUnitPropertyID, _ sc: AudioUnitScope, _ el: AudioUnitElement, _ val: T) -> OSStatus {
    var v = val; return AudioUnitSetProperty(u, p, sc, el, &v, UInt32(MemoryLayout<T>.size))
  }

  private static func pcmS16Asbd(channels: UInt32) -> AudioStreamBasicDescription {
    let bpf = channels * UInt32(MemoryLayout<Int16>.size)
    return AudioStreamBasicDescription(
      mSampleRate: captureSampleRate, mFormatID: kAudioFormatLinearPCM,
      mFormatFlags: kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
      mBytesPerPacket: bpf, mFramesPerPacket: 1, mBytesPerFrame: bpf,
      mChannelsPerFrame: channels, mBitsPerChannel: 16, mReserved: 0
    )
  }

  private static func configureVpioProperties(_ unit: AudioComponentInstance) {
    _ = setProp(unit, kAUVoiceIOProperty_BypassVoiceProcessing, kAudioUnitScope_Global, 0, UInt32(0))
    _ = setProp(unit, kAUVoiceIOProperty_VoiceProcessingEnableAGC, kAudioUnitScope_Global, 0, UInt32(1))
    _ = setProp(unit, kAUVoiceIOProperty_MuteOutput, kAudioUnitScope_Global, 0, UInt32(0))
    if #available(iOS 17.0, *) {
      let duckCfg = AUVoiceIOOtherAudioDuckingConfiguration(mEnableAdvancedDucking: false, mDuckingLevel: .min)
      _ = setProp(unit, kAUVoiceIOProperty_OtherAudioDuckingConfiguration, kAudioUnitScope_Global, 0, duckCfg)
    }
  }

  private func configureIoUnit(_ unit: AudioComponentInstance, useVoiceProcessing: Bool, preferStereoBus0: Bool) -> OSStatus {
    var st = Self.setProp(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, UInt32(1))
    guard st == noErr else { return st }
    st = Self.setProp(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, UInt32(useVoiceProcessing ? 1 : 0))
    guard st == noErr else { return st }
    st = Self.setProp(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, Self.pcmS16Asbd(channels: 1))
    guard st == noErr else { return st }

    if useVoiceProcessing {
      var bus0St: OSStatus = kAudio_ParamError
      if preferStereoBus0 { bus0St = Self.setProp(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, Self.pcmS16Asbd(channels: 2)) }
      if bus0St != noErr {
        bus0St = Self.setProp(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, Self.pcmS16Asbd(channels: 1))
        guard bus0St == noErr else { return bus0St }
      }
      let outCb = AURenderCallbackStruct(inputProc: tabletMicSilenceOutputCallback, inputProcRefCon: UnsafeMutableRawPointer(rtCtx))
      st = Self.setProp(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, outCb)
      guard st == noErr else { return st }
    }

    _ = Self.setProp(unit, kAudioUnitProperty_ShouldAllocateBuffer, kAudioUnitScope_Output, 1, UInt32(0))
    _ = Self.setProp(unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, kMicRenderBufFrames)
    let inCb = AURenderCallbackStruct(inputProc: tabletMicInputCallback, inputProcRefCon: UnsafeMutableRawPointer(rtCtx))
    st = Self.setProp(unit, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 0, inCb)
    if st == noErr && useVoiceProcessing { Self.configureVpioProperties(unit) }
    return st
  }

  private func tryStartUnitOnQueue(useVpio: Bool, preferStereoBus0: Bool) -> OSStatus {
    var desc = AudioComponentDescription(
      componentType: kAudioUnitType_Output,
      componentSubType: useVpio ? kAudioUnitSubType_VoiceProcessingIO : kAudioUnitSubType_RemoteIO,
      componentManufacturer: kAudioUnitManufacturer_Apple, componentFlags: 0, componentFlagsMask: 0
    )
    guard let comp = AudioComponentFindNext(nil, &desc) else { return kAudio_ParamError }
    var unitOpt: AudioComponentInstance?
    var st = AudioComponentInstanceNew(comp, &unitOpt)
    guard st == noErr, let unit = unitOpt else { return st }

    st = configureIoUnit(unit, useVoiceProcessing: useVpio, preferStereoBus0: preferStereoBus0)
    if st == noErr { st = AudioUnitInitialize(unit) }
    guard st == noErr else { AudioComponentInstanceDispose(unit); return st }

    rtCtx.pointee.unit = unit; unitInitialized = true
    rtCtx.pointee.running = 1; OSMemoryBarrier()
    st = AudioOutputUnitStart(unit)
    if st != noErr {
      rtCtx.pointee.running = 0; OSMemoryBarrier()
      _ = AudioOutputUnitStop(unit); _ = AudioUnitUninitialize(unit); AudioComponentInstanceDispose(unit)
      rtCtx.pointee.unit = nil; unitInitialized = false
      return st
    }
    usingVoiceProcessing = useVpio
    return noErr
  }

  private func resetRingStateOnQueue() {
    rtCtx.pointee.overflowed = 0; rtCtx.pointee.writePos = 0; rtCtx.pointee.readPos = 0
    OSMemoryBarrier()
  }

  private func startAudioUnitPipelineOnQueue(onChunk: @escaping ([String: Any]) -> Void) throws {
    resetRingStateOnQueue()
    micQueue.sync {
      self.dspState.reset(); self.pcm16Buffer.removeAll(keepingCapacity: true)
      self.startedAt = Date(); self.lastMeterEmitUptime = 0; self.queueChunkHandler = onChunk
    }
    let sig = DispatchSource.makeUserDataAddSource(queue: micQueue)
    sig.setEventHandler { [weak self] in self?.drainRingOnMicQueue(flushPartial: false) }
    let handle = RtSignalHandle(sig)
    signalHandle = handle
    rtCtx.pointee.signalSourceRaw = Unmanaged.passUnretained(handle).toOpaque()
    OSMemoryBarrier(); sig.resume()

    var st = tryStartUnitOnQueue(useVpio: true, preferStereoBus0: true)
    if st != noErr { resetRingStateOnQueue(); st = tryStartUnitOnQueue(useVpio: true, preferStereoBus0: false) }
    if st != noErr { resetRingStateOnQueue(); st = tryStartUnitOnQueue(useVpio: false, preferStereoBus0: false) }
    if st != noErr {
      teardownUnitAndDrainOnQueue(flushTail: false)
      throw NSError(domain: "BotFlowTabletMic", code: Int(st),
                    userInfo: [NSLocalizedDescriptionKey: "无法启动 iPad 麦克风采集单元 (\(st))"])
    }
  }

  /// 5-step anti-UAF teardown: 1) running=0+barrier -> 2) AudioOutputUnitStop ->
  /// 3) Uninitialize+Dispose -> 4) clear signalSourceRaw + cancel + (only when flushTail) sync drainRing(flushPartial: true)
  private func teardownUnitAndDrainOnQueue(flushTail: Bool, syncMicQueue: Bool = true) {
    rtCtx.pointee.running = 0; OSMemoryBarrier()
    if let unit = rtCtx.pointee.unit {
      _ = AudioOutputUnitStop(unit)
      if unitInitialized { _ = AudioUnitUninitialize(unit); unitInitialized = false }
      AudioComponentInstanceDispose(unit)
      rtCtx.pointee.unit = nil
    }
    usingVoiceProcessing = false
    rtCtx.pointee.signalSourceRaw = nil; OSMemoryBarrier()
    if let handle = signalHandle { handle.source.cancel(); signalHandle = nil }

    let finalizeMicState = {
      if flushTail { self.drainRingOnMicQueue(flushPartial: true) }
      self.pcm16Buffer.removeAll(keepingCapacity: true); self.dspState.reset(); self.queueChunkHandler = nil
    }
    if syncMicQueue { micQueue.sync(execute: finalizeMicState) } else { finalizeMicState() }
    resetRingStateOnQueue()
  }

  // MARK: - SPSC Ring Drain, 48kHz DSP, 3:1 Downsample & Yiwei Level (on `micQueue`)

  private func popRingSamples(_ dst: UnsafeMutablePointer<Int16>, count: Int) {
    let r = rtCtx.pointee.readPos, idx = Int(r & kMicRingMask), first = min(count, Int(kMicRingCapacity) - idx)
    dst.update(from: ringBuf.advanced(by: idx), count: first)
    if count > first { dst.advanced(by: first).update(from: ringBuf, count: count - first) }
    OSMemoryBarrier(); rtCtx.pointee.readPos = r &+ UInt32(count); OSMemoryBarrier()
  }

  private func processAndAppend48kTo16k(count48k: Int) -> Double? {
    guard count48k > 0, count48k <= Self.captureFrameSamples else { return nil }
    var level: Double?
    scratch48k.withUnsafeMutableBufferPointer { buf48 in
      popRingSamples(buf48.baseAddress!, count: count48k)
      dspState.processInPlace(samples: buf48.baseAddress!, count: count48k)
      let outCount = count48k / 3 // 960 -> 320; partial rem -> rem/3 (<= 0.04ms remainder)
      guard outCount > 0 else { return }
      scratch16k.withUnsafeMutableBufferPointer { buf16 in
        for i in 0..<outCount {
          buf16[i] = Int16((Int32(buf48[i * 3]) + Int32(buf48[i * 3 + 1]) + Int32(buf48[i * 3 + 2])) / 3)
        }
        level = Self.calcYiweiLevel(samples: buf16.baseAddress!, count: outCount)
        pcm16Buffer.append(contentsOf: UnsafeBufferPointer(start: buf16.baseAddress!, count: outCount))
      }
    }
    return level
  }

  private func drainRingOnMicQueue(flushPartial: Bool) {
    guard let handler = queueChunkHandler else { return }
    var emittedFullChunk = false, latest20msLevel: Double?

    while true {
      OSMemoryBarrier()
      if Int(rtCtx.pointee.writePos &- rtCtx.pointee.readPos) < Self.captureFrameSamples { break }
      if let lvl = processAndAppend48kTo16k(count48k: Self.captureFrameSamples) { latest20msLevel = lvl }
      while pcm16Buffer.count >= Self.frameSamples {
        let slice = Array(pcm16Buffer.prefix(Self.frameSamples))
        pcm16Buffer.removeFirst(Self.frameSamples)
        emitPcmSlice(slice, handler: handler)
        emittedFullChunk = true; lastMeterEmitUptime = ProcessInfo.processInfo.systemUptime
      }
    }

    if flushPartial {
      OSMemoryBarrier()
      let rem = Int(rtCtx.pointee.writePos &- rtCtx.pointee.readPos)
      if rem > 0 && rem < Self.captureFrameSamples { _ = processAndAppend48kTo16k(count48k: rem) }
      if !pcm16Buffer.isEmpty {
        let tail = pcm16Buffer; pcm16Buffer.removeAll(keepingCapacity: true)
        emitPcmSlice(tail, handler: handler)
      }
      return
    }

    if !emittedFullChunk, let lvl = latest20msLevel {
      let nowUptime = ProcessInfo.processInfo.systemUptime
      if nowUptime - lastMeterEmitUptime >= Self.meterIntervalSec {
        lastMeterEmitUptime = nowUptime
        handler([
          "pcm16leBase64": "", "sampleRate": Int(Self.targetSampleRate),
          "rmsLevel": lvl, "elapsedMs": Int(Date().timeIntervalSince(startedAt) * 1000), "meterOnly": true,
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

  /// 1:1 `Yiwei_C` `yw__audio_calc_level` (`yw_audio_cap.c:565-600`) normalized to `0.0...1.0`.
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

  // MARK: - Session Interruption / Route Change / Media Reset Recovery (1:1 AFStreamAudioEngine.m:650-780)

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

  private func handleInterruptionOnQueue(_ note: Notification) {
    guard desiredCapturing, let raw = note.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt,
          let type = AVAudioSession.InterruptionType(rawValue: raw) else { return }
    sessionActivated = false
    if type == .began { teardownUnitAndDrainOnQueue(flushTail: false) }
    else if type == .ended { rebuildPipelineIfDesiredOnQueue() }
  }

  private func handleRouteChangeOnQueue(_ note: Notification) {
    guard desiredCapturing else { return }
    let reason = AVAudioSession.RouteChangeReason(rawValue: (note.userInfo?[AVAudioSessionRouteChangeReasonKey] as? UInt) ?? 0) ?? .unknown
    let unitAlive = rtCtx.pointee.running != 0 && rtCtx.pointee.unit != nil, s = AVAudioSession.sharedInstance()
    if reason == .categoryChange && unitAlive && sessionActivated
      && s.category == .playAndRecord && s.categoryOptions == Self.desiredSessionOptions { return }
    let switched = (reason == .oldDeviceUnavailable || reason == .newDeviceAvailable || reason == .override || reason == .categoryChange)
    if !unitAlive || switched { rebuildPipelineIfDesiredOnQueue() }
  }

  private func handleMediaServicesResetOnQueue() {
    guard desiredCapturing else { return }
    sessionActivated = false; teardownUnitAndDrainOnQueue(flushTail: false); rebuildPipelineIfDesiredOnQueue()
  }

  private func rebuildPipelineIfDesiredOnQueue() {
    guard desiredCapturing, let onChunk = activeChunkHandler else { return }
    teardownUnitAndDrainOnQueue(flushTail: false)
    do { try configureAndActivateSessionOnQueue(); try startAudioUnitPipelineOnQueue(onChunk: onChunk) }
    catch { sessionActivated = false }
  }
}

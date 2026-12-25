import AudioToolbox
import AVFoundation
import Darwin
import Flutter
import Foundation
import os.log

private let kBfMicSampleRate48k: Double = 48000.0
private let kBfMicFrame48kSamples: Int = 960
private let kBfMicRenderBufFrames: UInt32 = 4096
private let kBfMicRingCap: UInt32 = 16384
private let kBfMicRingMask: UInt32 = 16383
private let kBfMicDspHpfAlpha: Float = 0.9896365

/// Plain scalar RT counters (0 Swift class capture, 0 ARC, 0 locks, 0 alloc, 0 log in RT callbacks).
private struct MicRtCounters {
  var overflowed: Int32 = 0, lastRenderStatus: Int32 = 0, rawPeak: Int32 = 0
  var writePos: UInt32 = 0, readPos: UInt32 = 0, cbCount: UInt32 = 0, outCbCount: UInt32 = 0
  var renderErrCount: UInt32 = 0, zeroFramesCount: UInt32 = 0, framesWritten: UInt32 = 0, overflowCount: UInt32 = 0
}
private struct MicRtContext {
  var unit: AudioComponentInstance?
  var signalSourceRaw: UnsafeMutableRawPointer?
  var running: Int32
  var rt: MicRtCounters
  var renderBuf: UnsafeMutablePointer<Int16>
  var ring: UnsafeMutablePointer<Int16>
}
@_silgen_name("dispatch_source_merge_data")
private func bfDispatchSourceMergeData(_ source: UnsafeMutableRawPointer, _ value: UInt)

private func bfMicZeroOutputCallback(
  inRefCon: UnsafeMutableRawPointer, ioActionFlags: UnsafeMutablePointer<AudioUnitRenderActionFlags>,
  inTimeStamp: UnsafePointer<AudioTimeStamp>, inBusNumber: UInt32, inNumberFrames: UInt32, ioData: UnsafeMutablePointer<AudioBufferList>?
) -> OSStatus {
  inRefCon.assumingMemoryBound(to: MicRtContext.self).pointee.rt.outCbCount &+= 1
  if let ablPtr = ioData {
    let bufs = UnsafeMutableRawPointer(ablPtr).advanced(by: MemoryLayout<AudioBufferList>.offset(of: \.mBuffers)!).assumingMemoryBound(to: AudioBuffer.self)
    for i in 0..<Int(ablPtr.pointee.mNumberBuffers) {
      if let data = bufs[i].mData, bufs[i].mDataByteSize > 0 { memset(data, 0, Int(bufs[i].mDataByteSize)) }
    }
  }
  ioActionFlags.pointee.insert(.unitRenderAction_OutputIsSilence)
  return noErr
}

private func bfMicInputCallback(
  inRefCon: UnsafeMutableRawPointer, ioActionFlags: UnsafeMutablePointer<AudioUnitRenderActionFlags>,
  inTimeStamp: UnsafePointer<AudioTimeStamp>, inBusNumber: UInt32, inNumberFrames: UInt32, ioData: UnsafeMutablePointer<AudioBufferList>?
) -> OSStatus {
  let ctx = inRefCon.assumingMemoryBound(to: MicRtContext.self)
  ctx.pointee.rt.cbCount &+= 1
  OSMemoryBarrier()
  guard ctx.pointee.running != 0, let unit = ctx.pointee.unit, inNumberFrames > 0, inNumberFrames <= kBfMicRenderBufFrames else { return noErr }
  var abl = AudioBufferList(mNumberBuffers: 1, mBuffers: AudioBuffer(mNumberChannels: 1, mDataByteSize: inNumberFrames &* UInt32(MemoryLayout<Int16>.size), mData: UnsafeMutableRawPointer(ctx.pointee.renderBuf)))
  let status = AudioUnitRender(unit, ioActionFlags, inTimeStamp, inBusNumber, inNumberFrames, &abl)
  if status != noErr { ctx.pointee.rt.renderErrCount &+= 1; ctx.pointee.rt.lastRenderStatus = Int32(status); return status }
  let rendered = min(inNumberFrames, abl.mBuffers.mDataByteSize / UInt32(MemoryLayout<Int16>.size))
  if rendered == 0 { ctx.pointee.rt.zeroFramesCount &+= 1; return noErr }
  let w = ctx.pointee.rt.writePos
  OSMemoryBarrier()
  if rendered > (kBfMicRingCap &- (w &- ctx.pointee.rt.readPos)) {
    ctx.pointee.rt.overflowed = 1
    ctx.pointee.rt.overflowCount &+= 1
    OSMemoryBarrier()
    return noErr
  }
  let idx = Int(w & kBfMicRingMask), countInt = Int(rendered), buf = ctx.pointee.renderBuf
  var peak = ctx.pointee.rt.rawPeak
  for i in 0..<countInt {
    let s = Int32(buf[i])
    let a = s < 0 ? -s : s
    if a > peak { peak = a }
  }
  ctx.pointee.rt.rawPeak = peak
  ctx.pointee.rt.framesWritten &+= rendered
  let first = min(countInt, Int(kBfMicRingCap) - idx)
  ctx.pointee.ring.advanced(by: idx).update(from: buf, count: first)
  if countInt > first { ctx.pointee.ring.update(from: buf.advanced(by: first), count: countInt - first) }
  OSMemoryBarrier()
  ctx.pointee.rt.writePos = w &+ rendered
  OSMemoryBarrier()
  if let rawSrc = ctx.pointee.signalSourceRaw { bfDispatchSourceMergeData(rawSrc, 1) }
  return noErr
}

@discardableResult
private func setAuProp<T>(_ unit: AudioComponentInstance, _ prop: AudioUnitPropertyID, _ scope: AudioUnitScope, _ elem: AudioUnitElement, _ value: T) -> OSStatus {
  var v = value
  return withUnsafePointer(to: &v) { AudioUnitSetProperty(unit, prop, scope, elem, $0, UInt32(MemoryLayout<T>.size)) }
}

/// Native iOS 16kHz/16-bit mono PCM recorder bridge (`BF-679` / `BF-718` / `BF-736`).
final class BfAudioRecordBridge: NSObject, FlutterPlugin, FlutterStreamHandler {
  static let channelName = "botflow.native/audio_record"
  static let eventsChannelName = "botflow.native/audio_record/events"
  private static let outputSampleRate16k = 16000, chunkSamples16k = 320
  private static let desiredSessionOptions: AVAudioSession.CategoryOptions = [.defaultToSpeaker, .allowBluetoothA2DP]
  private static var sharedInstance: BfAudioRecordBridge?
  private let lifecycleQueue = DispatchQueue(label: "io.botflow.portable.mic.lifecycle", qos: .userInitiated)
  private let micQueue = DispatchQueue(label: "io.botflow.portable.mic.dsp", qos: .userInitiated)
  private let diagQueue = DispatchQueue(label: "io.botflow.portable.mic.diag", qos: .utility)
  private let rtCtx: UnsafeMutablePointer<MicRtContext>
  private lazy var diagFileUrl: URL? = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask).first?.appendingPathComponent("bf_voice_diag.log")
  private var signalSource: DispatchSourceUserDataAdd?
  private var sessionObservers: [NSObjectProtocol] = []
  private var isRecording = false, sessionActivated = false, desiredEnableOsNs = true, useFast48kPath = true
  private var lifecycleGen: UInt64 = 0, activeReqSeq: UInt64 = 0, mainEmitGen: UInt64 = 0, mainStartReqSeq: UInt64 = 0
  private var emittedChunks: UInt32 = 0, mainSent: UInt32 = 0, nilSinkDrops: UInt32 = 0, genDrops: UInt32 = 0
  private var activeSampleRate: Double = kBfMicSampleRate48k, rmsPeak: Double = 0.0
  private var hpfAlpha: Float = kBfMicDspHpfAlpha, hpfPrevX: Float = 0.0, hpfPrevY: Float = 0.0
  private var dspRawBuf = [Int16](repeating: 0, count: kBfMicFrame48kSamples)
  private var dspFloatBuf = [Float](repeating: 0.0, count: kBfMicFrame48kSamples)
  private let resampler = BfPolyphaseSincResampler(targetSampleRate: Double(outputSampleRate16k))
  private var pending16k: [Int16] = []
  private var eventSink: FlutterEventSink?
  override init() {
    let renderBuf = UnsafeMutablePointer<Int16>.allocate(capacity: Int(kBfMicRenderBufFrames))
    renderBuf.initialize(repeating: 0, count: Int(kBfMicRenderBufFrames))
    let ring = UnsafeMutablePointer<Int16>.allocate(capacity: Int(kBfMicRingCap))
    ring.initialize(repeating: 0, count: Int(kBfMicRingCap))
    let ctx = UnsafeMutablePointer<MicRtContext>.allocate(capacity: 1)
    ctx.initialize(to: MicRtContext(unit: nil, signalSourceRaw: nil, running: 0, rt: MicRtCounters(), renderBuf: renderBuf, ring: ring))
    self.rtCtx = ctx
    super.init()
    self.pending16k.reserveCapacity(4096)
  }
  deinit {
    if rtCtx.pointee.unit != nil { teardownUnitOnLifecycleQueue(flushTail: false) }
    rtCtx.pointee.renderBuf.deinitialize(count: Int(kBfMicRenderBufFrames)); rtCtx.pointee.renderBuf.deallocate()
    rtCtx.pointee.ring.deinitialize(count: Int(kBfMicRingCap)); rtCtx.pointee.ring.deallocate()
    rtCtx.deinitialize(count: 1); rtCtx.deallocate()
  }
  private static func utcMsNow() -> String {
    var tv = timeval()
    gettimeofday(&tv, nil)
    var sec = tv.tv_sec, tmv = tm()
    gmtime_r(&sec, &tmv)
    return String(format: "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec, Int(tv.tv_usec / 1000))
  }
  private func diagLog(_ tag: String, _ msg: String) {
    let line = "[\(Self.utcMsNow())] [BfVoiceDiag/\(tag)] \(msg)"
    os_log("%{public}@", type: .default, line)
    guard let url = diagFileUrl, let data = (line + "\n").data(using: .utf8) else { return }
    diagQueue.async {
      let fm = FileManager.default
      if let fh = try? FileHandle(forWritingTo: url) {
        fh.seekToEndOfFile()
        fh.write(data)
        fh.closeFile()
      } else { try? data.write(to: url, options: .atomic) }
      if let sz = (try? fm.attributesOfItem(atPath: url.path))?[.size] as? Int, sz > 32768, let full = try? Data(contentsOf: url) {
        var slice = full.subdata(in: max(0, full.count - 16384)..<full.count)
        if let nl = slice.firstIndex(of: 0x0A), nl + 1 < slice.count { slice = slice.subdata(in: (nl + 1)..<slice.count) }
        try? slice.write(to: url, options: .atomic)
      }
    }
  }
  private func logMicStatOnMicQueue(reason: String) {
    OSMemoryBarrier()
    let c = rtCtx.pointee.rt, em = emittedChunks, rp = rmsPeak, fast = useFast48kPath ? 1 : 0
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      self.diagLog("STAT", "\(reason) fast48k=\(fast) cb=\(c.cbCount) outCb=\(c.outCbCount) renderErr=\(c.renderErrCount) lastRenderSt=\(c.lastRenderStatus) zeroFr=\(c.zeroFramesCount) written=\(c.framesWritten) ovf=\(c.overflowCount) rawPeak=\(c.rawPeak) emitted=\(em) rmsPeak=\(String(format: "%.4f", rp)) sent=\(self.mainSent) nilDrops=\(self.nilSinkDrops) genDrops=\(self.genDrops)")
    }
  }
  static func register(with registrar: FlutterPluginRegistrar) {
    let instance = BfAudioRecordBridge()
    sharedInstance = instance
    registrar.addMethodCallDelegate(instance, channel: FlutterMethodChannel(name: channelName, binaryMessenger: registrar.messenger()))
    FlutterEventChannel(name: eventsChannelName, binaryMessenger: registrar.messenger()).setStreamHandler(instance)
  }
  static func shutdownShared(completion: (() -> Void)? = nil) {
    guard let instance = sharedInstance else { completion?(); return }
    instance.stopCaptureAsync(flushTail: false, completion: completion)
  }
  func handle(_ call: FlutterMethodCall, result: @escaping FlutterResult) {
    switch call.method {
    case "hasPermission": result(AVAudioSession.sharedInstance().recordPermission == .granted)
    case "requestPermission":
      let s = AVAudioSession.sharedInstance()
      if s.recordPermission == .undetermined { s.requestRecordPermission { ok in DispatchQueue.main.async { result(ok) } } }
      else { result(s.recordPermission == .granted) }
    case "start":
      mainStartReqSeq &+= 1
      let enableOsNs = ((call.arguments as? [String: Any])?["enable_os_ns"] as? Bool) ?? true
      startCaptureAsync(enableOsNs: enableOsNs, reqSeq: mainStartReqSeq, result: result)
    case "stop": stopCaptureAsync(flushTail: true) { result(nil) }
    case "diagLog":
      if let msg = call.arguments as? String, !msg.isEmpty { diagLog("DART", msg) }
      result(nil)
    default: result(FlutterMethodNotImplemented)
    }
  }
  func onListen(withArguments arguments: Any?, eventSink events: @escaping FlutterEventSink) -> FlutterError? {
    let hadSink = eventSink != nil
    eventSink = events
    diagLog("CHAN", "onListen hadSink=\(hadSink ? 1 : 0) mainEmitGen=\(mainEmitGen) reqSeq=\(mainStartReqSeq)")
    return nil
  }
  func onCancel(withArguments arguments: Any?) -> FlutterError? {
    let hadSink = eventSink != nil
    diagLog("CHAN", "onCancel hadSink=\(hadSink ? 1 : 0) mainEmitGen=\(mainEmitGen) reqSeq=\(mainStartReqSeq)")
    guard hadSink else { return nil }
    eventSink = nil
    mainEmitGen &+= 1
    stopCaptureAsync(flushTail: false, maxReqSeq: mainStartReqSeq, completion: nil)
    return nil
  }
  private func replyMain(_ result: @escaping FlutterResult, _ value: Any?) { DispatchQueue.main.async { result(value) } }
  private func startCaptureAsync(enableOsNs: Bool, reqSeq: UInt64, result: @escaping FlutterResult) {
    let perm = AVAudioSession.sharedInstance().recordPermission
    guard perm == .granted else {
      diagLog("START", "reqSeq=\(reqSeq) osNs=\(enableOsNs ? 1 : 0) perm=\(perm.rawValue) isRec=0 err=ERR_PERM_DENIED")
      replyMain(result, FlutterError(code: "ERR_PERM_DENIED", message: "未授予麦克风权限，请在系统设置中开启 BotFlow 麦克风访问", details: nil))
      return
    }
    lifecycleQueue.async { [weak self] in
      guard let self = self else { DispatchQueue.main.async { result(nil) }; return }
      self.diagLog("START", "reqSeq=\(reqSeq) osNs=\(enableOsNs ? 1 : 0) perm=\(perm.rawValue) isRec=\(self.isRecording ? 1 : 0)")
      if self.isRecording { self.replyMain(result, nil); return }
      self.activeReqSeq = reqSeq
      self.desiredEnableOsNs = enableOsNs
      self.lifecycleGen &+= 1
      let activeGen = self.lifecycleGen
      DispatchQueue.main.async { [weak self] in
        guard let self = self else { return }
        self.mainEmitGen = activeGen
        self.mainSent = 0
        self.nilSinkDrops = 0
        self.genDrops = 0
      }
      do { try self.configureAndActivateSessionOnQueue() } catch {
        self.diagLog("SESS", "err=\(error.localizedDescription)")
        self.replyMain(result, FlutterError(code: "ERR_AUDIO_SESSION", message: "无法激活系统音频会话：\(error.localizedDescription)", details: nil))
        return
      }
      self.registerSessionObserversOnQueue()
      if self.startAudioUnitPipelineOnQueue(activeGen: activeGen) {
        self.isRecording = true
        self.replyMain(result, nil)
        return
      }
      self.removeSessionObserversOnQueue()
      self.deactivateSessionToPlaybackOnQueue()
      self.replyMain(result, FlutterError(code: "ERR_START_FAILED", message: "未检测到可用麦克风设备或启动失败", details: nil))
    }
  }
  private func stopCaptureAsync(flushTail: Bool, maxReqSeq: UInt64? = nil, completion: (() -> Void)?) {
    lifecycleQueue.async { [weak self] in
      guard let self = self else { if let done = completion { DispatchQueue.main.async { done() } }; return }
      let maxStr = maxReqSeq.map(String.init) ?? "nil"
      if let limit = maxReqSeq, (!self.isRecording && self.rtCtx.pointee.unit == nil) || self.activeReqSeq > limit {
        self.diagLog("STOP", "skip flush=\(flushTail ? 1 : 0) maxReq=\(maxStr) wasRec=\(self.isRecording ? 1 : 0) activeReq=\(self.activeReqSeq)")
        if let done = completion { DispatchQueue.main.async { done() } }
        return
      }
      let wasRecording = self.isRecording
      self.isRecording = false
      self.lifecycleGen &+= 1
      let nextGen = self.lifecycleGen
      self.removeSessionObserversOnQueue()
      if wasRecording || self.rtCtx.pointee.unit != nil { self.teardownUnitOnLifecycleQueue(flushTail: flushTail) }
      self.deactivateSessionToPlaybackOnQueue()
      DispatchQueue.main.async { [weak self] in
        if let self = self {
          self.mainEmitGen = nextGen
          self.diagLog("STOP", "flush=\(flushTail ? 1 : 0) maxReq=\(maxStr) wasRec=\(wasRecording ? 1 : 0) gen=\(nextGen) mainGen=\(self.mainEmitGen)")
        }
        completion?()
      }
    }
  }
  private func isSessionMatchingDesiredOnQueue(_ session: AVAudioSession) -> Bool {
    sessionActivated && session.category == .playAndRecord && session.categoryOptions == Self.desiredSessionOptions
  }
  private func configureAndActivateSessionOnQueue() throws {
    let s = AVAudioSession.sharedInstance()
    if !isSessionMatchingDesiredOnQueue(s) {
      try s.setCategory(.playAndRecord, mode: .default, options: Self.desiredSessionOptions)
      try? s.setPreferredSampleRate(kBfMicSampleRate48k)
      try? s.setPreferredIOBufferDuration(0.010)
      try s.setActive(true)
      sessionActivated = true
    }
    let inPort = s.currentRoute.inputs.first?.portType.rawValue ?? "none"
    diagLog("SESS", "cat=\(s.category.rawValue) mode=\(s.mode.rawValue) opts=\(s.categoryOptions.rawValue) sr=\(Int(s.sampleRate)) ioDur=\(String(format: "%.4f", s.ioBufferDuration)) inPort=\(inPort) inCh=\(s.inputNumberOfChannels)")
  }
  private func deactivateSessionToPlaybackOnQueue() {
    let s = AVAudioSession.sharedInstance(), wasActive = sessionActivated
    sessionActivated = false
    if wasActive || s.category == .playAndRecord { try? s.setCategory(.playback, mode: .default, options: []) }
    if wasActive { try? s.setActive(false, options: .notifyOthersOnDeactivation) }
  }
  private func startAudioUnitPipelineOnQueue(activeGen: UInt64) -> Bool {
    let source = DispatchSource.makeUserDataAddSource(queue: micQueue)
    source.setEventHandler { [weak self] in self?.drainRingOnMicQueue(flushPartial: false, emitGen: activeGen) }
    signalSource = source
    rtCtx.pointee.signalSourceRaw = Unmanaged.passUnretained(source).toOpaque()
    OSMemoryBarrier()
    source.resume()
    let attempts: [(Bool, Bool, StaticString)] = desiredEnableOsNs ? [
      (true, true, "%%%%01CLI_ASR/6/MIC_START(l): src=vpio bus0=2 agc=0 chunk=320 os_ns=1 sr=%.0f"),
      (true, false, "%%%%01CLI_ASR/6/MIC_START(l): src=vpio bus0=1 agc=0 chunk=320 os_ns=1 sr=%.0f"),
      (false, false, "%%%%01CLI_ASR/6/MIC_START(l): src=remote_io chunk=320 os_ns=0 sr=%.0f fallback=vpio_failed"),
    ] : [(false, false, "%%%%01CLI_ASR/6/MIC_START(l): src=remote_io chunk=320 os_ns=0 sr=%.0f")]
    for (useVpio, stereoBus0, fmt) in attempts {
      resetRingState()
      if let sr = tryStartUnitOnQueue(useVoiceProcessing: useVpio, preferStereoBus0: stereoBus0) {
        os_log(fmt, type: .info, sr)
        return true
      }
    }
    rtCtx.pointee.signalSourceRaw = nil; OSMemoryBarrier()
    source.cancel(); signalSource = nil
    return false
  }
  private func queryActualSampleRate(_ unit: AudioComponentInstance) -> Double {
    var asbd = AudioStreamBasicDescription(), size = UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
    if AudioUnitGetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &asbd, &size) == noErr,
      asbd.mSampleRate.isFinite, asbd.mSampleRate >= 8000.0, asbd.mSampleRate <= 192000.0 { return asbd.mSampleRate }
    let sr = AVAudioSession.sharedInstance().sampleRate
    return (sr.isFinite && sr >= 8000.0 && sr <= 192000.0) ? sr : kBfMicSampleRate48k
  }
  private func tryStartUnitOnQueue(useVoiceProcessing: Bool, preferStereoBus0: Bool) -> Double? {
    let bus0Ch = useVoiceProcessing ? (preferStereoBus0 ? 2 : 1) : 0
    var cfgOk = false, initSt: OSStatus = -1, startSt: OSStatus = -1, actualRate = 0.0
    defer { diagLog("UNIT", "useVpio=\(useVoiceProcessing ? 1 : 0) bus0=\(bus0Ch) cfgOk=\(cfgOk ? 1 : 0) initSt=\(initSt) actualSr=\(Int(actualRate)) startSt=\(startSt)") }
    var desc = AudioComponentDescription(componentType: kAudioUnitType_Output, componentSubType: useVoiceProcessing ? kAudioUnitSubType_VoiceProcessingIO : kAudioUnitSubType_RemoteIO, componentManufacturer: kAudioUnitManufacturer_Apple, componentFlags: 0, componentFlagsMask: 0)
    guard let comp = AudioComponentFindNext(nil, &desc) else { return nil }
    var unitOpt: AudioComponentInstance?
    guard AudioComponentInstanceNew(comp, &unitOpt) == noErr, let unit = unitOpt else { return nil }
    cfgOk = configureAudioUnit(unit: unit, useVoiceProcessing: useVoiceProcessing, preferStereoBus0: preferStereoBus0)
    if cfgOk {
      initSt = AudioUnitInitialize(unit)
      if initSt == noErr {
        actualRate = queryActualSampleRate(unit)
        micQueue.sync { self.configureDspOnMicQueue(sampleRate: actualRate) }
        rtCtx.pointee.unit = unit
        rtCtx.pointee.running = 1
        OSMemoryBarrier()
        startSt = AudioOutputUnitStart(unit)
        if startSt == noErr { return actualRate }
        rtCtx.pointee.running = 0
        OSMemoryBarrier()
        AudioUnitUninitialize(unit)
      }
    }
    rtCtx.pointee.unit = nil
    AudioComponentInstanceDispose(unit)
    return nil
  }
  private func makePcmS16Asbd(channels: UInt32) -> AudioStreamBasicDescription {
    let bpf = channels * UInt32(MemoryLayout<Int16>.size)
    return AudioStreamBasicDescription(mSampleRate: kBfMicSampleRate48k, mFormatID: kAudioFormatLinearPCM, mFormatFlags: kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked, mBytesPerPacket: bpf, mFramesPerPacket: 1, mBytesPerFrame: bpf, mChannelsPerFrame: channels, mBitsPerChannel: 16, mReserved: 0)
  }
  private func configureAudioUnit(unit: AudioComponentInstance, useVoiceProcessing: Bool, preferStereoBus0: Bool) -> Bool {
    guard setAuProp(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, UInt32(1)) == noErr,
      setAuProp(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, UInt32(useVoiceProcessing ? 1 : 0)) == noErr,
      setAuProp(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, makePcmS16Asbd(channels: 1)) == noErr else { return false }
    if useVoiceProcessing {
      let bus0Ok = (preferStereoBus0 && setAuProp(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, makePcmS16Asbd(channels: 2)) == noErr) || setAuProp(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, makePcmS16Asbd(channels: 1)) == noErr
      let outCb = AURenderCallbackStruct(inputProc: bfMicZeroOutputCallback, inputProcRefCon: UnsafeMutableRawPointer(rtCtx))
      guard bus0Ok, setAuProp(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, outCb) == noErr else { return false }
    }
    setAuProp(unit, kAudioUnitProperty_ShouldAllocateBuffer, kAudioUnitScope_Output, 1, UInt32(0))
    setAuProp(unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, kBfMicRenderBufFrames)
    let inCb = AURenderCallbackStruct(inputProc: bfMicInputCallback, inputProcRefCon: UnsafeMutableRawPointer(rtCtx))
    guard setAuProp(unit, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 0, inCb) == noErr else { return false }
    if useVoiceProcessing {
      setAuProp(unit, kAUVoiceIOProperty_BypassVoiceProcessing, kAudioUnitScope_Global, 0, UInt32(0))
      setAuProp(unit, kAUVoiceIOProperty_VoiceProcessingEnableAGC, kAudioUnitScope_Global, 0, UInt32(0))
      setAuProp(unit, kAUVoiceIOProperty_MuteOutput, kAudioUnitScope_Global, 0, UInt32(0))
      if #available(iOS 17.0, *) {
        setAuProp(unit, kAUVoiceIOProperty_OtherAudioDuckingConfiguration, kAudioUnitScope_Global, 0, AUVoiceIOOtherAudioDuckingConfiguration(mEnableAdvancedDucking: false, mDuckingLevel: .min))
      }
    }
    return true
  }
  private func teardownUnitOnLifecycleQueue(flushTail: Bool) {
    let emitGen = lifecycleGen &- 1
    rtCtx.pointee.running = 0; OSMemoryBarrier()
    if let unit = rtCtx.pointee.unit {
      _ = AudioOutputUnitStop(unit)
      _ = AudioUnitUninitialize(unit)
      _ = AudioComponentInstanceDispose(unit)
      rtCtx.pointee.unit = nil
    }
    rtCtx.pointee.signalSourceRaw = nil; OSMemoryBarrier()
    signalSource?.cancel(); signalSource = nil
    micQueue.sync {
      if flushTail { self.drainRingOnMicQueue(flushPartial: true, emitGen: emitGen) }
      else { self.resampler.reset(); self.pending16k.removeAll(keepingCapacity: false) }
      self.logMicStatOnMicQueue(reason: "stop")
    }
    resetRingState()
  }
  private func configureDspOnMicQueue(sampleRate: Double) {
    activeSampleRate = sampleRate
    useFast48kPath = abs(sampleRate - kBfMicSampleRate48k) < 1.0
    hpfAlpha = useFast48kPath ? kBfMicDspHpfAlpha : Float(exp(-2.0 * Double.pi * 80.0 / sampleRate))
    hpfPrevX = 0.0; hpfPrevY = 0.0
    emittedChunks = 0; rmsPeak = 0.0
    if !useFast48kPath { resampler.configure(srcRate: sampleRate) }
    pending16k.removeAll(keepingCapacity: true)
  }
  private func resetRingState() { rtCtx.pointee.rt = MicRtCounters(); OSMemoryBarrier() }
  private static func softLimit(_ v: Float) -> Float {
    guard v.isFinite else { return 0.0 }
    let av = abs(v)
    if av <= 0.90 { return v }
    let shaped = 0.90 + 0.08 * tanhf((av - 0.90) / 0.08)
    return v < 0.0 ? -shaped : shaped
  }
  private func processInputSamplesOnMicQueue(count: Int) {
    var prevX = hpfPrevX, prevY = hpfPrevY
    let alpha = hpfAlpha
    if useFast48kPath {
      for i in 0..<count {
        let x = Float(dspRawBuf[i]) * (1.0 / 32768.0), y = alpha * (prevY + x - prevX)
        prevX = x; prevY = y
        dspRawBuf[i] = Int16(lrintf(max(-32768.0, min(32767.0, Self.softLimit(y) * 32767.0))))
      }
      hpfPrevX = prevX; hpfPrevY = prevY
      let outCount = count / 3
      guard outCount > 0 else { return }
      pending16k.reserveCapacity(pending16k.count + outCount)
      for i in 0..<outCount {
        let b = i * 3, sum = Int32(dspRawBuf[b]) + Int32(dspRawBuf[b + 1]) + Int32(dspRawBuf[b + 2])
        pending16k.append(Int16(sum / 3))
      }
      return
    }
    for i in 0..<count {
      let x = Float(dspRawBuf[i]) * (1.0 / 32768.0), y = alpha * (prevY + x - prevX)
      prevX = x; prevY = y
      dspFloatBuf[i] = Self.softLimit(y)
    }
    hpfPrevX = prevX; hpfPrevY = prevY
    dspFloatBuf.withUnsafeBufferPointer { resampler.pushFloat32($0, count: count, srcRate: activeSampleRate, into: &pending16k) }
  }
  private func popRingSamplesOnMicQueue(count: Int) {
    let r = rtCtx.pointee.rt.readPos, idx = Int(r & kBfMicRingMask), first = min(count, Int(kBfMicRingCap) - idx)
    dspRawBuf.withUnsafeMutableBufferPointer { dst in
      guard let base = dst.baseAddress else { return }
      base.update(from: rtCtx.pointee.ring.advanced(by: idx), count: first)
      if count > first { base.advanced(by: first).update(from: rtCtx.pointee.ring, count: count - first) }
    }
    OSMemoryBarrier()
    rtCtx.pointee.rt.readPos = r &+ UInt32(count)
    OSMemoryBarrier()
  }
  private func drainRingOnMicQueue(flushPartial: Bool, emitGen: UInt64) {
    while true {
      OSMemoryBarrier()
      if Int(rtCtx.pointee.rt.writePos &- rtCtx.pointee.rt.readPos) < kBfMicFrame48kSamples { break }
      popRingSamplesOnMicQueue(count: kBfMicFrame48kSamples)
      processInputSamplesOnMicQueue(count: kBfMicFrame48kSamples)
      emitReadyChunksOnMicQueue(flushResidual: false, emitGen: emitGen)
    }
    if flushPartial {
      OSMemoryBarrier()
      let rem = min(Int(rtCtx.pointee.rt.writePos &- rtCtx.pointee.rt.readPos), kBfMicFrame48kSamples)
      if rem > 0 { popRingSamplesOnMicQueue(count: rem); processInputSamplesOnMicQueue(count: rem) }
      if !useFast48kPath { resampler.flush(into: &pending16k) }
      emitReadyChunksOnMicQueue(flushResidual: true, emitGen: emitGen)
    }
  }
  private func emitReadyChunksOnMicQueue(flushResidual: Bool, emitGen: UInt64) {
    let target = Self.chunkSamples16k
    var chunks: [(Data, Double)] = []
    while pending16k.count >= target {
      chunks.append(packChunk(Array(pending16k.prefix(target))))
      pending16k.removeFirst(target)
    }
    if flushResidual && !pending16k.isEmpty {
      chunks.append(packChunk(pending16k))
      pending16k.removeAll(keepingCapacity: true)
    }
    guard !chunks.isEmpty else { return }
    var hitPeriodicStat = false
    for (_, rms) in chunks {
      emittedChunks &+= 1
      if rms > rmsPeak { rmsPeak = rms }
      if emittedChunks % 25 == 0 { hitPeriodicStat = true }
    }
    let rate = Self.outputSampleRate16k
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      guard self.mainEmitGen == emitGen else { self.genDrops &+= UInt32(chunks.count); return }
      guard let sink = self.eventSink else { self.nilSinkDrops &+= UInt32(chunks.count); return }
      for (data, rms) in chunks {
        sink(["type": "pcm", "bytes": FlutterStandardTypedData(bytes: data), "rms": rms, "sample_rate": rate])
        self.mainSent &+= 1
      }
    }
    if hitPeriodicStat { logMicStatOnMicQueue(reason: "tick") }
  }
  private func packChunk(_ samples: [Int16]) -> (Data, Double) {
    var sumSq: Double = 0.0
    for s in samples { sumSq += Double(s) * Double(s) }
    return (samples.withUnsafeBytes { Data($0) }, min(1.0, sqrt(sumSq / (Double(max(1, samples.count)) * 32768.0 * 32768.0))))
  }
  private func registerSessionObserversOnQueue() {
    removeSessionObserversOnQueue()
    let nc = NotificationCenter.default, s = AVAudioSession.sharedInstance()
    sessionObservers = [
      nc.addObserver(forName: AVAudioSession.interruptionNotification, object: s, queue: nil) { [weak self] n in self?.lifecycleQueue.async { self?.handleInterruptionOnQueue(n) } },
      nc.addObserver(forName: AVAudioSession.routeChangeNotification, object: s, queue: nil) { [weak self] n in self?.lifecycleQueue.async { self?.handleRouteChangeOnQueue(n) } },
      nc.addObserver(forName: AVAudioSession.mediaServicesWereResetNotification, object: s, queue: nil) { [weak self] _ in
        self?.lifecycleQueue.async { self?.sessionActivated = false; self?.rebuildPipelineIfRecordingOnQueue() }
      },
    ]
  }
  private func removeSessionObserversOnQueue() {
    sessionObservers.forEach { NotificationCenter.default.removeObserver($0) }
    sessionObservers.removeAll()
  }
  private func handleInterruptionOnQueue(_ note: Notification) {
    guard isRecording, let raw = note.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt,
      let type = AVAudioSession.InterruptionType(rawValue: raw) else { return }
    diagLog("INTR", "type=\(type.rawValue)")
    if type == .began {
      sessionActivated = false
      if let unit = rtCtx.pointee.unit { rtCtx.pointee.running = 0; OSMemoryBarrier(); _ = AudioOutputUnitStop(unit) }
    } else if type == .ended {
      sessionActivated = false
      rebuildPipelineIfRecordingOnQueue()
    }
  }
  private func handleRouteChangeOnQueue(_ note: Notification) {
    guard isRecording, let raw = note.userInfo?[AVAudioSessionRouteChangeReasonKey] as? UInt,
      let reason = AVAudioSession.RouteChangeReason(rawValue: raw) else { return }
    let s = AVAudioSession.sharedInstance()
    let skipSelfEcho = reason == .categoryChange && rtCtx.pointee.running != 0 && rtCtx.pointee.unit != nil && isSessionMatchingDesiredOnQueue(s)
    let rebuilding = !skipSelfEcho && (reason == .newDeviceAvailable || reason == .oldDeviceUnavailable || reason == .categoryChange || reason == .override)
    diagLog("ROUTE", "reason=\(reason.rawValue) cat=\(s.category.rawValue) mode=\(s.mode.rawValue) opts=\(s.categoryOptions.rawValue) rebuilding=\(rebuilding ? 1 : 0)")
    if rebuilding { rebuildPipelineIfRecordingOnQueue() }
  }
  private func rebuildPipelineIfRecordingOnQueue() {
    guard isRecording else { return }
    let activeGen = lifecycleGen
    teardownUnitOnLifecycleQueue(flushTail: false)
    do { try configureAndActivateSessionOnQueue() } catch { diagLog("SESS", "rebuild_err=\(error.localizedDescription)"); return }
    _ = startAudioUnitPipelineOnQueue(activeGen: activeGen)
  }
}

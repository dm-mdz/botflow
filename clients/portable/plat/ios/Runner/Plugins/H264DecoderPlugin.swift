import CoreMedia
import CoreVideo
import Flutter
import Foundation
import VideoToolbox

/// Native hardware H.264 decoder plugin for channel `botflow.native/h264_decoder`.
/// Uses Apple VideoToolbox (`VTDecompressionSession`) decoding directly to BGRA
/// `CVPixelBuffer` exposed through `FlutterTexture` for low-latency rendering.
/// Returns `false` on decode errors so Dart can fall back to JPEG frames.
final class H264DecoderPlugin: NSObject, FlutterPlugin, FlutterTexture {
  static let channelName = "botflow.native/h264_decoder"

  private let textureRegistry: FlutterTextureRegistry
  private let decodeQueue = DispatchQueue(label: "com.botflow.portable.h264.decode")
  private let bufferLock = NSLock()

  private var textureId: Int64 = -1
  private var formatDescription: CMVideoFormatDescription?
  private var decompressionSession: VTDecompressionSession?
  private var latestPixelBuffer: CVPixelBuffer?
  private var configuredWidth: Int = 0
  private var configuredHeight: Int = 0
  private var lastDecodeStatus: OSStatus = noErr

  init(textureRegistry: FlutterTextureRegistry) {
    self.textureRegistry = textureRegistry
    super.init()
  }

  static func register(with registrar: FlutterPluginRegistrar) {
    let channel = FlutterMethodChannel(
      name: channelName,
      binaryMessenger: registrar.messenger()
    )
    let instance = H264DecoderPlugin(textureRegistry: registrar.textures())
    registrar.addMethodCallDelegate(instance, channel: channel)
  }

  // MARK: - FlutterTexture

  func copyPixelBuffer() -> Unmanaged<CVPixelBuffer>? {
    bufferLock.lock()
    defer { bufferLock.unlock() }
    guard let pixelBuffer = latestPixelBuffer else {
      return nil
    }
    return Unmanaged.passRetained(pixelBuffer)
  }

  // MARK: - FlutterPlugin

  func handle(_ call: FlutterMethodCall, result: @escaping FlutterResult) {
    switch call.method {
    case "init":
      guard let args = call.arguments as? [String: Any],
            let width = args["width"] as? Int,
            let height = args["height"] as? Int,
            let spsTyped = args["sps"] as? FlutterStandardTypedData,
            let ppsTyped = args["pps"] as? FlutterStandardTypedData,
            width > 0, height > 0 else {
        result(
          FlutterError(
            code: "ERR_INVALID_ARGS",
            message: "H.264 解码器初始化缺少有效 width/height/sps/pps 参数",
            details: nil
          )
        )
        return
      }
      decodeQueue.async { [weak self] in
        guard let self = self else {
          DispatchQueue.main.async { result(nil) }
          return
        }
        let initResult = self.initializeDecoder(
          width: width,
          height: height,
          spsRaw: spsTyped.data,
          ppsRaw: ppsTyped.data
        )
        DispatchQueue.main.async {
          switch initResult {
          case .success(let tid):
            result(["textureId": tid])
          case .failure(let err):
            result(
              FlutterError(
                code: err.code,
                message: err.message,
                details: nil
              )
            )
          }
        }
      }

    case "decodeFrame":
      guard let args = call.arguments as? [String: Any],
            let naluTyped = args["nalu"] as? FlutterStandardTypedData,
            let ptsUs = (args["ptsUs"] as? NSNumber)?.int64Value else {
        result(false)
        return
      }
      let seq = (args["seq"] as? NSNumber)?.intValue ?? 0
      decodeQueue.async { [weak self] in
        guard let self = self else {
          DispatchQueue.main.async { result(false) }
          return
        }
        let ok = self.decodeSingleAccessUnit(
          rawData: naluTyped.data,
          ptsUs: ptsUs,
          seq: seq
        )
        DispatchQueue.main.async {
          result(ok)
        }
      }

    case "flush":
      decodeQueue.async { [weak self] in
        if let session = self?.decompressionSession {
          VTDecompressionSessionWaitForAsynchronousFrames(session)
        }
        DispatchQueue.main.async { result(nil) }
      }

    case "release":
      decodeQueue.async { [weak self] in
        self?.teardownDecoderLocked()
        DispatchQueue.main.async { result(nil) }
      }

    default:
      result(FlutterMethodNotImplemented)
    }
  }

  // MARK: - VideoToolbox Lifecycle

  private struct DecoderError: Error {
    let code: String
    let message: String
  }

  private func initializeDecoder(
    width: Int,
    height: Int,
    spsRaw: Data,
    ppsRaw: Data
  ) -> Result<Int64, DecoderError> {
    teardownDecoderLocked()

    let sps = Self.stripAnnexBStartCode(spsRaw)
    let pps = Self.stripAnnexBStartCode(ppsRaw)
    guard !sps.isEmpty, !pps.isEmpty else {
      return .failure(DecoderError(code: "ERR_EMPTY_PARAM_SET", message: "SPS 或 PPS 为空"))
    }

    var formatDesc: CMVideoFormatDescription?
    let formatStatus: OSStatus = sps.withUnsafeBytes { spsBuf in
      pps.withUnsafeBytes { ppsBuf in
        guard let spsPtr = spsBuf.bindMemory(to: UInt8.self).baseAddress,
              let ppsPtr = ppsBuf.bindMemory(to: UInt8.self).baseAddress else {
          return kCMFormatDescriptionError_InvalidParameter
        }
        let paramPointers: [UnsafePointer<UInt8>] = [spsPtr, ppsPtr]
        let paramSizes: [Int] = [sps.count, pps.count]
        return CMVideoFormatDescriptionCreateFromH264ParameterSets(
          allocator: kCFAllocatorDefault,
          parameterSetCount: 2,
          parameterSetPointers: paramPointers,
          parameterSetSizes: paramSizes,
          nalUnitHeaderLength: 4,
          formatDescriptionOut: &formatDesc
        )
      }
    }

    guard formatStatus == noErr, let validFormatDesc = formatDesc else {
      return .failure(
        DecoderError(
          code: "ERR_FORMAT_DESC",
          message: "CMVideoFormatDescription 创建失败 (OSStatus=\(formatStatus))"
        )
      )
    }

    let destinationAttrs: [CFString: Any] = [
      kCVPixelBufferPixelFormatTypeKey: Int(kCVPixelFormatType_32BGRA),
      kCVPixelBufferWidthKey: width,
      kCVPixelBufferHeightKey: height,
      kCVPixelBufferIOSurfacePropertiesKey: [:] as [String: Any],
      kCVPixelBufferMetalCompatibilityKey: true,
    ]

    var callbackRecord = VTDecompressionOutputCallbackRecord(
      decompressionOutputCallback: { decompressionOutputRefCon, _, status, _, imageBuffer, _, _ in
        guard let refCon = decompressionOutputRefCon else { return }
        let plugin = Unmanaged<H264DecoderPlugin>.fromOpaque(refCon).takeUnretainedValue()
        plugin.handleDecodedOutput(status: status, imageBuffer: imageBuffer)
      },
      decompressionOutputRefCon: Unmanaged.passUnretained(self).toOpaque()
    )

    var session: VTDecompressionSession?
    let createStatus = VTDecompressionSessionCreate(
      allocator: kCFAllocatorDefault,
      formatDescription: validFormatDesc,
      decoderSpecification: nil,
      imageBufferAttributes: destinationAttrs as CFDictionary,
      outputCallback: &callbackRecord,
      decompressionSessionOut: &session
    )

    guard createStatus == noErr, let validSession = session else {
      return .failure(
        DecoderError(
          code: "ERR_VT_SESSION",
          message: "VTDecompressionSession 创建失败 (OSStatus=\(createStatus))"
        )
      )
    }

    VTSessionSetProperty(
      validSession,
      key: kVTDecompressionPropertyKey_RealTime,
      value: kCFBooleanTrue
    )

    let registeredId = textureRegistry.register(self)
    guard registeredId >= 0 else {
      VTDecompressionSessionInvalidate(validSession)
      return .failure(
        DecoderError(
          code: "ERR_TEXTURE_REGISTER",
          message: "FlutterTexture 注册失败"
        )
      )
    }

    self.formatDescription = validFormatDesc
    self.decompressionSession = validSession
    self.textureId = registeredId
    self.configuredWidth = width
    self.configuredHeight = height
    return .success(registeredId)
  }

  private func decodeSingleAccessUnit(rawData: Data, ptsUs: Int64, seq: Int) -> Bool {
    guard !rawData.isEmpty,
          let session = decompressionSession,
          let formatDesc = formatDescription else {
      return false
    }

    let avccPayload = Self.convertToAvccLengthPrefixed(rawData)
    guard !avccPayload.isEmpty else {
      return false
    }

    var blockBuffer: CMBlockBuffer?
    let allocStatus = CMBlockBufferCreateWithMemoryBlock(
      allocator: kCFAllocatorDefault,
      memoryBlock: nil,
      blockLength: avccPayload.count,
      blockAllocator: kCFAllocatorDefault,
      customBlockSource: nil,
      offsetToData: 0,
      dataLength: avccPayload.count,
      flags: 0,
      blockBufferOut: &blockBuffer
    )
    guard allocStatus == kCMBlockBufferNoErr, let validBlock = blockBuffer else {
      return false
    }

    let replaceStatus = avccPayload.withUnsafeBytes { rawBuf -> OSStatus in
      guard let base = rawBuf.baseAddress else {
        return kCMBlockBufferBadLengthParameterErr
      }
      return CMBlockBufferReplaceDataBytes(
        with: base,
        blockBuffer: validBlock,
        offsetIntoDestination: 0,
        dataLength: avccPayload.count
      )
    }
    guard replaceStatus == kCMBlockBufferNoErr else {
      return false
    }

    var timing = CMSampleTimingInfo(
      duration: CMTime.invalid,
      presentationTimeStamp: CMTime(value: ptsUs, timescale: 1_000_000),
      decodeTimeStamp: CMTime.invalid
    )
    var sampleSize = avccPayload.count
    var sampleBuffer: CMSampleBuffer?
    let sampleStatus = CMSampleBufferCreateReady(
      allocator: kCFAllocatorDefault,
      dataBuffer: validBlock,
      formatDescription: formatDesc,
      sampleCount: 1,
      sampleTimingEntryCount: 1,
      sampleTimingArray: &timing,
      sampleSizeEntryCount: 1,
      sampleSizeArray: &sampleSize,
      sampleBufferOut: &sampleBuffer
    )
    guard sampleStatus == noErr, let validSample = sampleBuffer else {
      return false
    }

    _ = seq
    lastDecodeStatus = noErr
    var infoFlags = VTDecodeInfoFlags()
    let decodeStatus = VTDecompressionSessionDecodeFrame(
      session,
      sampleBuffer: validSample,
      flags: [],
      frameRefcon: nil,
      infoFlagsOut: &infoFlags
    )

    if decodeStatus != noErr || lastDecodeStatus != noErr {
      return false
    }
    return true
  }

  private func handleDecodedOutput(status: OSStatus, imageBuffer: CVImageBuffer?) {
    lastDecodeStatus = status
    guard status == noErr, let pixelBuffer = imageBuffer else {
      return
    }
    bufferLock.lock()
    latestPixelBuffer = pixelBuffer
    let currentTextureId = textureId
    bufferLock.unlock()

    if currentTextureId >= 0 {
      DispatchQueue.main.async { [weak self] in
        self?.textureRegistry.textureFrameAvailable(currentTextureId)
      }
    }
  }

  private func teardownDecoderLocked() {
    if let session = decompressionSession {
      VTDecompressionSessionWaitForAsynchronousFrames(session)
      VTDecompressionSessionInvalidate(session)
      decompressionSession = nil
    }
    formatDescription = nil
    configuredWidth = 0
    configuredHeight = 0

    bufferLock.lock()
    latestPixelBuffer = nil
    let oldTextureId = textureId
    textureId = -1
    bufferLock.unlock()

    if oldTextureId >= 0 {
      DispatchQueue.main.async { [textureRegistry] in
        textureRegistry.unregisterTexture(oldTextureId)
      }
    }
  }

  // MARK: - Annex-B / AVCC Helpers

  private static func stripAnnexBStartCode(_ data: Data) -> Data {
    let bytes = [UInt8](data)
    if bytes.count >= 4 && bytes[0] == 0x00 && bytes[1] == 0x00 && bytes[2] == 0x00 && bytes[3] == 0x01 {
      return Data(bytes[4...])
    }
    if bytes.count >= 3 && bytes[0] == 0x00 && bytes[1] == 0x00 && bytes[2] == 0x01 {
      return Data(bytes[3...])
    }
    return data
  }

  /// Splits Annex-B bitstream into individual NALUs and repacks VCL NALUs in 4-byte
  /// big-endian AVCC length-prefixed format. If input is already AVCC length-prefixed,
  /// preserves it directly.
  private static func convertToAvccLengthPrefixed(_ raw: Data) -> Data {
    let bytes = [UInt8](raw)
    guard !bytes.isEmpty else { return Data() }

    let hasAnnexB = (bytes.count >= 4 && bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 0 && bytes[3] == 1)
      || (bytes.count >= 3 && bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 1)

    if !hasAnnexB {
      // Check if already valid 4-byte big-endian AVCC length prefix.
      if bytes.count > 4 {
        let declaredLen = (Int(bytes[0]) << 24)
          | (Int(bytes[1]) << 16)
          | (Int(bytes[2]) << 8)
          | Int(bytes[3])
        if declaredLen > 0 && declaredLen + 4 <= bytes.count {
          return raw
        }
      }
      // Single raw NALU without start code: wrap with 4-byte big-endian length.
      return wrapSingleNalu(bytes[0..<bytes.count])
    }

    var nalus: [ArraySlice<UInt8>] = []
    var idx = 0
    var naluStart = -1
    while idx < bytes.count {
      let startCodeLen: Int
      if idx + 3 < bytes.count && bytes[idx] == 0 && bytes[idx + 1] == 0 && bytes[idx + 2] == 0 && bytes[idx + 3] == 1 {
        startCodeLen = 4
      } else if idx + 2 < bytes.count && bytes[idx] == 0 && bytes[idx + 1] == 0 && bytes[idx + 2] == 1 {
        startCodeLen = 3
      } else {
        startCodeLen = 0
      }

      if startCodeLen > 0 {
        if naluStart >= 0 && naluStart < idx {
          nalus.append(bytes[naluStart..<idx])
        }
        idx += startCodeLen
        naluStart = idx
      } else {
        idx += 1
      }
    }
    if naluStart >= 0 && naluStart < bytes.count {
      nalus.append(bytes[naluStart..<bytes.count])
    }

    var out = Data()
    out.reserveCapacity(bytes.count + nalus.count * 4)
    for nalu in nalus {
      guard let header = nalu.first else { continue }
      let naluType = header & 0x1F
      // Skip SPS (7) and PPS (8) inside AVCC sample buffer; formatDescription owns them.
      if naluType == 7 || naluType == 8 {
        continue
      }
      out.append(wrapSingleNalu(nalu))
    }
    return out
  }

  private static func wrapSingleNalu(_ slice: ArraySlice<UInt8>) -> Data {
    var lenBE = UInt32(slice.count).bigEndian
    var chunk = Data(bytes: &lenBE, count: 4)
    chunk.append(contentsOf: slice)
    return chunk
  }
}

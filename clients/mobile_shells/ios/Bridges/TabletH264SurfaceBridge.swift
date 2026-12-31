import AVFoundation
import CoreMedia
import Foundation
import UIKit
import VideoToolbox

/// iPadOS native H.264 hardware decoder surface overlay (`VTDecompressionSession` +
/// `AVSampleBufferDisplayLayer`) reading `:41689` (`bf-media/1`) Annex-B frames.
/// Fails honestly (`false`, no opaque overlay attached) whenever primary credentials or
/// the `:41689` media stream cannot connect so WebView 2D canvas fallback stays visible.
final class TabletH264SurfaceBridge {
  static let mediaChannelPort: UInt16 = 41689
  static let mediaSubprotocol = "bf-media/1"

  private let secureStorage: TabletSecureStorageBridge
  private let decodeQueue = DispatchQueue(label: "com.botflow.tablet.h264.decode")
  private weak var containerView: UIView?
  private var overlayView: UIView?
  private var displayLayer: AVSampleBufferDisplayLayer?
  private var formatDesc: CMVideoFormatDescription?
  private var decompressionSession: VTDecompressionSession?
  private var wsSession: URLSession?
  private var wsTask: URLSessionWebSocketTask?
  private var cachedSps: Data?
  private var cachedPps: Data?
  private var attachedDeviceId: String?
  private var pendingRect: CGRect = .zero

  init(secureStorage: TabletSecureStorageBridge) {
    self.secureStorage = secureStorage
  }

  func attachContainerView(_ view: UIView) {
    self.containerView = view
  }

  /// Opens the `:41689` (`bf-media/1`) H.264 stream for `targetDeviceId` and mounts the
  /// hardware display layer only when a valid paired primary endpoint + token are present.
  /// Returns `false` without adding any overlay if stream setup fails.
  func attach(targetDeviceId: String, rect: CGRect) -> Bool {
    let trimmed = targetDeviceId.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !trimmed.isEmpty,
          containerView != nil,
          let mediaReq = buildMediaStreamRequest(targetDeviceId: trimmed) else {
      detach()
      return false
    }

    detach()
    attachedDeviceId = trimmed
    pendingRect = rect

    let session = URLSession(configuration: .ephemeral)
    let task = session.webSocketTask(with: mediaReq)
    wsSession = session
    wsTask = task
    task.resume()
    receiveNextMediaFrame(task: task, targetDeviceId: trimmed)
    return true
  }

  func updateBounds(rect: CGRect) {
    pendingRect = rect
    DispatchQueue.main.async { [weak self] in
      guard let self = self, let hostView = self.overlayView else { return }
      hostView.frame = rect
      self.displayLayer?.frame = hostView.bounds
    }
  }

  func detach() {
    attachedDeviceId = nil
    wsTask?.cancel(with: .goingAway, reason: nil)
    wsTask = nil
    wsSession?.invalidateAndCancel()
    wsSession = nil
    decodeQueue.async { [weak self] in
      guard let self = self else { return }
      if let session = self.decompressionSession {
        VTDecompressionSessionInvalidate(session)
        self.decompressionSession = nil
      }
      self.formatDesc = nil
      self.cachedSps = nil
      self.cachedPps = nil
    }
    DispatchQueue.main.async { [weak self] in
      self?.displayLayer?.flushAndRemoveImage()
      self?.displayLayer?.removeFromSuperlayer()
      self?.displayLayer = nil
      self?.overlayView?.removeFromSuperview()
      self?.overlayView = nil
    }
  }

  private func buildMediaStreamRequest(targetDeviceId: String) -> URLRequest? {
    guard let rawMeta = secureStorage.readString(key: "bf_paired_primary_v1"),
          let token = secureStorage.readString(key: "bf_auth_token"),
          !token.isEmpty,
          let data = rawMeta.data(using: .utf8),
          let meta = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
          let apiBase = meta["apiBaseUrl"] as? String,
          let baseUrl = URL(string: apiBase),
          let host = baseUrl.host, !host.isEmpty else {
      return nil
    }
    var comps = URLComponents()
    comps.scheme = baseUrl.scheme?.lowercased() == "https" ? "wss" : "ws"
    comps.host = host
    comps.port = Int(Self.mediaChannelPort)
    comps.path = "/media/h264"
    comps.queryItems = [URLQueryItem(name: "target_device_id", value: targetDeviceId)]
    guard let url = comps.url else { return nil }
    var req = URLRequest(url: url)
    req.setValue(Self.mediaSubprotocol, forHTTPHeaderField: "Sec-WebSocket-Protocol")
    req.setValue("Bearer \(token)", forHTTPHeaderField: "Authorization")
    return req
  }

  private func receiveNextMediaFrame(task: URLSessionWebSocketTask, targetDeviceId: String) {
    task.receive { [weak self] result in
      guard let self = self, self.attachedDeviceId == targetDeviceId else { return }
      switch result {
      case .success(let message):
        if case .data(let payload) = message, !payload.isEmpty {
          self.decodeQueue.async { [weak self] in
            self?.handleAnnexBAccessUnit(payload)
          }
        }
        self.receiveNextMediaFrame(task: task, targetDeviceId: targetDeviceId)
      case .failure:
        // Stream failed or closed: remove native overlay so WebView 2D canvas fallback stays visible.
        self.detach()
      }
    }
  }

  private func ensureOverlayMounted() {
    DispatchQueue.main.async { [weak self] in
      guard let self = self,
            self.attachedDeviceId != nil,
            self.overlayView == nil,
            let container = self.containerView else {
        return
      }
      let hostView = UIView(frame: self.pendingRect)
      hostView.isUserInteractionEnabled = false
      hostView.backgroundColor = .clear
      let layer = AVSampleBufferDisplayLayer()
      layer.frame = hostView.bounds
      layer.videoGravity = .resizeAspect
      hostView.layer.addSublayer(layer)
      container.addSubview(hostView)
      self.overlayView = hostView
      self.displayLayer = layer
    }
  }

  private func handleAnnexBAccessUnit(_ annexB: Data) {
    let nalus = Self.splitAnnexBNalus(annexB)
    for nalu in nalus {
      guard let firstByte = nalu.first else { continue }
      let naluType = firstByte & 0x1F
      if naluType == 7 {
        cachedSps = nalu
        rebuildDecoderIfReady()
      } else if naluType == 8 {
        cachedPps = nalu
        rebuildDecoderIfReady()
      } else if naluType == 1 || naluType == 5 {
        enqueueAvccNalu(nalu)
      }
    }
  }

  private func rebuildDecoderIfReady() {
    guard let sps = cachedSps, let pps = cachedPps else { return }
    var desc: CMVideoFormatDescription?
    let status: OSStatus = sps.withUnsafeBytes { spsPtr in
      pps.withUnsafeBytes { ppsPtr in
        guard let spsBase = spsPtr.baseAddress?.assumingMemoryBound(to: UInt8.self),
              let ppsBase = ppsPtr.baseAddress?.assumingMemoryBound(to: UInt8.self) else {
          return -1
        }
        let paramPointers: [UnsafePointer<UInt8>] = [spsBase, ppsBase]
        let paramSizes: [Int] = [sps.count, pps.count]
        return CMVideoFormatDescriptionCreateFromH264ParameterSets(
          allocator: kCFAllocatorDefault,
          parameterSetCount: 2,
          parameterSetPointers: paramPointers,
          parameterSetSizes: paramSizes,
          nalUnitHeaderLength: 4,
          formatDescriptionOut: &desc
        )
      }
    }
    guard status == noErr, let validDesc = desc else { return }
    formatDesc = validDesc
    if let old = decompressionSession {
      VTDecompressionSessionInvalidate(old)
      decompressionSession = nil
    }
    var newSession: VTDecompressionSession?
    let createStatus = VTDecompressionSessionCreate(
      allocator: kCFAllocatorDefault,
      formatDescription: validDesc,
      decoderSpecification: nil,
      imageBufferAttributes: nil,
      outputCallback: nil,
      decompressionSessionOut: &newSession
    )
    if createStatus == noErr {
      decompressionSession = newSession
      ensureOverlayMounted()
    }
  }

  private func enqueueAvccNalu(_ nalu: Data) {
    guard let desc = formatDesc else { return }
    var lenBE = UInt32(nalu.count).bigEndian
    var avcc = Data(bytes: &lenBE, count: 4)
    avcc.append(nalu)
    let avccLen = avcc.count
    var blockBuf: CMBlockBuffer?
    let status = avcc.withUnsafeBytes { raw -> OSStatus in
      guard let base = raw.baseAddress else { return -1 }
      return CMBlockBufferCreateWithMemoryBlock(
        allocator: kCFAllocatorDefault,
        memoryBlock: nil,
        blockLength: avccLen,
        blockAllocator: kCFAllocatorDefault,
        customBlockSource: nil,
        offsetToData: 0,
        dataLength: avccLen,
        flags: 0,
        blockBufferOut: &blockBuf
      ) == noErr
        ? CMBlockBufferReplaceDataBytes(
            with: base,
            blockBuffer: blockBuf!,
            offsetIntoDestination: 0,
            dataLength: avccLen
          )
        : -1
    }
    guard status == noErr, let validBlock = blockBuf else { return }
    var sampleBuf: CMSampleBuffer?
    var sampleSize = avccLen
    let sbStatus = CMSampleBufferCreateReady(
      allocator: kCFAllocatorDefault,
      dataBuffer: validBlock,
      formatDescription: desc,
      sampleCount: 1,
      sampleTimingEntryCount: 0,
      sampleTimingArray: nil,
      sampleSizeEntryCount: 1,
      sampleSizeArray: &sampleSize,
      sampleBufferOut: &sampleBuf
    )
    guard sbStatus == noErr, let validSample = sampleBuf else { return }
    ensureOverlayMounted()
    DispatchQueue.main.async { [weak self] in
      guard let layer = self?.displayLayer else { return }
      if layer.status == .failed { layer.flush() }
      layer.enqueue(validSample)
    }
  }

  private static func splitAnnexBNalus(_ data: Data) -> [Data] {
    var result: [Data] = []
    let bytes = [UInt8](data)
    var i = 0
    var naluStart = -1
    while i + 3 < bytes.count {
      let is4 = bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 0 && bytes[i + 3] == 1
      let is3 = !is4 && bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1
      if is4 || is3 {
        if naluStart >= 0 && i > naluStart {
          result.append(Data(bytes[naluStart..<i]))
        }
        i += is4 ? 4 : 3
        naluStart = i
      } else {
        i += 1
      }
    }
    if naluStart >= 0 && naluStart < bytes.count {
      result.append(Data(bytes[naluStart..<bytes.count]))
    }
    return result
  }
}

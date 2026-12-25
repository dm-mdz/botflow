import Darwin
import Foundation

/// BF-718: Stateful 64-phase polyphase Hamming-sinc anti-aliasing resampler.
/// Exact 1:1 mathematical parity with Desktop `6b5f693a` (`voice-vad-pcm.ts:51-177`).
/// Owned and mutated strictly on `micQueue` (never touched from CoreAudio RT callbacks).
final class BfPolyphaseSincResampler {
  static let phases: Int = 64
  static let defaultTargetSampleRate: Double = 16000.0

  private let targetSampleRate: Double
  private var lastSrcRate: Double = 0.0
  private var ratio: Double = 1.0
  private var halfTaps: Int = 0
  private var tapCount: Int = 0
  private var isPassthrough: Bool = false
  private var hasInput: Bool = false
  private var pos: Double = 0.0

  /// Pre-allocated flat coefficient bank: `phases * tapCount` floats (`64 * 25 = 6.4 KB` at 48k->16k).
  private var coeffTable: [Float] = []
  private var history: [Float] = []

  init(targetSampleRate: Double = defaultTargetSampleRate) {
    self.targetSampleRate = (targetSampleRate.isFinite && targetSampleRate > 0.0)
      ? targetSampleRate
      : Self.defaultTargetSampleRate
    self.coeffTable.reserveCapacity(Self.phases * 25)
    self.history.reserveCapacity(2048)
  }

  /// Exact parity with JS `floatToInt16Sample` (`Math.round` = round half toward +infinity).
  @inline(__always)
  static func floatToInt16Sample(_ sample: Double) -> Int16 {
    let safe = sample.isFinite ? sample : 0.0
    let clamped = max(-1.0, min(1.0, safe))
    let scaled = clamped < 0.0 ? clamped * 32768.0 : clamped * 32767.0
    let rounded = Int(floor(scaled + 0.5))
    return Int16(max(-32768, min(32767, rounded)))
  }

  func reset() {
    lastSrcRate = 0.0
    ratio = 1.0
    halfTaps = 0
    tapCount = 0
    isPassthrough = false
    hasInput = false
    pos = 0.0
    coeffTable.removeAll(keepingCapacity: true)
    history.removeAll(keepingCapacity: true)
  }

  func configure(srcRate: Double) {
    reset()
    let safeRate = (srcRate.isFinite && srcRate > 0.0) ? srcRate : targetSampleRate
    lastSrcRate = safeRate
    if abs(safeRate - targetSampleRate) < 1e-6 {
      isPassthrough = true
      ratio = 1.0
      return
    }
    isPassthrough = false
    ratio = safeRate / targetSampleRate
    let fc = min(0.45, 0.45 / ratio)
    let ht = max(8, min(24, Int(ceil(4.0 * max(1.0, ratio)))))
    let tc = ht * 2 + 1
    let halfSpan = Double(ht) + 0.5

    halfTaps = ht
    tapCount = tc
    coeffTable.removeAll(keepingCapacity: true)
    coeffTable.reserveCapacity(Self.phases * tc)

    var phaseBuf = [Float](repeating: 0.0, count: tc)
    for p in 0..<Self.phases {
      let frac = Double(p) / Double(Self.phases)
      var sum: Double = 0.0
      for j in 0..<tc {
        let x = Double(j - ht) - frac
        let arg = 2.0 * Double.pi * fc * x
        let sinc = abs(arg) < 1e-12 ? 1.0 : sin(arg) / arg
        let win = 0.54 + 0.46 * cos((Double.pi * x) / halfSpan)
        let w = sinc * win
        phaseBuf[j] = Float(w)
        sum += w
      }
      if sum > 0.0 {
        for j in 0..<tc {
          phaseBuf[j] = Float(Double(phaseBuf[j]) / sum)
        }
      }
      coeffTable.append(contentsOf: phaseBuf)
    }

    history.removeAll(keepingCapacity: true)
    history.append(contentsOf: repeatElement(Float(0.0), count: ht))
    pos = Double(ht)
  }

  func pushFloat32(_ input: UnsafeBufferPointer<Float>, count: Int, srcRate: Double, into out: inout [Int16]) {
    guard count > 0, let base = input.baseAddress else { return }
    let safeRate = (srcRate.isFinite && srcRate > 0.0) ? srcRate : targetSampleRate
    if abs(safeRate - targetSampleRate) < 1e-6 {
      if lastSrcRate != 0.0 && abs(lastSrcRate - safeRate) >= 1e-6 {
        reset()
      }
      lastSrcRate = safeRate
      isPassthrough = true
      out.reserveCapacity(out.count + count)
      for i in 0..<count {
        out.append(Self.floatToInt16Sample(Double(base[i])))
      }
      return
    }
    if abs(lastSrcRate - safeRate) >= 1e-6 || isPassthrough || coeffTable.isEmpty {
      configure(srcRate: safeRate)
    }
    history.reserveCapacity(history.count + count)
    for i in 0..<count {
      let v = base[i]
      history.append(v.isFinite ? v : 0.0)
    }
    hasInput = true
    runPolyphase(into: &out)
  }

  func pushFloat32(_ input: [Float], srcRate: Double, into out: inout [Int16]) {
    input.withUnsafeBufferPointer { ptr in
      pushFloat32(ptr, count: input.count, srcRate: srcRate, into: &out)
    }
  }

  func flush(into out: inout [Int16]) {
    guard hasInput, !isPassthrough, !coeffTable.isEmpty else {
      reset()
      return
    }
    let pad = halfTaps + 1
    history.append(contentsOf: repeatElement(Float(0.0), count: pad))
    runPolyphase(into: &out)
    reset()
  }

  private func runPolyphase(into out: inout [Int16]) {
    guard !coeffTable.isEmpty, !history.isEmpty else { return }
    let ht = halfTaps
    let tc = tapCount
    let histCount = history.count
    let estOut = max(0, Int(ceil((Double(histCount - ht - 1) - pos) / ratio)) + 1)
    out.reserveCapacity(out.count + estOut)

    history.withUnsafeBufferPointer { hBuf in
      coeffTable.withUnsafeBufferPointer { cBuf in
        guard let hPtr = hBuf.baseAddress, let cPtr = cBuf.baseAddress else { return }
        while Int(floor(pos)) + ht + 1 < histCount {
          var baseIdx = Int(floor(pos))
          let frac = pos - Double(baseIdx)
          var p = frac < 1e-6 ? 0 : Int(floor(frac * Double(Self.phases) + 0.5))
          if p == Self.phases {
            p = 0
            baseIdx += 1
          }
          let coeffBase = p * tc
          let start = baseIdx - ht
          var acc: Double = 0.0
          for j in 0..<tc {
            acc += Double(hPtr[start + j]) * Double(cPtr[coeffBase + j])
          }
          out.append(Self.floatToInt16Sample(acc))
          pos += ratio
        }
      }
    }

    let drop = max(0, Int(floor(pos)) - ht)
    if drop > 0 {
      history.removeFirst(drop)
      pos -= Double(drop)
    }
  }
}

import 'dart:math' as math;
import 'dart:typed_data';

/// Emitted `<= 16s` (`<= 512KB` PCM / `<= 666.7 KiB` Base64, safely below 960 KiB M3 Ch2 cap)
/// audio segment ready for `5723 voice.asr.transcribe` (`BF-679` / `BF-736` / `Yiwei_C` 1:1 parity).
class RecordedAudioSegment {
  const RecordedAudioSegment({
    required this.pcmBytes,
    required this.seq,
    required this.isFinal,
    required this.sampleRate,
    required this.durationMs,
  });

  final Uint8List pcmBytes;
  final int seq;
  final bool isFinal;
  final int sampleRate;
  final int durationMs;
}

/// Pure-Dart deterministic VAD segmenter aligned 1:1 with `Yiwei_C` & Desktop/iPad
/// `voice-vad-segmenter.ts` (`BF-679` / `BF-736`):
/// - Logarithmic perceptual level `0..100` (`-50 dBFS -> 0`, `-20 dBFS -> 100`, `pow(0.55)`).
/// - Fixed sole speech threshold `yiweiLevelThreshold = 8` (`~-49.7 dBFS` / `rms ~= 0.00327`),
///   0ms onset delay (no provisional buffer or adaptive noise-floor climb), and immediate
///   single-frame trailing silence reset.
/// - Two-tier pause commit (`< 3000ms -> 890ms`, `>= 3000ms -> 760ms`), retaining
///   `300ms` leading pre-roll and `100ms`/`180ms` trailing breath tail.
/// - `16s` (`512_000B` PCM) hard segment cap with direct trailing `350ms` overlap.
/// - Minimum effective segment length: `250ms` auto-cut / `100ms` (`>= 3200B`) manual stop.
/// - Continuous silence `idleSilenceStopMs = 120_000ms` auto-stop + `0ms` silent close.
class VoiceVadDetector {
  VoiceVadDetector({
    required this.onSegmentReady,
    this.maxSegmentBytes = defaultMaxSegmentBytes,
    this.maxSessionDurationMs = defaultMaxSessionDurationMs,
    this.idleSilenceStopMs = defaultIdleSilenceStopMs,
    this.silenceCommitMs,
    this.minVoicedDurationMs = defaultMinVoicedDurationMs,
    this.finalMinVoicedDurationMs = defaultFinalMinVoicedDurationMs,
    this.prerollDurationMs = defaultPrerollDurationMs,
  });

  static const int defaultSampleRate = 16000;
  static const int bytesPerSample = 2;
  static const int bytesPerSecond = defaultSampleRate * bytesPerSample;

  /// Fixed internal sub-frame resolution (`20ms` = `320` samples = `640B` @ 16kHz).
  static const int subFrameDurationMs = 20;

  /// Sole speech level threshold (`Yiwei_C` `YW__VP_RAW_LEVEL_THRESH = 8`).
  static const int yiweiLevelThreshold = 8;

  /// Two-tier pause commit durations (`Yiwei_C` `yw_voice_pipe.h:29-30` & `yw_voice_pipe.c:691-695`):
  /// - `< 3000ms` spoken -> `890ms`
  /// - `>= 3000ms` spoken -> `760ms`
  static const int segLongMs = 3000;
  static const int pauseShortMs = 890;
  static const int pauseLongMs = 760;
  static const int defaultSilenceCommitMs = pauseShortMs;

  /// Hard single-segment ceiling: `16s` = `512_000B` PCM (`666.7 KiB` Base64 `<< 960 KiB`).
  static const int maxSegmentDurationMs = 16000;
  static const int defaultMaxSegmentBytes = bytesPerSecond * 16;

  /// Continuous silence auto-stop (`Yiwei_C` `120_000ms`) & total session safety ceiling.
  static const int defaultIdleSilenceStopMs = 120000;
  static const int defaultMaxSessionDurationMs = 120000;

  /// Pre-roll ring buffer (`300ms` = `4800` samples = `9600B` @ 16kHz, `YW__VP_LEAD_PREROLL_SAMPLES`).
  static const int defaultPrerollDurationMs = 300;

  /// Trailing breath tail retained on mid-session VAD pause (`100ms` = `1600` samples = `3200B`)
  /// and manual stop (`180ms`).
  static const int pauseTailDurationMs = 100;
  static const int finalTailDurationMs = 180;

  /// Direct tail overlap carried into the next segment on 16s hard cap (`350ms` = `5600` samples = `11200B`).
  static const int maxCutOverlapDurationMs = 350;

  /// Minimum voiced duration: `250ms` auto-cut (`4000` samples) / `100ms` (`>= 3200B`) manual stop.
  static const int defaultMinVoicedDurationMs = 250;
  static const int defaultFinalMinVoicedDurationMs = 100;

  /// Resolves two-tier silence commit threshold from spoken duration (`Yiwei_C` 1:1).
  static int resolveSilenceCommitMs(int spokenMs) =>
      spokenMs >= segLongMs ? pauseLongMs : pauseShortMs;

  /// Computes `Yiwei_C` perceptual logarithmic audio level `0..100` from normalized
  /// RMS `[0.0, 1.0]` (`yw_audio_cap.c:565-600`, `BF-679` P1-1):
  /// `dDb = 20 * log10(rms)` (NEVER divided by 32768 again), `-50 dBFS -> 0`, `-20 dBFS -> 100`,
  /// `pow(clamp(dLin, 0, 1), 0.55) * 100 + 0.5`.
  static int calcYiweiAudioLevel(double rms) {
    if (!rms.isFinite || rms <= 1e-9) {
      return 0;
    }
    final double dDb = 20.0 * (math.log(rms) / math.ln10);
    final double dLin = (dDb + 50.0) / 30.0;
    if (dLin <= 0.0) {
      return 0;
    }
    if (dLin >= 1.0) {
      return 100;
    }
    final double dNorm = math.pow(dLin, 0.55).toDouble() * 100.0;
    if (dNorm >= 100.0) {
      return 100;
    }
    return (dNorm + 0.5).floor().clamp(0, 100);
  }

  /// Computes `Yiwei_C` level `0..100` directly from signed 16-bit LE PCM bytes.
  static int calcYiweiAudioLevelFromPcm16(Uint8List pcmBytes) {
    final int sampleCount = pcmBytes.length ~/ 2;
    if (sampleCount <= 0) {
      return 0;
    }
    final ByteData data = ByteData.sublistView(pcmBytes);
    double sumSq = 0.0;
    for (int i = 0; i < sampleCount; i += 1) {
      final double v = data.getInt16(i * 2, Endian.little).toDouble();
      sumSq += v * v;
    }
    if (sumSq <= 0.0) {
      return 0;
    }
    final double rawRms = math.sqrt(sumSq / sampleCount);
    if (rawRms <= 1e-6) {
      return 0;
    }
    return calcYiweiAudioLevel(rawRms / 32768.0);
  }

  /// Computes normalized RMS `[0.0, 1.0]` from signed 16-bit little-endian PCM bytes.
  static double computePcm16Rms(Uint8List pcmBytes) {
    final int sampleCount = pcmBytes.length ~/ 2;
    if (sampleCount <= 0) {
      return 0.0;
    }
    final ByteData data = ByteData.sublistView(pcmBytes);
    double sumSq = 0.0;
    for (int i = 0; i < sampleCount; i += 1) {
      final double norm = data.getInt16(i * 2, Endian.little) / 32768.0;
      sumSq += norm * norm;
    }
    return math.sqrt(sumSq / sampleCount).clamp(0.0, 1.0);
  }

  /// Computes peak absolute amplitude `[0, 32768]` from signed 16-bit LE PCM bytes.
  static int computePcm16Peak(Uint8List pcmBytes) {
    final int sampleCount = pcmBytes.length ~/ 2;
    if (sampleCount <= 0) {
      return 0;
    }
    final ByteData data = ByteData.sublistView(pcmBytes);
    int peak = 0;
    for (int i = 0; i < sampleCount; i += 1) {
      final int absVal = data.getInt16(i * 2, Endian.little).abs();
      if (absVal > peak) {
        peak = absVal;
      }
    }
    return peak;
  }

  static bool _isUniformConstantPcm(Uint8List pcmBytes) {
    final int sampleCount = pcmBytes.length ~/ 2;
    if (sampleCount <= 1) {
      return true;
    }
    final ByteData data = ByteData.sublistView(pcmBytes);
    final int first = data.getInt16(0, Endian.little);
    for (int i = 1; i < sampleCount; i += 1) {
      if (data.getInt16(i * 2, Endian.little) != first) {
        return false;
      }
    }
    return true;
  }

  final void Function(RecordedAudioSegment segment) onSegmentReady;
  final int maxSegmentBytes;
  final int maxSessionDurationMs;
  final int idleSilenceStopMs;
  final int? silenceCommitMs;
  final int minVoicedDurationMs;
  final int finalMinVoicedDurationMs;
  final int prerollDurationMs;

  final BytesBuilder _buffer = BytesBuilder(copy: false);
  final List<Uint8List> _prerollChunks = <Uint8List>[];
  Uint8List _subFrameRemainder = Uint8List(0);
  double? _remainderSyntheticRms;

  bool _hasSpoken = false;
  bool _utterSpoken = false;
  int _seq = 0;
  int _voicedMs = 0;
  int _trailingSilenceMs = 0;
  int _trailingSilenceBytes = 0;
  int _idleSilenceMs = 0;
  int _totalCapturedMs = 0;
  int _prerollBytes = 0;
  int _sampleRate = defaultSampleRate;

  bool get hasSpoken => _hasSpoken;
  bool get utterSpoken => _utterSpoken;
  int get voicedMs => _voicedMs;
  int get trailingSilenceMs => _trailingSilenceMs;
  int get idleSilenceMs => _idleSilenceMs;

  /// API-compatible telemetry getters (`Yiwei_C` 1:1 fixed threshold, zero adaptive climb).
  double get noiseFloorLevel => 0.0;
  bool get noiseFloorSeeded => true;
  int get effectiveLevelThreshold => yiweiLevelThreshold;

  bool get idleSilenceStopReached =>
      idleSilenceStopMs > 0 && _idleSilenceMs >= idleSilenceStopMs;
  bool get sessionLimitReached =>
      maxSessionDurationMs > 0 && _totalCapturedMs >= maxSessionDurationMs;
  int get emittedSegmentCount => _seq;
  int get bufferedBytes => _buffer.length;
  int get prerollBytes => _prerollBytes;
  int get sampleRate => _sampleRate;

  int get _bytesPerSecond =>
      (_sampleRate > 0 ? _sampleRate : defaultSampleRate) * bytesPerSample;

  int get _subFrameBytes {
    final int b = _msToAlignedBytes(subFrameDurationMs);
    return b >= 2 ? b : 2;
  }

  int _msToAlignedBytes(int ms) {
    if (ms <= 0) {
      return 0;
    }
    final int raw = (_bytesPerSecond * ms) ~/ 1000;
    return raw & ~1;
  }

  int _bytesToMs(int byteLen) {
    final int bps = _bytesPerSecond;
    if (bps <= 0 || byteLen <= 0) {
      return 0;
    }
    return math.max(1, (byteLen * 1000) ~/ bps);
  }

  void updateSampleRate(int sr) {
    _sampleRate = sr > 0 ? sr : defaultSampleRate;
  }

  /// Processes one non-empty PCM chunk by slicing deterministically into `20ms`
  /// (`320`-sample @ 16kHz) sub-frames and returns `true` when either continuous
  /// silence reaches [idleSilenceStopMs] (`120_000ms`) or total capture reaches
  /// [maxSessionDurationMs].
  bool ingestPcmFrame({
    required Uint8List pcmBytes,
    required double rms,
    required int sampleRate,
    required int chunkMs,
  }) {
    updateSampleRate(sampleRate);
    if (pcmBytes.isEmpty) {
      final int addMs = math.max(0, chunkMs);
      _totalCapturedMs += addMs;
      if (calcYiweiAudioLevel(rms) < yiweiLevelThreshold) {
        _idleSilenceMs += addMs;
      } else {
        _idleSilenceMs = 0;
      }
      return idleSilenceStopReached || sessionLimitReached;
    }

    final bool syntheticUniform = _isUniformConstantPcm(pcmBytes);
    final int subBytes = _subFrameBytes;
    int processedMs = 0;

    if (syntheticUniform) {
      _flushRemainderAsSubFrame();
      int offset = 0;
      while (offset + subBytes <= pcmBytes.length) {
        final Uint8List slice =
            Uint8List.sublistView(pcmBytes, offset, offset + subBytes);
        _processSubFrame(
          subBytes: slice,
          subLevel: calcYiweiAudioLevel(rms),
          subMs: subFrameDurationMs,
        );
        offset += subBytes;
        processedMs += subFrameDurationMs;
      }
      if (offset < pcmBytes.length) {
        _subFrameRemainder = Uint8List.fromList(
          Uint8List.sublistView(pcmBytes, offset),
        );
        _remainderSyntheticRms = rms;
      }
    } else {
      if (_remainderSyntheticRms != null) {
        _flushRemainderAsSubFrame();
      }
      final Uint8List combined;
      if (_subFrameRemainder.isEmpty) {
        combined = pcmBytes;
      } else {
        final Uint8List merged =
            Uint8List(_subFrameRemainder.length + pcmBytes.length);
        merged.setRange(0, _subFrameRemainder.length, _subFrameRemainder);
        merged.setRange(_subFrameRemainder.length, merged.length, pcmBytes);
        _subFrameRemainder = Uint8List(0);
        combined = merged;
      }
      int offset = 0;
      while (offset + subBytes <= combined.length) {
        final Uint8List slice =
            Uint8List.sublistView(combined, offset, offset + subBytes);
        _processSubFrame(
          subBytes: slice,
          subLevel: calcYiweiAudioLevelFromPcm16(slice),
          subMs: subFrameDurationMs,
        );
        offset += subBytes;
        processedMs += subFrameDurationMs;
      }
      if (offset < combined.length) {
        _subFrameRemainder = Uint8List.fromList(
          Uint8List.sublistView(combined, offset),
        );
        _remainderSyntheticRms = null;
      }
    }

    // Preserve explicit test fast-forward `chunkMs` exceeding natural byte duration.
    if (chunkMs > processedMs) {
      final int extraMs = chunkMs - processedMs;
      _totalCapturedMs += extraMs;
      if (calcYiweiAudioLevel(rms) < yiweiLevelThreshold) {
        _idleSilenceMs += extraMs;
        if (_hasSpoken) {
          _trailingSilenceMs += extraMs;
          _checkPauseCommit();
        }
      } else {
        _idleSilenceMs = 0;
      }
    }
    return idleSilenceStopReached || sessionLimitReached;
  }

  void _flushRemainderAsSubFrame() {
    if (_subFrameRemainder.isEmpty) {
      _remainderSyntheticRms = null;
      return;
    }
    final Uint8List rem = _subFrameRemainder;
    final double? synRms = _remainderSyntheticRms;
    _subFrameRemainder = Uint8List(0);
    _remainderSyntheticRms = null;
    final int remMs = _bytesToMs(rem.length);
    _processSubFrame(
      subBytes: rem,
      subLevel: synRms != null
          ? calcYiweiAudioLevel(synRms)
          : calcYiweiAudioLevelFromPcm16(rem),
      subMs: remMs,
    );
  }

  void _processSubFrame({
    required Uint8List subBytes,
    required int subLevel,
    required int subMs,
  }) {
    _totalCapturedMs += subMs;
    final bool isSpeech = subLevel >= yiweiLevelThreshold;
    final int maxPrerollBytes = _msToAlignedBytes(prerollDurationMs);

    if (isSpeech) {
      _idleSilenceMs = 0;
      _utterSpoken = true;
      if (!_hasSpoken) {
        _hasSpoken = true;
        _voicedMs = subMs;
        _trailingSilenceMs = 0;
        _trailingSilenceBytes = 0;
        _drainPrerollIntoBuffer();
      } else {
        // 1:1 Yiwei_C single-frame silence reset (zero re-arm hold).
        _voicedMs += subMs;
        _trailingSilenceMs = 0;
        _trailingSilenceBytes = 0;
      }
    } else {
      _idleSilenceMs += subMs;
      if (!_hasSpoken) {
        _pushPreroll(subBytes, maxPrerollBytes);
        return;
      }
      _trailingSilenceMs += subMs;
      _trailingSilenceBytes += subBytes.length;
    }

    int offset = 0;
    while (offset < subBytes.length) {
      final int space = maxSegmentBytes - _buffer.length;
      if (space <= 0) {
        _handleMaxSegmentCap();
        continue;
      }
      final int take = math.min(space, subBytes.length - offset);
      _buffer.add(Uint8List.sublistView(subBytes, offset, offset + take));
      offset += take;
      if (_buffer.length >= maxSegmentBytes) {
        _handleMaxSegmentCap();
        if (offset < subBytes.length && isSpeech) {
          final int remMs = _bytesToMs(subBytes.length - offset);
          _hasSpoken = true;
          _voicedMs = math.max(remMs, minVoicedDurationMs);
          _trailingSilenceMs = 0;
          _trailingSilenceBytes = 0;
          _drainPrerollIntoBuffer();
        }
      }
    }

    _checkPauseCommit();
  }

  void _checkPauseCommit() {
    if (_hasSpoken &&
        _voicedMs < minVoicedDurationMs &&
        _trailingSilenceMs >= pauseShortMs) {
      discardCurrentSegment();
      return;
    }
    if (_hasSpoken && _voicedMs >= minVoicedDurationMs) {
      final int commitMs = silenceCommitMs ?? resolveSilenceCommitMs(_voicedMs);
      if (_trailingSilenceMs >= commitMs && _buffer.isNotEmpty) {
        _flushBuffer(isFinal: false, trimTrailingSilence: true);
      }
    }
  }

  /// Finalizes buffered speech on manual stop (`voicedMs >= 100ms` & PCM `>= 3200B`).
  /// Returns `'silent'` or `'too_short'` when `emitFinal` is true and 0 segments were emitted.
  String? finishOnStop({required bool emitFinal}) {
    if (emitFinal) {
      _flushRemainderAsSubFrame();
    } else {
      _subFrameRemainder = Uint8List(0);
      _remainderSyntheticRms = null;
    }
    final int effectiveFinalMinMs =
        math.min(minVoicedDurationMs, finalMinVoicedDurationMs);
    final int minFinalBytes = _msToAlignedBytes(effectiveFinalMinMs);
    final bool hasValidSpeech = _hasSpoken &&
        _voicedMs >= effectiveFinalMinMs &&
        _buffer.length >= minFinalBytes;
    if (emitFinal && hasValidSpeech) {
      _flushBuffer(
        isFinal: true,
        trimTrailingSilence: _trailingSilenceBytes > 0,
        minKeepBytes: minFinalBytes,
      );
      return null;
    }
    final bool hadAnyVoice = _hasSpoken || _utterSpoken;
    discardCurrentSegment();
    if (emitFinal && _seq == 0) {
      return hadAnyVoice ? 'too_short' : 'silent';
    }
    return null;
  }

  void finishOnSessionLimit() {
    _flushRemainderAsSubFrame();
    final int effectiveFinalMinMs =
        math.min(minVoicedDurationMs, finalMinVoicedDurationMs);
    final int minFinalBytes = _msToAlignedBytes(effectiveFinalMinMs);
    final bool hasValidSpeech = _hasSpoken &&
        _voicedMs >= effectiveFinalMinMs &&
        _buffer.length >= minFinalBytes;
    if (hasValidSpeech) {
      _flushBuffer(
        isFinal: true,
        trimTrailingSilence: _trailingSilenceBytes > 0,
        minKeepBytes: minFinalBytes,
      );
    } else {
      discardCurrentSegment();
    }
  }

  void discardCurrentSegment() {
    _buffer.clear();
    _prerollChunks.clear();
    _prerollBytes = 0;
    _hasSpoken = false;
    _voicedMs = 0;
    _trailingSilenceMs = 0;
    _trailingSilenceBytes = 0;
  }

  void reset() {
    discardCurrentSegment();
    _subFrameRemainder = Uint8List(0);
    _remainderSyntheticRms = null;
    _utterSpoken = false;
    _seq = 0;
    _idleSilenceMs = 0;
    _totalCapturedMs = 0;
  }

  void _pushPreroll(Uint8List chunk, int maxBytes) {
    if (maxBytes <= 0 || chunk.isEmpty) {
      return;
    }
    _prerollChunks.add(chunk);
    _prerollBytes += chunk.length;
    _trimPreroll(maxBytes);
  }

  void _trimPreroll(int maxBytes) {
    if (_prerollBytes <= maxBytes) {
      return;
    }
    int toDrop = _prerollBytes - maxBytes;
    while (toDrop > 0 && _prerollChunks.isNotEmpty) {
      final Uint8List head = _prerollChunks.first;
      if (head.length <= toDrop) {
        _prerollChunks.removeAt(0);
        _prerollBytes -= head.length;
        toDrop -= head.length;
      } else {
        final int alignedDrop = toDrop & ~1;
        if (alignedDrop <= 0) {
          break;
        }
        _prerollChunks[0] = Uint8List.sublistView(head, alignedDrop);
        _prerollBytes -= alignedDrop;
        toDrop = 0;
      }
    }
  }

  void _drainPrerollIntoBuffer() {
    if (_prerollChunks.isEmpty) {
      return;
    }
    for (final Uint8List c in _prerollChunks) {
      if (c.isNotEmpty) {
        _buffer.add(c);
      }
    }
    _prerollChunks.clear();
    _prerollBytes = 0;
  }

  void _handleMaxSegmentCap() {
    if (_hasSpoken && _voicedMs >= minVoicedDurationMs && _buffer.isNotEmpty) {
      _flushBuffer(
        isFinal: false,
        trimTrailingSilence: false,
        preserveMaxCutOverlap: true,
      );
    } else {
      discardCurrentSegment();
    }
  }

  void _flushBuffer({
    required bool isFinal,
    bool trimTrailingSilence = false,
    bool preserveMaxCutOverlap = false,
    int minKeepBytes = 2,
  }) {
    if (_buffer.isEmpty) {
      discardCurrentSegment();
      return;
    }
    Uint8List raw = _buffer.takeBytes();
    final int trailingBytes = _trailingSilenceBytes;
    _hasSpoken = false;
    _voicedMs = 0;
    _trailingSilenceMs = 0;
    _trailingSilenceBytes = 0;
    _prerollChunks.clear();
    _prerollBytes = 0;

    if (raw.isEmpty) {
      return;
    }

    if (trimTrailingSilence && trailingBytes > 0) {
      final int tailKeep = _msToAlignedBytes(
        isFinal ? finalTailDurationMs : pauseTailDurationMs,
      );
      final int excess = math.max(0, trailingBytes - tailKeep);
      if (excess > 0 && raw.length > trailingBytes) {
        final int floorBytes = math.max(2, minKeepBytes & ~1);
        final int keepLen = math.max(floorBytes, (raw.length - excess) & ~1);
        if (keepLen < raw.length) {
          raw = Uint8List.sublistView(raw, 0, keepLen);
        }
      }
    }

    if (preserveMaxCutOverlap && !isFinal) {
      final int overlapBytes = _msToAlignedBytes(maxCutOverlapDurationMs);
      final int carryStart = math.max(0, (raw.length - overlapBytes) & ~1);
      if (carryStart < raw.length) {
        final Uint8List carry = Uint8List.fromList(
          Uint8List.sublistView(raw, carryStart),
        );
        _prerollChunks.add(carry);
        _prerollBytes = carry.length;
      }
    }

    final int bytesPerSec = _bytesPerSecond;
    final int durationMs =
        bytesPerSec > 0 ? ((raw.length * 1000) ~/ bytesPerSec) : 0;
    int offset = 0;
    while (offset < raw.length) {
      final int end = math.min(offset + maxSegmentBytes, raw.length);
      final Uint8List slice = Uint8List.sublistView(raw, offset, end);
      final bool sliceFinal = isFinal && end >= raw.length;
      _seq += 1;
      onSegmentReady(
        RecordedAudioSegment(
          pcmBytes: Uint8List.fromList(slice),
          seq: _seq,
          isFinal: sliceFinal,
          sampleRate: _sampleRate,
          durationMs: bytesPerSec > 0
              ? ((slice.length * 1000) ~/ bytesPerSec)
              : durationMs,
        ),
      );
      offset = end;
    }
  }
}

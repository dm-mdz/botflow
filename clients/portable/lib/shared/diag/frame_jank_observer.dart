import 'package:flutter/scheduler.dart';

import 'client_diag_ring.dart';

/// Engine-event-driven UI jank observer (`BF-658`).
/// - Zero timers / zero idle callbacks when UI is static (`SchedulerBinding.addTimingsCallback`).
/// - Fast-path exits on `totalSpan <= 50ms` with zero object allocation.
/// - Silences frames while app is backgrounded and exempts the first 3 frames after resume.
/// - Coalesces `CLI_JANK/FRAME_SLOW` in a 5s sliding window to prevent ring-buffer flooding.
class ClientFrameJankObserver {
  ClientFrameJankObserver({ClientDiagRing? ring})
      : _ring = ring ?? clientDiagRing;

  static const int slowThresholdUs = 50000;
  static const int resumeExemptFrameCount = 3;
  static const int coalesceWindowMs = 5000;

  final ClientDiagRing _ring;
  bool _started = false;
  bool _backgrounded = false;
  int _resumeExemptRemaining = 0;

  bool get isStarted => _started;
  bool get isBackgrounded => _backgrounded;
  int get resumeExemptRemaining => _resumeExemptRemaining;

  /// Registers callback with [SchedulerBinding.instance] idempotently.
  void start() {
    if (_started) return;
    _started = true;
    SchedulerBinding.instance.addTimingsCallback(_onTimings);
  }

  /// Removes callback from [SchedulerBinding.instance] idempotently.
  void stop() {
    if (!_started) return;
    _started = false;
    SchedulerBinding.instance.removeTimingsCallback(_onTimings);
  }

  /// Updates OS background state; returning to foreground arms 3-frame warm-up exemption.
  void setBackgrounded(bool backgrounded) {
    if (_backgrounded == backgrounded) return;
    _backgrounded = backgrounded;
    if (!backgrounded) {
      _resumeExemptRemaining = resumeExemptFrameCount;
    }
  }

  void _onTimings(List<FrameTiming> timings) {
    handleTimings(timings);
  }

  /// Processes a batch of [FrameTiming] samples (directly callable by unit tests).
  void handleTimings(List<FrameTiming> timings, {int? nowMs}) {
    if (_backgrounded || timings.isEmpty) return;
    for (final FrameTiming t in timings) {
      recordFrameSampleMicros(
        totalUs: t.totalSpan.inMicroseconds,
        buildUs: t.buildDuration.inMicroseconds,
        rasterUs: t.rasterDuration.inMicroseconds,
        nowMs: nowMs,
      );
    }
  }

  /// Hot-path scalar check: exits immediately with zero allocation when `totalUs <= 50000`.
  void recordFrameSampleMicros({
    required int totalUs,
    required int buildUs,
    required int rasterUs,
    int? nowMs,
  }) {
    if (_backgrounded) return;
    if (_resumeExemptRemaining > 0) {
      _resumeExemptRemaining -= 1;
      return;
    }
    if (totalUs <= slowThresholdUs) return;
    _ring.record(
      DiagMod.cliJank,
      4,
      'FRAME_SLOW',
      fields: <String, Object?>{
        'src': 'flutter_frame',
        'ms': totalUs ~/ 1000,
        'build_ms': buildUs ~/ 1000,
        'raster_ms': rasterUs ~/ 1000,
      },
      coalesceKey: 'flutter_frame',
      windowMs: coalesceWindowMs,
      nowMs: nowMs,
    );
  }
}

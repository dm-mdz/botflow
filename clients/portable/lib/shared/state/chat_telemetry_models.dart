/// Context compaction divider marker pushed via `ACP_U_COMPACTION`.
class CompactionMarker {
  const CompactionMarker({
    required this.afterConvSeq,
    required this.summary,
    required this.savedTokens,
  });

  final int afterConvSeq;
  final String summary;
  final int savedTokens;
}

/// Real-time context usage meter with NaN guard when `size == 0`.
class ContextUsage {
  const ContextUsage({
    required this.usedTokens,
    required this.windowSize,
    this.ttftMs = 0,
    this.tokensPerSec = 0,
    this.lastTurnDurationMs = 0,
    this.cacheHitRatio = 0.0,
    this.contextSource = '',
    this.contextKnown = false,
    this.turnId = 0,
  });

  final int usedTokens;
  final int windowSize;
  final int ttftMs;
  final double tokensPerSec;
  final int lastTurnDurationMs;
  final double cacheHitRatio;
  final String contextSource;
  final bool contextKnown;
  final int turnId;

  /// Whether this usage carries a confirmed context snapshot (including an
  /// explicit 0-token reset from `/compact` or `/clear`) rather than an empty
  /// uninitialized default.
  bool get hasKnownContext => contextKnown || usedTokens > 0;

  double get ratio {
    if (windowSize <= 0 || usedTokens <= 0) {
      return 0.0;
    }
    final double raw = usedTokens / windowSize;
    if (raw.isNaN || raw.isInfinite) {
      return 0.0;
    }
    return raw.clamp(0.0, 1.0);
  }

  /// Rounded percentage `[0..100]`; non-zero positive ratios never round down to 0.
  int get percent {
    final double r = ratio;
    if (r <= 0.0) {
      return 0;
    }
    final int rounded = (r * 100).round();
    return rounded == 0 ? 1 : rounded.clamp(1, 100);
  }

  /// Display percentage aligned with desktop R8 (`—` when unknown, `<1%` when
  /// `0 < ratio < 0.005`, otherwise `X%`).
  String get percentLabel {
    final double r = ratio;
    if (!hasKnownContext && r <= 0.0) {
      return '—';
    }
    if (r > 0.0 && (r * 100).round() == 0) {
      return '<1%';
    }
    return '${(r * 100).round()}%';
  }

  ContextUsage copyWith({
    int? usedTokens,
    int? windowSize,
    int? ttftMs,
    double? tokensPerSec,
    int? lastTurnDurationMs,
    double? cacheHitRatio,
    String? contextSource,
    bool? contextKnown,
    int? turnId,
  }) {
    return ContextUsage(
      usedTokens: usedTokens ?? this.usedTokens,
      windowSize: windowSize ?? this.windowSize,
      ttftMs: ttftMs ?? this.ttftMs,
      tokensPerSec: tokensPerSec ?? this.tokensPerSec,
      lastTurnDurationMs: lastTurnDurationMs ?? this.lastTurnDurationMs,
      cacheHitRatio: cacheHitRatio ?? this.cacheHitRatio,
      contextSource: contextSource ?? this.contextSource,
      contextKnown: contextKnown ?? this.contextKnown,
      turnId: turnId ?? this.turnId,
    );
  }
}

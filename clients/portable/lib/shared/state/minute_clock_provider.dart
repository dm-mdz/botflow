import 'dart:async';

import 'package:flutter_riverpod/flutter_riverpod.dart';

/// Single global 60-second clock for relative completion timestamps (`BF-497`).
///
/// Enforces `G-idle-cpu-1pct`:
/// - At most ONE aligned 60s timer across the entire Flutter app (zero per-bubble timers).
/// - Pauses immediately when the app is backgrounded (`setPaused(true)`), and ticks
///   immediately on foreground return (`setPaused(false)`).
class MinuteClockNotifier extends StateNotifier<int> {
  MinuteClockNotifier({
    DateTime Function()? nowProvider,
    bool startPaused = false,
  })  : _nowProvider = nowProvider ?? DateTime.now,
        super((nowProvider ?? DateTime.now)().millisecondsSinceEpoch) {
    _paused = startPaused;
    if (!_paused) {
      _scheduleNextTick();
    }
  }

  final DateTime Function() _nowProvider;
  Timer? _timer;
  bool _paused = false;

  bool get isPaused => _paused;

  /// Pauses or resumes the single 60-second timer in sync with app lifecycle.
  void setPaused(bool paused) {
    if (_paused == paused) {
      return;
    }
    _paused = paused;
    if (paused) {
      _timer?.cancel();
      _timer = null;
      return;
    }
    tickNow();
    _scheduleNextTick();
  }

  /// Forces an immediate clock refresh (also useful in deterministic tests).
  void tickNow() {
    state = _nowProvider().millisecondsSinceEpoch;
  }

  void _scheduleNextTick() {
    _timer?.cancel();
    if (_paused) {
      return;
    }
    final int nowMs = _nowProvider().millisecondsSinceEpoch;
    final int remainder = nowMs % 60000;
    final int delayMs = remainder == 0 ? 60000 : (60000 - remainder);
    _timer = Timer(Duration(milliseconds: delayMs), () {
      if (_paused || !mounted) {
        return;
      }
      tickNow();
      _scheduleNextTick();
    });
  }

  @override
  void dispose() {
    _timer?.cancel();
    _timer = null;
    super.dispose();
  }
}

/// Formats an AI reply's completion timestamp (`finished_at_ms`) relative to [nowMs],
/// matching Desktop `formatCompletedRelative` across message bubbles, compact home cards,
/// and sidebar project tree rows (`BF-497`).
String formatCompletedRelative(
  int finishedAtMs,
  int nowMs, {
  bool pendingReview = false,
  bool compact = false,
}) {
  if (finishedAtMs <= 0) {
    return '';
  }
  final int diffMs = nowMs > finishedAtMs ? (nowMs - finishedAtMs) : 0;
  final int secs = diffMs ~/ 1000;
  final String reviewSuffix = pendingReview ? ' · 待审阅' : '';

  if (secs < 60) {
    if (compact) {
      return '刚刚完成';
    }
    return '已完成 · 刚刚$reviewSuffix';
  }
  final int mins = secs ~/ 60;
  if (mins < 60) {
    if (compact) {
      return '已完成 · $mins分前';
    }
    return '已完成 · $mins 分钟前$reviewSuffix';
  }
  final int hours = mins ~/ 60;
  if (hours < 24) {
    if (compact) {
      return '已完成 · $hours时前';
    }
    return '已完成 · $hours 小时前$reviewSuffix';
  }
  final int days = hours ~/ 24;
  if (compact) {
    return '已完成 · $days天前';
  }
  return '已完成 · $days 天前';
}

/// Formats an exact local timestamp `YYYY-MM-DD HH:mm:ss` for tooltips / long-press details.
String formatExactTimestamp(int tsMs) {
  if (tsMs <= 0) {
    return '';
  }
  final int safeMs = tsMs > 8640000000000000 ? tsMs ~/ 1000 : tsMs;
  if (safeMs <= 0 || safeMs > 8640000000000000) {
    return '';
  }
  final DateTime dt = DateTime.fromMillisecondsSinceEpoch(safeMs);
  String p2(int v) => v < 10 ? '0$v' : '$v';
  return '${dt.year}-${p2(dt.month)}-${p2(dt.day)} '
      '${p2(dt.hour)}:${p2(dt.minute)}:${p2(dt.second)}';
}

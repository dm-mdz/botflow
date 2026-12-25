import 'dart:async';

import 'package:flutter/foundation.dart';

/// Shared reference-counted 1-second UI ticker (`BF-670`, `R1220-104556`).
///
/// Replaces per-widget `Timer.periodic(1s)` instances in [LivePhaseStatusLine]
/// and [LiveTurnStreamBubble] with a single shared periodic timer:
/// - `0 -> 1` active subscriber starts the single 1s timer (if foregrounded).
/// - `1 -> 0` subscribers immediately cancels the timer (zero idle wakeups).
/// - `setBackgrounded(true)` immediately cancels the timer (zero background CPU);
///   `setBackgrounded(false)` resumes immediately when subscribers exist.
/// - Strictly zero logging on the 1Hz hot path (`BF-658`).
class SharedSecondTicker {
  SharedSecondTicker({this.interval = const Duration(seconds: 1)});

  static final SharedSecondTicker instance = SharedSecondTicker();

  final Duration interval;
  final Set<VoidCallback> _listeners = <VoidCallback>{};
  Timer? _timer;
  bool _backgrounded = false;

  int get subscriberCount => _listeners.length;
  bool get isRunning => _timer != null;
  bool get isBackgrounded => _backgrounded;

  /// Subscribes [listener] to the shared 1s heartbeat and returns an idempotent
  /// unsubscribe callback.
  VoidCallback subscribe(VoidCallback listener) {
    _listeners.add(listener);
    if (!_backgrounded && _timer == null) {
      _startTimer();
    }
    bool disposed = false;
    return () {
      if (disposed) {
        return;
      }
      disposed = true;
      _listeners.remove(listener);
      if (_listeners.isEmpty) {
        _stopTimer();
      }
    };
  }

  /// Pauses or resumes the shared timer when the app transitions between
  /// foreground and background.
  void setBackgrounded(bool backgrounded) {
    if (_backgrounded == backgrounded) {
      return;
    }
    _backgrounded = backgrounded;
    if (_backgrounded) {
      _stopTimer();
    } else if (_listeners.isNotEmpty && _timer == null) {
      _startTimer();
      _dispatchTick();
    }
  }

  void _startTimer() {
    _timer ??= Timer.periodic(interval, (_) => _dispatchTick());
  }

  void _stopTimer() {
    _timer?.cancel();
    _timer = null;
  }

  void _dispatchTick() {
    if (_backgrounded || _listeners.isEmpty) {
      _stopTimer();
      return;
    }
    final List<VoidCallback> snapshot = List<VoidCallback>.from(_listeners);
    for (final VoidCallback cb in snapshot) {
      if (_listeners.contains(cb)) {
        cb();
      }
    }
    if (_listeners.isEmpty) {
      _stopTimer();
    }
  }

  /// Stops the shared timer, clears all subscribers, and resets foreground state.
  void clear() {
    _stopTimer();
    _listeners.clear();
    _backgrounded = false;
  }
}

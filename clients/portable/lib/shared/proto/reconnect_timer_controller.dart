import 'dart:async';

/// Encapsulates `PrimaryConnector`'s reconnect backoff timer and 1s unreachable
/// banner ticker under strict re-entrancy and background-suspend invariants (`BF-679`).
class ReconnectTimerController {
  Timer? _reconnectTimer;
  Timer? _unreachableTicker;
  bool _disposed = false;

  /// Whether a reconnect backoff timer is currently armed.
  bool get hasPendingReconnect => _reconnectTimer != null;

  /// Whether the 1s unreachable elapsed ticker is currently running.
  bool get isUnreachableTicking => _unreachableTicker != null;

  /// Whether [dispose] has permanently terminated this controller.
  bool get isDisposed => _disposed;

  /// Arms a single-shot reconnect timer for [delay].
  ///
  /// Clears `_reconnectTimer = null` strictly BEFORE invoking [onFire] so
  /// re-entrant reconnect scheduling inside a failed probe is never clobbered.
  void scheduleReconnect(Duration delay, Future<void> Function() onFire) {
    if (_disposed) {
      return;
    }
    cancelReconnect();
    _reconnectTimer = Timer(delay, () {
      _reconnectTimer = null;
      if (_disposed) {
        return;
      }
      unawaited(onFire());
    });
  }

  /// Starts the 1s unreachable elapsed ticker idempotently (`??=` semantics).
  void startUnreachableTicker(
    void Function() onTick, {
    Duration interval = const Duration(seconds: 1),
  }) {
    if (_disposed || _unreachableTicker != null) {
      return;
    }
    _unreachableTicker = Timer.periodic(interval, (_) {
      if (_disposed) {
        return;
      }
      onTick();
    });
  }

  /// Cancels any pending reconnect backoff timer.
  void cancelReconnect() {
    _reconnectTimer?.cancel();
    _reconnectTimer = null;
  }

  /// Stops the unreachable elapsed ticker if running.
  void stopUnreachableTicker() {
    _unreachableTicker?.cancel();
    _unreachableTicker = null;
  }

  /// Cancels both timers for background suspension WITHOUT setting `_disposed`,
  /// allowing clean foreground resumption (`BF-689`).
  void pauseForBackground() {
    cancelReconnect();
    stopUnreachableTicker();
  }

  /// Permanently cancels both timers and rejects all future scheduling.
  void dispose() {
    _disposed = true;
    cancelReconnect();
    stopUnreachableTicker();
  }
}

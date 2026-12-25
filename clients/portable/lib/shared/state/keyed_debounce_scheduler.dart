import 'dart:async';

/// Pure-Dart keyed trailing-edge debounce scheduler (`BF-679`).
///
/// Consolidates independent debounce channels (e.g. `'sync'`, `'todos'`,
/// `'topology'`) under a single lifecycle owner with zero stray timers after
/// `dispose()`.
class KeyedDebounceScheduler {
  final Map<String, Timer> _timers = <String, Timer>{};
  bool _disposed = false;

  /// Number of currently armed debounce timers.
  int get activeCount => _timers.length;

  /// Whether [dispose] has permanently closed this scheduler.
  bool get isDisposed => _disposed;

  /// Whether a pending timer is armed for [key].
  bool hasPending(String key) => _timers.containsKey(key);

  /// Arms or resets a trailing-edge timer for [key].
  /// Removes [key] BEFORE invoking [action] so re-entrant `schedule(key, ...)`
  /// calls inside [action] are preserved cleanly.
  void schedule(String key, Duration delay, void Function() action) {
    if (_disposed) {
      return;
    }
    _timers.remove(key)?.cancel();
    _timers[key] = Timer(delay, () {
      _timers.remove(key);
      if (_disposed) {
        return;
      }
      action();
    });
  }

  /// Cancels any pending timer for [key].
  void cancel(String key) {
    _timers.remove(key)?.cancel();
  }

  /// Cancels all armed timers without disposing the scheduler.
  void cancelAll() {
    for (final Timer t in _timers.values) {
      t.cancel();
    }
    _timers.clear();
  }

  /// Permanently cancels all timers and ignores future [schedule] calls.
  void dispose() {
    _disposed = true;
    cancelAll();
  }
}

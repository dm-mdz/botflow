import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/rendering.dart';

/// Single scroll-pin state machine for Flutter chat lists (`BF-569` + `BF-705`),
/// aligned with Desktop `virtual-list-helper.ts` (`PINNED` / `DETACHED` with
/// `100px` / `36px` hysteresis) and bounded initial bottom-settle convergence.
class ChatScrollPinController {
  ChatScrollPinController({
    int Function()? nowMsProvider,
  }) : _nowMs = nowMsProvider ?? _defaultNowMs;

  /// Distance from bottom required during explicit user scroll intent to detach.
  static const double unpinDistPx = 100.0;

  /// Distance from bottom at which a detached list automatically re-pins.
  static const double repinDistPx = 36.0;

  /// Distance from bottom at which the floating scroll-to-bottom button appears (`BF-494`).
  static const double scrollToBottomButtonThresholdPx = 180.0;

  /// Monotonic guard window (ms) protecting programmatic snaps from re-entrant scroll events.
  static const int progGuardMs = 120;

  /// Explicit user scroll intent window (ms) refreshed by drag/user scroll notifications.
  static const int userIntentMs = 350;

  /// Bounded post-frame settle passes for lazy non-reversed ListView expansion (`BF-705`).
  static const int maxInitialSettlePasses = 6;

  final int Function() _nowMs;
  bool _pinned = true;
  String _listKey = '';
  bool _userDragging = false;
  int _userIntentUntilMs = 0;
  int _progGuardUntilMs = 0;
  bool _settlingToBottom = false;
  int _settlePassesRemaining = 0;
  double _lastSettleMaxExtent = -1.0;
  double _lastObservedPixels = -1.0;

  static int _defaultNowMs() => DateTime.now().millisecondsSinceEpoch;

  bool get pinned => _pinned;
  String get listKey => _listKey;
  bool get isSettlingToBottom => _settlingToBottom;

  /// Starts a bounded initial bottom-settle pass (`<= 6` frames, 0 timers).
  void beginInitialBottomSettle({int passes = maxInitialSettlePasses}) {
    _pinned = true;
    _userDragging = false;
    _userIntentUntilMs = 0;
    _settlingToBottom = true;
    _settlePassesRemaining = passes;
    _lastSettleMaxExtent = -1.0;
    _progGuardUntilMs = _nowMs() + progGuardMs;
  }

  /// Cancels any active initial bottom-settle pass immediately.
  void cancelBottomSettle() {
    _settlingToBottom = false;
    _settlePassesRemaining = 0;
    _lastSettleMaxExtent = -1.0;
  }

  /// Advances initial bottom-settle by one frame; returns `true` iff another
  /// post-frame convergence check is still needed.
  bool stepBottomSettle(ScrollController controller) {
    if (!_pinned || !_settlingToBottom || !controller.hasClients) {
      cancelBottomSettle();
      return false;
    }
    final ScrollPosition pos = controller.position;
    final double maxExt = pos.maxScrollExtent;
    final double dist = maxExt - pos.pixels;
    final bool extentGrew =
        _lastSettleMaxExtent >= 0 && (maxExt - _lastSettleMaxExtent) > 0.5;
    _lastSettleMaxExtent = maxExt;

    if (dist > 0.5) {
      _progGuardUntilMs = _nowMs() + progGuardMs;
      _lastObservedPixels = maxExt;
      controller.jumpTo(maxExt);
      _settlePassesRemaining -= 1;
      if (_settlePassesRemaining <= 0) {
        cancelBottomSettle();
        return false;
      }
      return true;
    }
    if (extentGrew && _settlePassesRemaining > 1) {
      _settlePassesRemaining -= 1;
      return true;
    }
    cancelBottomSettle();
    return false;
  }

  /// Reacts to Flutter's `ScrollMetricsNotification` when lazy list items expand
  /// `maxScrollExtent` during initial bottom settle (0 timers, 0 scroll-steal).
  bool handleScrollMetricsNotification(
    ScrollMetricsNotification notification,
    ScrollController controller,
  ) {
    if (notification.depth != 0 || notification.metrics.axis != Axis.vertical) {
      return false;
    }
    if (!_pinned || !_settlingToBottom || _userDragging) {
      return false;
    }
    if (notification.metrics.extentAfter > 0.5) {
      stepBottomSettle(controller);
      return true;
    }
    return false;
  }

  /// Resets pin state unconditionally whenever the logical list key changes
  /// (`${perspective}:${anchorBotId}:${convId}`). Returns `true` on real switches.
  bool onListKeyChanged(String nextKey) {
    if (nextKey == _listKey) {
      return false;
    }
    final bool switched = _listKey.isNotEmpty;
    _listKey = nextKey;
    _pinned = true;
    _userDragging = false;
    _userIntentUntilMs = 0;
    _lastObservedPixels = -1.0;
    cancelBottomSettle();
    if (switched) {
      _progGuardUntilMs = _nowMs() + progGuardMs;
    }
    return switched;
  }

  /// Processes a [ScrollNotification], immediately cancelling bottom-settle on
  /// any user drag OR non-guard programmatic jump away from bottom, detaching under
  /// explicit user intent (`> unpinDistPx`) and re-pinning at `<= repinDistPx`.
  bool handleScrollNotification(ScrollNotification notification) {
    if (notification.depth != 0 || notification.metrics.axis != Axis.vertical) {
      return false;
    }
    final int now = _nowMs();
    final double pixels = notification.metrics.pixels;
    final double dist =
        math.max(0.0, notification.metrics.maxScrollExtent - pixels);
    bool explicitUserDrag = false;

    if (notification is ScrollStartNotification &&
        notification.dragDetails != null) {
      _userDragging = true;
      _userIntentUntilMs = now + userIntentMs;
      explicitUserDrag = true;
    } else if (notification is ScrollUpdateNotification &&
        notification.dragDetails != null) {
      _userDragging = true;
      _userIntentUntilMs = now + userIntentMs;
      explicitUserDrag = true;
    } else if (notification is UserScrollNotification) {
      if (notification.direction != ScrollDirection.idle) {
        _userDragging = true;
        _userIntentUntilMs = now + userIntentMs;
        if (notification.direction == ScrollDirection.forward) {
          explicitUserDrag = true;
        }
      } else {
        _userDragging = false;
      }
    } else if (notification is ScrollEndNotification) {
      _userDragging = false;
    }

    // Immediately cancel settle on user drag OR non-guard programmatic jump upward.
    final bool movedUpward =
        _lastObservedPixels >= 0 && pixels < (_lastObservedPixels - 0.5);
    final bool nonGuardProgrammaticAway =
        notification is ScrollUpdateNotification &&
            notification.dragDetails == null &&
            dist > 0.5 &&
            (movedUpward || now > _progGuardUntilMs);
    if (_settlingToBottom && (explicitUserDrag || nonGuardProgrammaticAway)) {
      cancelBottomSettle();
      if (movedUpward && dist > unpinDistPx) {
        _pinned = false;
      }
    } else if (nonGuardProgrammaticAway && movedUpward && dist > unpinDistPx) {
      _pinned = false;
    }
    _lastObservedPixels = pixels;

    return evaluateMetrics(notification.metrics, nowMs: now);
  }

  /// Pure distance evaluator exposed for deterministic metrics inspection.
  bool evaluateMetrics(ScrollMetrics metrics, {int? nowMs}) {
    final int now = nowMs ?? _nowMs();
    final double dist = math.max(0.0, metrics.maxScrollExtent - metrics.pixels);
    final bool hasUserIntent = _userDragging || now <= _userIntentUntilMs;
    final bool inProgGuard = now <= _progGuardUntilMs && !_userDragging;

    if (!inProgGuard) {
      if (_pinned) {
        if (hasUserIntent && dist > unpinDistPx) {
          _pinned = false;
        }
      } else if (dist <= repinDistPx) {
        _pinned = true;
      }
    }
    if (_settlingToBottom && _pinned) {
      return false;
    }
    return dist >= scrollToBottomButtonThresholdPx;
  }

  /// Returns true when the floating scroll-to-bottom button should be visible.
  bool shouldShowScrollToBottom(ScrollPosition position) {
    if (_settlingToBottom && _pinned) {
      return false;
    }
    final double dist = math.max(0.0, position.maxScrollExtent - position.pixels);
    return dist >= scrollToBottomButtonThresholdPx;
  }

  /// Snaps to the exact bottom in a single frame when content grows while `PINNED`.
  /// Never pulls the user down when `DETACHED`.
  bool onContentGrew(ScrollController controller) {
    if (!_pinned || !controller.hasClients) {
      return false;
    }
    final ScrollPosition pos = controller.position;
    final double maxExt = pos.maxScrollExtent;
    _progGuardUntilMs = _nowMs() + progGuardMs;
    if ((maxExt - pos.pixels).abs() > 0.5) {
      _lastObservedPixels = maxExt;
      controller.jumpTo(maxExt);
    }
    return true;
  }

  /// Unconditionally restores `PINNED` and scrolls to the bottom (send / tap-to-bottom / reset).
  Future<void> forcePinToBottom(
    ScrollController controller, {
    bool animate = false,
  }) async {
    cancelBottomSettle();
    _pinned = true;
    _userDragging = false;
    _userIntentUntilMs = 0;
    _progGuardUntilMs = _nowMs() + progGuardMs;
    if (!controller.hasClients) {
      return;
    }
    final double target = controller.position.maxScrollExtent;
    if (animate && (target - controller.position.pixels).abs() > 4.0) {
      await controller.animateTo(
        target,
        duration: const Duration(milliseconds: 220),
        curve: Curves.easeOutCubic,
      );
      if (!controller.hasClients || !_pinned) {
        return;
      }
    }
    final double finalMax = controller.position.maxScrollExtent;
    if ((finalMax - controller.position.pixels).abs() > 0.5) {
      _progGuardUntilMs = _nowMs() + progGuardMs;
      _lastObservedPixels = finalMax;
      controller.jumpTo(finalMax);
    }
  }
}

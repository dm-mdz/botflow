import 'dart:async';

import 'package:flutter/services.dart';

/// Lifecycle states emitted by `botflow.native/lifecycle_privacy/events`.
enum PortableLifecycleEvent {
  inactive,
  paused,
  resumed;

  static PortableLifecycleEvent? fromWire(Object? raw) {
    switch (raw) {
      case 'inactive':
        return PortableLifecycleEvent.inactive;
      case 'paused':
      case 'hidden':
        return PortableLifecycleEvent.paused;
      case 'resumed':
      case 'active':
        return PortableLifecycleEvent.resumed;
      default:
        return null;
    }
  }
}

/// Unified native channel wrapper for `botflow.native/lifecycle_privacy`.
/// - `inactive`: transient focus loss without closing sockets or sending KILL.
/// - `paused`: requests short background grace window (`<= 200ms`) and invokes
///   `< 100ms` emergency kill callback.
class LifecyclePrivacyChannel {
  LifecyclePrivacyChannel({
    MethodChannel? methodChannel,
    EventChannel? eventChannel,
  })  : _methodChannel = methodChannel ?? const MethodChannel(channelName),
        _eventChannel = eventChannel ?? const EventChannel(eventsChannelName);

  static const String channelName = 'botflow.native/lifecycle_privacy';
  static const String eventsChannelName =
      'botflow.native/lifecycle_privacy/events';

  final MethodChannel _methodChannel;
  final EventChannel _eventChannel;

  Stream<PortableLifecycleEvent>? _cachedStream;

  Stream<PortableLifecycleEvent> get events {
    _cachedStream ??= _eventChannel
        .receiveBroadcastStream()
        .map<PortableLifecycleEvent?>(PortableLifecycleEvent.fromWire)
        .where((PortableLifecycleEvent? e) => e != null)
        .cast<PortableLifecycleEvent>();
    return _cachedStream!;
  }

  Future<int?> requestBgGrace({
    int maxMs = 200,
    String reason = 'bf_media_kill',
  }) async {
    try {
      final Object? res = await _methodChannel.invokeMethod<Object?>(
        'requestBgGrace',
        <String, Object?>{'maxMs': maxMs, 'reason': reason},
      );
      if (res is int) {
        return res;
      }
      if (res is Map<Object?, Object?>) {
        final Object? id = res['requestId'] ?? res['taskId'];
        if (id is int) {
          return id;
        }
      }
      return null;
    } on PlatformException {
      return null;
    } on MissingPluginException {
      return null;
    }
  }

  Future<void> endBgGrace(int taskId) async {
    try {
      await _methodChannel.invokeMethod<void>(
        'endBgGrace',
        <String, Object?>{'taskId': taskId, 'requestId': taskId},
      );
    } on PlatformException {
      // Ignore cleanup errors.
    } on MissingPluginException {
      // Ignore in unit tests.
    }
  }

  /// Moves the Android task to background instead of destroying `MainActivity`
  /// when the user presses Back at root (`BF-373`). No-op on non-Android hosts.
  Future<bool> moveTaskToBack() async {
    try {
      final Object? moved =
          await _methodChannel.invokeMethod<Object?>('moveTaskToBack');
      return moved == true;
    } on PlatformException {
      return false;
    } on MissingPluginException {
      return false;
    }
  }

  /// Applies standard BotFlow lifecycle emergency-kill policy (`BF-667`: no privacy blur curtain).
  Future<void> handleLifecycleEvent(
    PortableLifecycleEvent event, {
    required Future<void> Function() onPausedEmergencyKill,
    void Function()? onResumed,
  }) async {
    switch (event) {
      case PortableLifecycleEvent.inactive:
        // Never drop socket or trigger KILL on transient focus loss.
        return;
      case PortableLifecycleEvent.paused:
        final int? graceId = await requestBgGrace(maxMs: 200);
        try {
          await onPausedEmergencyKill();
        } finally {
          if (graceId != null) {
            await endBgGrace(graceId);
          }
        }
      case PortableLifecycleEvent.resumed:
        onResumed?.call();
    }
  }
}

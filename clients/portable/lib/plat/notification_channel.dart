import 'package:flutter/services.dart';

/// Parsed deep-link target delivered when a user taps a native Android notification.
class PortableNotificationRoute {
  const PortableNotificationRoute({
    required this.routeKind,
    this.convId = 0,
    this.projId = 0,
    this.tag = '',
  });

  /// `'approval'` | `'message'`
  final String routeKind;
  final int convId;
  final int projId;
  final String tag;

  static PortableNotificationRoute? tryParse(Object? raw) {
    if (raw is! Map<Object?, Object?>) {
      return null;
    }
    final String kind = (raw['route_kind'] ?? raw['routeKind'] ?? '')
        .toString()
        .trim()
        .toLowerCase();
    if (kind.isEmpty) {
      return null;
    }
    final Object? rawConv = raw['conv_id'] ?? raw['convId'];
    final Object? rawProj = raw['proj_id'] ?? raw['projId'];
    final int convId = rawConv is num
        ? rawConv.toInt()
        : int.tryParse((rawConv ?? '').toString().trim()) ?? 0;
    final int projId = rawProj is num
        ? rawProj.toInt()
        : int.tryParse((rawProj ?? '').toString().trim()) ?? 0;
    final String tag = (raw['tag'] ?? '').toString().trim();
    return PortableNotificationRoute(
      routeKind: kind,
      convId: convId,
      projId: projId,
      tag: tag,
    );
  }
}

/// Platform-neutral contract for native system notifications (`BF-652`).
abstract class PortableNotificationPlatform {
  Future<bool> ensurePermission();

  Future<bool> showNotification({
    required String tag,
    required String channel,
    required String title,
    required String body,
    required String routeKind,
    int convId = 0,
    int projId = 0,
    bool highRisk = false,
  });

  Future<void> cancelNotification(String tag);

  Future<void> syncActiveApprovalTags(Set<String> activeTags);

  Future<PortableNotificationRoute?> consumePendingLaunchRoute();

  void setTapHandler(void Function(PortableNotificationRoute route)? onTap);
}

/// Android MethodChannel implementation backed by `BfNotificationBridge.kt`.
/// All channel calls gracefully degrade on `MissingPluginException` / `PlatformException`
/// so iOS, desktop tests, and headless hosts never throw.
class MethodChannelNotificationPlatform implements PortableNotificationPlatform {
  MethodChannelNotificationPlatform({MethodChannel? channel})
      : _channel = channel ?? const MethodChannel(channelName) {
    _channel.setMethodCallHandler(_handleNativeCall);
  }

  static const String channelName = 'botflow.native/notifications';

  final MethodChannel _channel;
  void Function(PortableNotificationRoute route)? _onTap;

  Future<Object?> _handleNativeCall(MethodCall call) async {
    if (call.method == 'onNotificationTap') {
      final PortableNotificationRoute? route =
          PortableNotificationRoute.tryParse(call.arguments);
      if (route != null) {
        _onTap?.call(route);
      }
    }
    return null;
  }

  @override
  void setTapHandler(void Function(PortableNotificationRoute route)? onTap) {
    _onTap = onTap;
  }

  @override
  Future<bool> ensurePermission() async {
    try {
      final bool? granted =
          await _channel.invokeMethod<bool>('ensurePermission');
      return granted ?? false;
    } on MissingPluginException {
      return false;
    } on PlatformException {
      return false;
    }
  }

  @override
  Future<bool> showNotification({
    required String tag,
    required String channel,
    required String title,
    required String body,
    required String routeKind,
    int convId = 0,
    int projId = 0,
    bool highRisk = false,
  }) async {
    try {
      final bool? posted = await _channel.invokeMethod<bool>(
        'showNotification',
        <String, Object?>{
          'tag': tag,
          'channel': channel,
          'title': title,
          'body': body,
          'route_kind': routeKind,
          'conv_id': convId,
          'proj_id': projId,
          'high_risk': highRisk,
        },
      );
      return posted ?? false;
    } on MissingPluginException {
      return false;
    } on PlatformException {
      return false;
    }
  }

  @override
  Future<void> cancelNotification(String tag) async {
    final String trimmed = tag.trim();
    if (trimmed.isEmpty) {
      return;
    }
    try {
      await _channel.invokeMethod<void>(
        'cancelNotification',
        <String, Object?>{'tag': trimmed},
      );
    } on MissingPluginException {
      // Non-Android / headless test host: silent no-op.
    } on PlatformException {
      // Non-fatal: keep app responsive if system notification service is unavailable.
    }
  }

  @override
  Future<void> syncActiveApprovalTags(Set<String> activeTags) async {
    try {
      await _channel.invokeMethod<void>(
        'syncActiveApprovalTags',
        <String, Object?>{'active_tags': activeTags.toList(growable: false)},
      );
    } on MissingPluginException {
      // Non-Android / headless test host: silent no-op.
    } on PlatformException {
      // Non-fatal.
    }
  }

  @override
  Future<PortableNotificationRoute?> consumePendingLaunchRoute() async {
    try {
      final Object? raw =
          await _channel.invokeMethod<Object?>('consumePendingLaunchRoute');
      return PortableNotificationRoute.tryParse(raw);
    } on MissingPluginException {
      return null;
    } on PlatformException {
      return null;
    }
  }
}

/// No-op implementation for non-Android platforms (iOS / macOS / headless unit tests).
class NoopNotificationPlatform implements PortableNotificationPlatform {
  @override
  Future<bool> ensurePermission() async => false;

  @override
  Future<bool> showNotification({
    required String tag,
    required String channel,
    required String title,
    required String body,
    required String routeKind,
    int convId = 0,
    int projId = 0,
    bool highRisk = false,
  }) async =>
      false;

  @override
  Future<void> cancelNotification(String tag) async {}

  @override
  Future<void> syncActiveApprovalTags(Set<String> activeTags) async {}

  @override
  Future<PortableNotificationRoute?> consumePendingLaunchRoute() async => null;

  @override
  void setTapHandler(void Function(PortableNotificationRoute route)? onTap) {}
}

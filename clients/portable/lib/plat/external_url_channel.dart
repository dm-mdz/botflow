import 'package:flutter/services.dart';

/// Independent platform MethodChannel (`botflow/external_url`) opening external
/// `http` / `https` URLs in the system browser without relying on removed tsnet bridges.
class ExternalUrlChannel {
  ExternalUrlChannel({MethodChannel? channel})
      : _channel = channel ?? const MethodChannel(channelName);

  static const String channelName = 'botflow/external_url';

  final MethodChannel _channel;

  /// Validates [url] (`http` or `https` with a non-empty host) and delegates
  /// opening to the native host platform.
  Future<bool> openUrl(String url) async {
    final String trimmed = url.trim();
    final Uri? uri = Uri.tryParse(trimmed);
    if (uri == null ||
        (uri.scheme != 'http' && uri.scheme != 'https') ||
        uri.host.isEmpty) {
      return false;
    }
    try {
      final Object? result = await _channel.invokeMethod<Object?>(
        'openUrl',
        <String, Object?>{'url': trimmed},
      );
      return result == true;
    } on Object {
      return false;
    }
  }
}

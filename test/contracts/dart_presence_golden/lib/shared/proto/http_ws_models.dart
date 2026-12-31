import 'dart:convert';

import 'primary_connector.dart';

/// Connection target configuration for real HTTP + WebSocket direct link to C11 `botflow-core`.
class PrimaryConnectionConfig {
  const PrimaryConnectionConfig({
    required this.host,
    this.port = defaultHttpPort,
    this.scheme = 'http',
    this.authToken = '',
    this.spkiFingerprint = '',
    this.deviceId = '',
    this.accountName = '',
    this.groupPubKeyHex = '',
    this.connectTimeout = const Duration(seconds: 6),
    this.requestTimeout = const Duration(seconds: 12),
  });

  /// Default HTTP/WS control & RPC port exposed by desktop `botflow-core`
  /// (decoupled from binary peer control `:41688` and sync TLS `:41690`).
  static const int defaultHttpPort = 41689;

  final String host;
  final int port;
  final String scheme;
  final String authToken;
  final String spkiFingerprint;
  final String deviceId;
  final String accountName;
  final String groupPubKeyHex;
  final Duration connectTimeout;
  final Duration requestTimeout;

  String get normalizedScheme =>
      scheme.trim().toLowerCase() == 'https' ? 'https' : 'http';

  String get wsScheme => normalizedScheme == 'https' ? 'wss' : 'ws';

  String get baseHttpUrl => '$normalizedScheme://$host:$port';

  String get wsUrl => '$wsScheme://$host:$port/ws';

  PrimaryEndpoint toEndpoint() {
    final String effectiveSpki = spkiFingerprint.trim().isNotEmpty
        ? spkiFingerprint.trim()
        : 'http-lan:$host:$port';
    return PrimaryEndpoint(
      deviceId: deviceId.trim().isNotEmpty ? deviceId.trim() : host,
      host: host,
      port: port,
      spkiFingerprint: effectiveSpki,
    );
  }

  PrimaryConnectionConfig copyWith({
    String? host,
    int? port,
    String? scheme,
    String? authToken,
    String? spkiFingerprint,
    String? deviceId,
    String? accountName,
    String? groupPubKeyHex,
  }) {
    return PrimaryConnectionConfig(
      host: host ?? this.host,
      port: port ?? this.port,
      scheme: scheme ?? this.scheme,
      authToken: authToken ?? this.authToken,
      spkiFingerprint: spkiFingerprint ?? this.spkiFingerprint,
      deviceId: deviceId ?? this.deviceId,
      accountName: accountName ?? this.accountName,
      groupPubKeyHex: groupPubKeyHex ?? this.groupPubKeyHex,
      connectTimeout: connectTimeout,
      requestTimeout: requestTimeout,
    );
  }
}

/// Connectivity test diagnostic result from live `dm.ping` + `dm.hello`.
class PrimaryConnectivityResult {
  const PrimaryConnectivityResult({
    required this.ok,
    this.rttMs = 0,
    this.deviceId = '',
    this.bootId = '',
    this.protoVer = 0,
    this.errorMessage,
  });

  final bool ok;
  final int rttMs;
  final String deviceId;
  final String bootId;
  final int protoVer;
  final String? errorMessage;
}

typedef PushEnvelopeSink = void Function({
  required int topic,
  required int seq,
  required Map<String, Object?> payload,
});

typedef VoidCallback = void Function();

/// Classifies HTTP / RPC error status & message into `'auth'` vs `'server'`.
String classifyHttpErrorKind(int statusCode, String errName, String errMsg) {
  if (statusCode == 401 || statusCode == 403) {
    return 'auth';
  }
  final String lower = '$errName $errMsg'.toLowerCase();
  if (lower.contains('unauthorized') ||
      lower.contains('credentials rejected') ||
      lower.contains('bad_token') ||
      lower.contains('invalid auth token') ||
      lower.contains('invalid passphrase') ||
      lower.contains('wrong passphrase') ||
      lower.contains('dm_perm')) {
    return 'auth';
  }
  return 'server';
}

/// Normalizes an untyped JSON map into `Map<String, Object?>`.
Map<String, Object?> normalizeHttpJsonMap(Object? raw) {
  if (raw is! Map<Object?, Object?>) {
    return <String, Object?>{};
  }
  final Map<String, Object?> out = <String, Object?>{};
  raw.forEach((Object? k, Object? v) {
    if (k != null) {
      out[k.toString()] = v;
    }
  });
  return out;
}

/// Builds a normalized HTTP/RPC failure map from an error response envelope.
Map<String, Object?> extractHttpRpcErrorResponse(
  int statusCode,
  Map<String, Object?> env,
) {
  final Map<String, Object?> errObj = normalizeHttpJsonMap(env['error']);
  final Object? errCode = errObj['code'] ?? env['error_code'] ?? statusCode;
  final String errName = (errObj['name'] ?? '').toString();
  final String errMsg = (errObj['message'] ??
          errObj['name'] ??
          env['error_message'] ??
          env['message'] ??
          (env['error'] is String ? env['error'] : null) ??
          '请求失败（HTTP $statusCode）')
      .toString();
  return <String, Object?>{
    'ok': false,
    'http_status': statusCode,
    'error_code': errCode is num ? errCode.toInt() : statusCode,
    'error_kind': classifyHttpErrorKind(statusCode, errName, errMsg),
    if (errName.isNotEmpty) 'error_name': errName,
    'error_message': errMsg,
    'error': errMsg,
  };
}

/// Best-effort JSON map decoder for raw String / UTF-8 byte WebSocket frames.
Map<String, Object?>? tryDecodeHttpJsonMap(Object? raw) {
  try {
    final String text = raw is String
        ? raw
        : (raw is List<int> ? utf8.decode(raw, allowMalformed: true) : '');
    if (text.isEmpty) {
      return null;
    }
    final Object? parsed = jsonDecode(text);
    if (parsed is Map<Object?, Object?>) {
      return normalizeHttpJsonMap(parsed);
    }
  } on Object {
    // Ignore malformed inbound frames.
  }
  return null;
}

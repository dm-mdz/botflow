import 'package:flutter/services.dart';

import '../shared/proto/gen/wire.gen.dart';

/// Parsed pairing payload from QR code (`botflow://account-pair` or `enroll/v1`).
class PairingQrPayload {
  const PairingQrPayload({
    required this.schemeType,
    required this.host,
    required this.port,
    required this.accountId,
    required this.spkiFingerprint,
    required this.issuedAtMs,
    required this.expiresAtMs,
    required this.signatureHex,
    this.token,
    this.groupRef,
    this.publicKeyHex,
    this.rawSignedPayload,
  });

  final String schemeType;
  final String host;
  final int port;
  final String accountId;
  final String spkiFingerprint;
  final int issuedAtMs;
  final int expiresAtMs;
  final String signatureHex;
  final String? token;
  final String? groupRef;
  final String? publicKeyHex;
  final String? rawSignedPayload;

  bool isExpiredAt(int nowMs, {int maxValidityMs = 300000}) {
    if (expiresAtMs <= 0) {
      return true;
    }
    if (issuedAtMs > 0) {
      if (expiresAtMs <= issuedAtMs) {
        return true;
      }
      if (expiresAtMs - issuedAtMs > maxValidityMs) {
        return true;
      }
      return nowMs > expiresAtMs || nowMs + 60000 < issuedAtMs;
    }
    // C11 `bf_cluster_issue_qr` carries `exp` without `ts`: enforce exp window.
    if (nowMs > expiresAtMs) {
      return true;
    }
    if (expiresAtMs - nowMs > maxValidityMs + 60000) {
      return true;
    }
    return false;
  }
}

/// Mandatory signature verification hook for QR pairing payloads (fail-closed).
typedef QrSignatureVerifier = bool Function(
  String canonicalPayload,
  String signatureHex,
);

/// Result of parsing and validating a scanned QR string.
class QrParseResult {
  const QrParseResult._({
    this.payload,
    this.errorCode,
    this.errorMessage,
  });

  factory QrParseResult.ok(PairingQrPayload payload) {
    return QrParseResult._(payload: payload);
  }

  factory QrParseResult.err(String code, String message) {
    return QrParseResult._(errorCode: code, errorMessage: message);
  }

  final PairingQrPayload? payload;
  final String? errorCode;
  final String? errorMessage;

  bool get isOk => payload != null;
}

/// Unified native channel wrapper for `botflow.native/qr_scanner`.
class QrScannerChannel {
  QrScannerChannel({MethodChannel? channel})
      : _channel = channel ?? const MethodChannel(channelName);

  static const String channelName = 'botflow.native/qr_scanner';
  static const int maxQrValiditySeconds = 300;
  static const int maxQrValidityMs = maxQrValiditySeconds * 1000;

  final MethodChannel _channel;

  /// Invokes platform camera QR scanner (Android CameraX+ZXing / iOS AVFoundation / Harmony ScanKit).
  /// Returns `null` if user cancelled; throws [PlatformException] with `ERR_PERM_DENIED` if camera permission denied.
  Future<String?> scanQrCode() async {
    return _channel.invokeMethod<String>('scanQrCode');
  }

  /// Builds canonical signed text including `token` to prevent MITM token tampering.
  /// For C11 `bf_cluster_issue_qr` URIs, returns the exact unsigned URI prefix before `&sig=`.
  static String buildCanonicalPayload(PairingQrPayload payload) {
    if (payload.rawSignedPayload != null &&
        payload.rawSignedPayload!.isNotEmpty) {
      return payload.rawSignedPayload!;
    }
    final String safeToken = payload.token ?? '';
    return '${payload.schemeType}|${payload.host}:${payload.port}|'
        '${payload.accountId}|${payload.spkiFingerprint}|'
        '${payload.issuedAtMs}|${payload.expiresAtMs}|$safeToken';
  }

  /// Parses C11 `botflow://account-pair?account=...&group=...&token=...&exp=...&sig=...`
  /// as well as `botflow://account-pair?host=...&port=...&acct=...&spki=...&ts=...&sig=...`
  /// and `botflow://enroll/v1?...` (and `enroll/v1?...`), enforcing required fields,
  /// 300s validity window, and mandatory signature verification.
  static QrParseResult parseAndValidate(
    String rawValue, {
    required QrSignatureVerifier verifySignature,
    bool verifySignatureLocally = true,
    int? nowMs,
  }) {
    final String trimmed = rawValue.trim();
    if (trimmed.isEmpty) {
      return QrParseResult.err('ERR_EMPTY', '二维码内容为空');
    }

    final Uri? uri = Uri.tryParse(trimmed);
    if (uri == null) {
      return QrParseResult.err('ERR_FORMAT', '无法识别的二维码格式');
    }

    final String schemeType;
    if (uri.scheme == 'botflow' && uri.host == 'account-pair') {
      schemeType = 'account-pair';
    } else if ((uri.scheme == 'botflow' &&
            uri.host == 'enroll' &&
            uri.path == '/v1') ||
        trimmed.startsWith('enroll/v1?')) {
      schemeType = 'enroll/v1';
    } else {
      return QrParseResult.err(
        'ERR_UNSUPPORTED_SCHEME',
        '仅支持 botflow://account-pair 或 enroll/v1 配对二维码',
      );
    }

    final Map<String, String> q = uri.queryParameters;
    final String host = (q['host'] ?? q['ep'] ?? '').trim();
    final String? rawPortStr = q['port']?.trim();
    final int parsedPort = rawPortStr != null && rawPortStr.isNotEmpty
        ? (int.tryParse(rawPortStr) ?? -1)
        : 0;
    final String accountId =
        (q['acct'] ?? q['account_id'] ?? q['account'] ?? '').trim();
    final String groupRef = (q['group'] ?? '').trim();
    final String spki = (q['spki'] ?? '').trim();
    final String pubKeyHex =
        (q['pubkey'] ?? q['pub'] ?? q['ed25519_pub'] ?? '').trim();
    final String sig = (q['sig'] ?? '').trim();
    final String? token = q['token']?.trim();
    final int issuedMs = _parseEpochMs(q['ts'] ?? q['iat']);
    final int rawExpMs = _parseEpochMs(q['exp']);
    final int expiresMs = rawExpMs > 0
        ? rawExpMs
        : (issuedMs > 0 ? issuedMs + maxQrValidityMs : 0);

    final bool isC11ClusterQr =
        schemeType == 'account-pair' &&
        q.containsKey('account') &&
        groupRef.isNotEmpty &&
        rawExpMs > 0 &&
        issuedMs == 0;

    final int port =
        (!isC11ClusterQr && parsedPort == 0) ? WireChannels.ctrlPort : parsedPort;

    if (!isC11ClusterQr) {
      if (host.isEmpty || port <= 0 || port > 65535) {
        return QrParseResult.err('ERR_ENDPOINT', '二维码缺少有效主设备地址');
      }
      if (accountId.isEmpty || spki.isEmpty) {
        return QrParseResult.err('ERR_FIELDS', '二维码缺少账号或证书指纹信息');
      }
    } else {
      if (port < 0 || port > 65535) {
        return QrParseResult.err('ERR_ENDPOINT', '二维码端口无效');
      }
      if (accountId.isEmpty || groupRef.isEmpty || (token?.isEmpty ?? true)) {
        return QrParseResult.err('ERR_FIELDS', '配对二维码缺少账号、群组或一次性令牌');
      }
    }

    if (sig.isEmpty) {
      return QrParseResult.err('ERR_SIG_MISSING', '二维码缺少安全签名');
    }

    String? rawSignedPrefix;
    if (isC11ClusterQr) {
      final int sigIdx = trimmed.indexOf('&sig=');
      if (sigIdx <= 0) {
        return QrParseResult.err('ERR_SIG_MISSING', '二维码签名段格式无效');
      }
      rawSignedPrefix = trimmed.substring(0, sigIdx);
    }

    final PairingQrPayload payload = PairingQrPayload(
      schemeType: schemeType,
      host: host,
      port: port,
      accountId: accountId,
      spkiFingerprint: spki,
      issuedAtMs: issuedMs,
      expiresAtMs: expiresMs,
      signatureHex: sig,
      token: (token == null || token.isEmpty) ? null : token,
      groupRef: groupRef.isEmpty ? null : groupRef,
      publicKeyHex: pubKeyHex.isEmpty ? null : pubKeyHex,
      rawSignedPayload: rawSignedPrefix,
    );

    final int checkNowMs = nowMs ?? DateTime.now().millisecondsSinceEpoch;
    if (payload.isExpiredAt(checkNowMs, maxValidityMs: maxQrValidityMs)) {
      return QrParseResult.err(
        'ERR_EXPIRED',
        '配对二维码已超过 300 秒有效期，请在电脑端重新生成',
      );
    }

    if (verifySignatureLocally) {
      final String canonical = buildCanonicalPayload(payload);
      if (!verifySignature(canonical, sig)) {
        return QrParseResult.err('ERR_SIG_INVALID', '二维码签名校验失败，已拒绝配对');
      }
    } else {
      // Cold-start first-time pairing with no locally pinned public key yet:
      // still enforce strict 64-byte (128-hex) Ed25519 signature shape before
      // delegating authoritative verification to the primary C11 core.
      final RegExp hex128 = RegExp(r'^[0-9a-fA-F]{128}$');
      if (!hex128.hasMatch(sig)) {
        return QrParseResult.err('ERR_SIG_INVALID', '配对码安全签名格式无效，已拒绝配对');
      }
    }

    return QrParseResult.ok(payload);
  }

  static int _parseEpochMs(String? raw) {
    if (raw == null || raw.isEmpty) {
      return 0;
    }
    final int? parsed = int.tryParse(raw);
    if (parsed == null || parsed <= 0) {
      return 0;
    }
    // Accept either epoch seconds (10 digits) or epoch milliseconds (13 digits).
    return parsed < 100000000000 ? parsed * 1000 : parsed;
  }
}

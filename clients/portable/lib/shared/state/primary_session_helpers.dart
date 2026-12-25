import 'dart:convert';
import 'dart:io';

import 'package:flutter/services.dart';

import '../../plat/secure_storage_channel.dart';
import '../diag/client_diag_ring.dart';
import '../proto/http_ws_transport.dart';
import 'primary_session_hydrator.dart';

/// Structured failure category surfaced to login UI so network/port errors are
/// never misreported as wrong credentials.
enum EnrollmentErrorKind {
  none,
  peerNotFound,
  authRejected,
  networkUnreachable,
  other,
}

/// Shared enrollment error classification & secure credential storage helpers
/// for [PrimarySessionController].
abstract final class PrimarySessionHelpers {
  static const String storageKey = 'botflow.portable.primary_session.v1';

  /// Generous 5s timeout for Android StrongBox/TEE & iOS Keychain hardware I/O (`BF-373`).
  static const Duration mobileStorageTimeout = Duration(seconds: 5);

  /// Uses 5s on real mobile hosts (Android/iOS) and 500ms on desktop/headless test hosts.
  static Duration get defaultStorageTimeout =>
      (Platform.isAndroid || Platform.isIOS)
          ? mobileStorageTimeout
          : const Duration(milliseconds: 500);

  static String displayHost(PrimaryConnectionConfig cfg) => cfg.host.trim();

  static int displayPort(PrimaryConnectionConfig cfg) =>
      cfg.port > 0 ? cfg.port : PrimaryConnectionConfig.defaultHttpPort;

  /// Classifies an enrollment/connect failure response into a transparent
  /// user-facing message distinguishing credential mismatch (401) from
  /// network/port reachability errors.
  static ({EnrollmentErrorKind kind, String message}) classifyEnrollmentFailure({
    required Map<String, Object?> response,
    required String targetHost,
    required int targetPort,
  }) {
    final int httpStatus = (response['http_status'] as num?)?.toInt() ?? 0;
    final String errorKind = (response['error_kind'] ?? '').toString().trim();
    final String rawMsg =
        (response['error_message'] ?? response['error'] ?? '').toString().trim();
    final String lower = rawMsg.toLowerCase();

    final bool isAuth = errorKind == 'auth' ||
        httpStatus == 401 ||
        httpStatus == 403 ||
        lower.contains('401') ||
        lower.contains('unauthorized') ||
        lower.contains('credentials rejected') ||
        lower.contains('bad_token') ||
        lower.contains('invalid auth token') ||
        lower.contains('invalid passphrase') ||
        lower.contains('wrong passphrase') ||
        rawMsg.contains('登录凭据无效') ||
        rawMsg.contains('已过期') ||
        rawMsg.contains('未授权') ||
        rawMsg.contains('口令错误');
    if (isAuth) {
      return (
        kind: EnrollmentErrorKind.authRejected,
        message: '账号或口令与主电脑不匹配（请确认主电脑已登录同一账号且口令一致）',
      );
    }

    final bool isNetwork = errorKind == 'network' ||
        errorKind == 'timeout' ||
        errorKind == 'tls' ||
        lower.contains('socketexception') ||
        lower.contains('connection refused') ||
        lower.contains('connection timed out') ||
        lower.contains('timeoutexception') ||
        lower.contains('handshakeexception') ||
        lower.contains('network is unreachable') ||
        lower.contains('no route to host') ||
        lower.contains('无法连接主电脑') ||
        lower.contains('连接超时') ||
        lower.contains('网络暂不可达');
    if (isNetwork) {
      final String endpoint =
          targetHost.isNotEmpty ? '$targetHost:$targetPort' : '目标主电脑';
      return (
        kind: EnrollmentErrorKind.networkUnreachable,
        message: '无法连接主电脑 $endpoint，请确认主电脑已更新运行且在同一局域网下',
      );
    }

    if (rawMsg.isNotEmpty) {
      return (kind: EnrollmentErrorKind.other, message: rawMsg);
    }
    final String endpoint =
        targetHost.isNotEmpty ? '$targetHost:$targetPort' : '目标主电脑';
    return (
      kind: EnrollmentErrorKind.networkUnreachable,
      message: '无法连接主电脑 $endpoint，请确认主电脑已更新运行且在同一局域网下',
    );
  }

  /// Loads persisted primary session credentials from [SecureStorageChannel].
  /// Automatically migrates legacy `via_tsnet` sessions into direct `host:port`
  /// configs and clears obsolete keys on disk (`BF-550`).
  static Future<PrimaryConnectionConfig?> loadSavedConfig(
    SecureStorageChannel storage, {
    Duration? timeout,
  }) async {
    final Duration effectiveTimeout = timeout ?? defaultStorageTimeout;
    bool needsMigration = false;
    final PrimaryConnectionConfig? loaded =
        await storage.useSecret<PrimaryConnectionConfig?>(
      storageKey,
      (Uint8List rawBytes) async {
        if (rawBytes.isEmpty) {
          return null;
        }
        try {
          final Object? decoded = jsonDecode(utf8.decode(rawBytes));
          if (decoded is! Map<Object?, Object?>) {
            return null;
          }
          final bool legacyViaTsnet = decoded['via_tsnet'] == true;
          final String legacyTargetHost =
              (decoded['tsnet_target_host'] ?? '').toString().trim();
          final int legacyTargetPort = CoreHydrationMapper.readInt(
            decoded['tsnet_target_port'],
            fallback: 0,
          );
          if (legacyViaTsnet ||
              decoded.containsKey('via_tsnet') ||
              decoded.containsKey('tsnet_target_host') ||
              decoded.containsKey('tsnet_target_port')) {
            needsMigration = true;
          }
          final String rawHost = (decoded['host'] ?? '').toString().trim();
          final String host =
              (legacyViaTsnet && legacyTargetHost.isNotEmpty)
                  ? legacyTargetHost
                  : (rawHost.isNotEmpty ? rawHost : legacyTargetHost);
          if (host.isEmpty) {
            return null;
          }
          final int rawPort = CoreHydrationMapper.readInt(
            decoded['port'],
            fallback: PrimaryConnectionConfig.defaultHttpPort,
          );
          final int chosenPort = (legacyViaTsnet &&
                  legacyTargetPort > 0 &&
                  legacyTargetPort <= 65535)
              ? legacyTargetPort
              : rawPort;
          final int validPort = chosenPort > 0 && chosenPort <= 65535
              ? chosenPort
              : PrimaryConnectionConfig.defaultHttpPort;
          return PrimaryConnectionConfig(
            host: host,
            port: validPort,
            scheme: (decoded['scheme'] ?? 'http').toString(),
            authToken: (decoded['auth_token'] ?? '').toString(),
            spkiFingerprint: (decoded['spki_fingerprint'] ?? '').toString(),
            deviceId: (decoded['device_id'] ?? '').toString(),
            accountName: (decoded['account_name'] ?? '').toString(),
            groupPubKeyHex: (decoded['group_pub_key_hex'] ?? '').toString(),
          );
        } on Object catch (e) {
          clientDiagRing.record(
            DiagMod.cliIpc,
            4,
            'CFG_DECODE_ERR',
            fields: <String, Object?>{
              'err_name': e.runtimeType.toString(),
              'reason': 'json_decode',
            },
            coalesceKey: 'cfg_decode_err',
            windowMs: 10000,
          );
          return null;
        }
      },
    ).catchError((Object e) {
      clientDiagRing.record(
        DiagMod.cliIpc,
        4,
        'CFG_LOAD_ERR',
        fields: <String, Object?>{
          'err_name': e is PlatformException ? e.code : e.runtimeType.toString(),
          'reason': 'storage_error',
        },
        coalesceKey: 'cfg_load_storage_err',
        windowMs: 10000,
      );
      return null;
    }).timeout(effectiveTimeout, onTimeout: () {
      clientDiagRing.record(
        DiagMod.cliIpc,
        4,
        'CFG_LOAD_ERR',
        fields: <String, Object?>{
          'err_name': 'TimeoutException',
          'reason': 'timeout',
        },
        coalesceKey: 'cfg_load_timeout',
        windowMs: 10000,
      );
      return null;
    });
    if (loaded != null && needsMigration) {
      await saveConfig(storage, loaded, timeout: effectiveTimeout);
    }
    return loaded;
  }

  /// Persists credentials into [SecureStorageChannel] and zeroes temporary bytes.
  /// Retries once on transient [PlatformException] (e.g. Android KeyStore wake-up).
  static Future<bool> saveConfig(
    SecureStorageChannel storage,
    PrimaryConnectionConfig config, {
    Duration? timeout,
  }) async {
    final Duration effectiveTimeout = timeout ?? defaultStorageTimeout;
    final String encoded = jsonEncode(<String, Object?>{
      'host': config.host.trim(),
      'port': config.port,
      'scheme': config.normalizedScheme,
      'auth_token': config.authToken,
      'spki_fingerprint': config.spkiFingerprint,
      'device_id': config.deviceId,
      'account_name': config.accountName,
      'group_pub_key_hex': config.groupPubKeyHex,
    });
    final Uint8List raw = Uint8List.fromList(utf8.encode(encoded));
    try {
      for (int attempt = 0; attempt < 2; attempt++) {
        try {
          await storage
              .put(storageKey, Uint8List.fromList(raw))
              .timeout(effectiveTimeout);
          return true;
        } on MissingPluginException {
          return false;
        } on PlatformException catch (e) {
          clientDiagRing.record(
            DiagMod.cliIpc,
            4,
            'CFG_SAVE_ERR',
            fields: <String, Object?>{
              'err_name': e.code,
              'reason': 'platform_exception',
              'attempt': attempt + 1,
            },
            coalesceKey: 'cfg_save_pe_${e.code}',
            windowMs: 10000,
          );
          if (attempt == 1) {
            return false;
          }
          await Future<void>.delayed(const Duration(milliseconds: 120));
        } on Object catch (e) {
          clientDiagRing.record(
            DiagMod.cliIpc,
            4,
            'CFG_SAVE_ERR',
            fields: <String, Object?>{
              'err_name': e.runtimeType.toString(),
              'reason': 'save_error',
              'attempt': attempt + 1,
            },
            coalesceKey: 'cfg_save_err',
            windowMs: 10000,
          );
          return false;
        }
      }
      return false;
    } finally {
      zeroizeBytes(raw);
    }
  }
}

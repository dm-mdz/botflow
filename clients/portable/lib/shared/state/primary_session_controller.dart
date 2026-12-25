import 'dart:async';
import 'dart:convert';
import 'dart:typed_data';

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/qr_scanner_channel.dart';
import '../../plat/secure_storage_channel.dart';
import '../diag/client_diag_ring.dart';
import '../proto/ed25519_verifier.dart';
import '../proto/gen/wire.gen.dart';
import '../proto/http_ws_transport.dart';
import '../proto/primary_connector.dart';
import 'app_providers.dart';
import 'primary_session_helpers.dart';
import 'primary_session_sync.dart';
import 'server_clock.dart';

export 'primary_session_helpers.dart' show EnrollmentErrorKind;

/// Orchestrates real connection lifecycle between portable client and Mac/Desktop
/// C11 `botflow-core`:
/// - Persists & restores connection credentials via [SecureStorageChannel] (zeroing buffers)
/// - Coalesces concurrent connection attempts
/// - Runs one-tap connectivity test (`dm.ping` + `dm.hello`)
/// - Hydrates all Riverpod domain stores from live `botflow-core` RPC responses.
class PrimarySessionController {
  PrimarySessionController(this._ref);

  static const String _storageKey = PrimarySessionHelpers.storageKey;

  final Ref _ref;
  Future<bool>? _inFlightConnect;
  Future<bool>? _botDirectoryRefreshInFlight;
  bool _restoring = false;
  String? _lastError;
  EnrollmentErrorKind _lastErrorKind = EnrollmentErrorKind.none;

  String? get lastError => _lastError;
  EnrollmentErrorKind get lastErrorKind => _lastErrorKind;
  bool get isRestoring => _restoring;

  void _clearLastError() {
    _lastError = null;
    _lastErrorKind = EnrollmentErrorKind.none;
  }

  void _recordError(EnrollmentErrorKind kind, String message) {
    _lastErrorKind = kind;
    _lastError = message;
  }

  static ({EnrollmentErrorKind kind, String message}) classifyEnrollmentFailure({
    required Map<String, Object?> response,
    required String targetHost,
    required int targetPort,
  }) {
    return PrimarySessionHelpers.classifyEnrollmentFailure(
      response: response,
      targetHost: targetHost,
      targetPort: targetPort,
    );
  }

  static String _displayHost(PrimaryConnectionConfig cfg) =>
      PrimarySessionHelpers.displayHost(cfg);

  static int _displayPort(PrimaryConnectionConfig cfg) =>
      PrimarySessionHelpers.displayPort(cfg);

  /// One-tap connectivity test (`dm.ping` + `dm.hello`) returning RTT ms & host info.
  Future<PrimaryConnectivityResult> testConnectivity(
    PrimaryConnectionConfig config, {
    bool isTablet = false,
  }) {
    return HttpWsPrimaryTransport.testConnectivity(
      config,
      isTablet: isTablet,
    );
  }

  /// Restores persisted credentials from [SecureStorageChannel] and connects if present.
  /// Preserves authenticated session (`enrolled = true`) across transient offline/wake-up
  /// errors while arming automatic backoff reconnect (`BF-373`), only kicking back to
  /// login on explicit `authRejected` (HTTP 401/403) or when no credentials exist.
  Future<bool> restoreSavedSession({bool isTablet = false}) async {
    if (_restoring) {
      return false;
    }
    _restoring = true;
    _clearLastError();
    try {
      final PrimaryConnectionConfig? saved =
          await PrimarySessionHelpers.loadSavedConfig(
        _ref.read(secureStorageChannelProvider),
      );
      if (saved == null) {
        return false;
      }
      _ref.read(primaryConnectionConfigProvider.notifier).state = saved;
      if (saved.groupPubKeyHex.trim().isNotEmpty) {
        _applyAuthoritativeGroupPublicKeyHex(saved.groupPubKeyHex);
      }

      final bool hasPersistedAuth = saved.authToken.trim().isNotEmpty ||
          saved.accountName.trim().isNotEmpty;

      final bool ok =
          await connectAndSync(saved, isTablet: isTablet, persist: false);
      if (ok) {
        return true;
      }
      if (_lastErrorKind == EnrollmentErrorKind.authRejected) {
        if (saved.accountName.trim().isNotEmpty) {
          _ref.read(accountProvider.notifier).applySyncedAccount(
                accountName: saved.accountName.trim(),
                enrolled: false,
                lastStatusMessage: _lastError,
              );
        }
        return false;
      }
      if (hasPersistedAuth) {
        _keepEnrolledReconnecting(saved, isTablet: isTablet);
        return true;
      }
      return false;
    } on Object catch (e) {
      clientDiagRing.record(
        DiagMod.cliWs,
        4,
        'SESSION_RESTORE_ERR',
        fields: <String, Object?>{'err_name': e.runtimeType.toString()},
        coalesceKey: 'sess_restore_err',
        windowMs: 10000,
      );
      return false;
    } finally {
      _restoring = false;
    }
  }

  void _keepEnrolledReconnecting(
    PrimaryConnectionConfig config, {
    required bool isTablet,
  }) {
    final String host = PrimarySessionHelpers.displayHost(config);
    final int port = PrimarySessionHelpers.displayPort(config);
    _ref.read(accountProvider.notifier).applySyncedAccount(
          accountName: config.accountName.trim().isNotEmpty
              ? config.accountName.trim()
              : host,
          enrolled: true,
          primaryHost: host,
          primaryPort: port,
          lastStatusMessage: '主电脑重连中…',
        );
    final PortableRpcClient rpc = _ref.read(primaryConnectorProvider);
    if (rpc is PrimaryConnector) {
      rpc.armOfflineReconnect(config.toEndpoint(), isTablet: isTablet);
    }
  }

  /// Triggered on foreground resume (`BF-373`): if already enrolled and transport
  /// dropped while backgrounded, silently reconnect & re-sync without showing login.
  Future<bool> resumeIfDisconnected({bool isTablet = false}) async {
    if (_restoring || !_ref.read(accountProvider).enrolled) {
      return false;
    }
    final PortableRpcClient rpc = _ref.read(primaryConnectorProvider);
    if (rpc is! PrimaryConnector ||
        rpc.state.status == PrimaryConnStatus.connected ||
        rpc.state.status == PrimaryConnStatus.connecting) {
      return false;
    }
    PrimaryConnectionConfig? cfg = _ref.read(primaryConnectionConfigProvider);
    cfg ??= await PrimarySessionHelpers.loadSavedConfig(
      _ref.read(secureStorageChannelProvider),
    );
    if (cfg == null) {
      return false;
    }
    return connectAndSync(cfg, isTablet: isTablet, persist: false);
  }

  /// Persists credentials into [SecureStorageChannel] and immediately zeroes temp bytes.
  Future<void> saveCredentials(PrimaryConnectionConfig config) {
    return PrimarySessionHelpers.saveConfig(
      _ref.read(secureStorageChannelProvider),
      config,
    );
  }

  /// Coalesced connect + WS handshake + credential persistence + full real-core sync.
  Future<bool> connectAndSync(
    PrimaryConnectionConfig config, {
    bool isTablet = false,
    bool persist = true,
  }) {
    final Future<bool>? existing = _inFlightConnect;
    if (existing != null) {
      return existing;
    }
    ServerClock.instance.reset();
    final Future<bool> run = _connectAndSyncInternal(
      config,
      isTablet: isTablet,
      persist: persist,
    );
    _inFlightConnect = run;
    return run.whenComplete(() {
      if (identical(_inFlightConnect, run)) {
        _inFlightConnect = null;
      }
    });
  }

  /// Establishes real HTTP+WS connection to [config] before issuing any RPCs
  /// (also updates [trustedGroupPublicKeyProvider] when a valid 32-byte hex key is supplied).
  Future<bool> ensureConnected(
    PrimaryConnectionConfig config, {
    bool isTablet = false,
  }) async {
    final String host = config.host.trim();
    if (host.isEmpty || config.port <= 0 || config.port > 65535) {
      return false;
    }
    final PrimaryConnectionConfig normalized = config.copyWith(host: host);
    _ref.read(primaryConnectionConfigProvider.notifier).state = normalized;

    final String pubHex = normalized.groupPubKeyHex.trim();
    if (pubHex.isNotEmpty) {
      _applyAuthoritativeGroupPublicKeyHex(pubHex);
    }

    final PortableRpcClient rpc = _ref.read(primaryConnectorProvider);
    if (rpc is PrimaryConnector) {
      final Uint8List? trustedPub = _ref.read(trustedGroupPublicKeyProvider);
      if (trustedPub != null && trustedPub.length == Ed25519Crypto.publicKeyLength) {
        rpc.updateTrustedGroupPublicKey(trustedPub);
      }
      try {
        final bool connected = await rpc.connect(
          normalized.toEndpoint(),
          isTablet: isTablet,
        );
        if (!connected) {
          final String hostLabel = _displayHost(normalized);
          final int portLabel = _displayPort(normalized);
          _recordError(
            EnrollmentErrorKind.networkUnreachable,
            '无法连接主电脑 $hostLabel:$portLabel，请确认主电脑已更新运行且在同一局域网下',
          );
          return false;
        }
      } on Object catch (e) {
        final ({EnrollmentErrorKind kind, String message}) classified =
            classifyEnrollmentFailure(
          response: <String, Object?>{'ok': false, 'error_message': e.toString()},
          targetHost: _displayHost(normalized),
          targetPort: _displayPort(normalized),
        );
        _recordError(classified.kind, classified.message);
        return false;
      }
    }
    return true;
  }

  /// Stores the authoritative cluster Ed25519 public key (received from the
  /// primary C11 core after authenticated enrollment) in both Riverpod state
  /// and the live [PrimaryConnector] instance used for signed failover verification.
  void _applyAuthoritativeGroupPublicKeyHex(String hex) {
    final String trimmed = hex.trim();
    if (trimmed.isEmpty) {
      return;
    }
    final Uint8List? decoded = Ed25519Crypto.decodeHex(trimmed);
    if (decoded == null || decoded.length != Ed25519Crypto.publicKeyLength) {
      return;
    }
    _ref.read(trustedGroupPublicKeyProvider.notifier).state = decoded;
    final PortableRpcClient rpc = _ref.read(primaryConnectorProvider);
    if (rpc is PrimaryConnector) {
      rpc.updateTrustedGroupPublicKey(decoded);
    }
  }

  /// Complete closed-loop QR pairing: resolves target host/port from [payload]
  /// (falling back to [fallbackConfig]), verifies signed [rawQrUri] on primary
  /// C11 `botflow-core` via `0x04` `dev.cluster.enroll(action: 'join_qr')` to
  /// obtain an authenticated session token + authoritative Ed25519 group public
  /// key, establishes HTTP+WS connection (`dm.hello`), persists credentials,
  /// marks enrolled, and hydrates all live core stores.
  Future<bool> enrollWithQrAndSync({
    required PairingQrPayload payload,
    required PrimaryConnectionConfig fallbackConfig,
    String? rawQrUri,
    bool isTablet = false,
    bool persist = true,
  }) async {
    _clearLastError();
    final String effectiveHost = payload.host.trim().isNotEmpty
        ? payload.host.trim()
        : fallbackConfig.host.trim();
    final int effectivePort =
        payload.port > 0 ? payload.port : fallbackConfig.port;
    final String effectiveSpki = payload.spkiFingerprint.trim().isNotEmpty
        ? payload.spkiFingerprint.trim()
        : fallbackConfig.spkiFingerprint.trim();

    PrimaryConnectionConfig merged = fallbackConfig.copyWith(
      host: effectiveHost,
      port: effectivePort,
      spkiFingerprint: effectiveSpki,
      accountName: payload.accountId.isNotEmpty
          ? payload.accountId
          : fallbackConfig.accountName,
    );

    final PortableRpcClient rpc = _ref.read(primaryConnectorProvider);
    if (rpc is PrimaryConnector) {
      if (effectiveHost.isEmpty) {
        _recordError(
          EnrollmentErrorKind.peerNotFound,
          '暂未搜索到局域网主电脑，可点刷新、扫码或手动填写直连地址',
        );
        return false;
      }
      final String qrString = (rawQrUri ?? '').trim();
      String sessionToken = fallbackConfig.authToken.trim();
      String authPubHex = merged.groupPubKeyHex.trim();
      String resolvedAcct = merged.accountName.trim();

      if (qrString.isNotEmpty && qrString.contains('account=')) {
        // Real C11 cluster QR (`botflow://account-pair?account=...&group=...&token=...&exp=...&sig=...`):
        // verify Ed25519 signature + one-time token on C11 core via /rpc/sensitive
        // and exchange for authenticated session_token + authoritative ed25519_pub.
        final Map<String, Object?> exResp =
            await HttpWsPrimaryTransport.exchangeEnrollmentCredentials(
          merged.copyWith(authToken: sessionToken),
          params: <String, Object?>{
            'action': 'join_qr',
            'qr_uri': qrString,
            'role_tier': RoleTier.portableCtrl,
          },
        );
        if (exResp['ok'] != true) {
          final ({EnrollmentErrorKind kind, String message}) classified =
              classifyEnrollmentFailure(
            response: exResp,
            targetHost: _displayHost(merged),
            targetPort: _displayPort(merged),
          );
          _recordError(classified.kind, classified.message);
          return false;
        }
        final String issuedTok = (exResp['session_token'] ?? '').toString().trim();
        if (issuedTok.isNotEmpty) {
          sessionToken = issuedTok;
        }
        final String issuedPub = (exResp['ed25519_pub'] ?? '').toString().trim();
        if (issuedPub.isNotEmpty) {
          authPubHex = issuedPub;
        }
        final String issuedAcct = (exResp['account_name'] ?? '').toString().trim();
        if (issuedAcct.isNotEmpty) {
          resolvedAcct = issuedAcct;
        }
      } else if (sessionToken.isEmpty && (payload.token?.trim().isNotEmpty ?? false)) {
        sessionToken = payload.token!.trim();
      }

      merged = merged.copyWith(
        authToken: sessionToken,
        groupPubKeyHex: authPubHex,
        accountName: resolvedAcct,
      );
      if (authPubHex.isNotEmpty) {
        _applyAuthoritativeGroupPublicKeyHex(authPubHex);
      }

      final bool connected = await ensureConnected(merged, isTablet: isTablet);
      if (!connected) {
        return false;
      }
      if (persist) {
        await saveCredentials(merged);
      }
      _ref.read(accountProvider.notifier).applySyncedAccount(
            accountName: merged.accountName.isNotEmpty
                ? merged.accountName
                : effectiveHost,
            enrolled: true,
            primaryHost: effectiveHost,
            primaryPort: effectivePort,
            lastStatusMessage: '扫码入网成功',
          );
      await syncAllFromCore();
      return true;
    }

    // Non-PrimaryConnector RPC (e.g. unit-test spy client): invoke 0x04 enroll directly.
    if (effectiveHost.isNotEmpty) {
      _ref.read(primaryConnectionConfigProvider.notifier).state = merged;
    }
    final bool ok =
        await _ref.read(accountProvider.notifier).enrollWithQrPayload(payload);
    if (ok && persist && effectiveHost.isNotEmpty) {
      await saveCredentials(merged);
    }
    return ok;
  }

  /// Complete closed-loop account + passphrase enrollment:
  /// 1) When cold-starting without a bearer token against real `botflow-core`,
  ///    exchanges `account_name + passphrase` via `POST /rpc/sensitive` (`0x04`)
  ///    `dev.cluster.enroll(action: 'login')` to obtain `session_token` and the
  ///    authoritative cluster Ed25519 public key (never exposes token input in UI).
  /// 2) Establishes authenticated HTTP+WS connection (`dm.hello`), persists
  ///    credentials, marks enrolled, and hydrates all live stores; always zeroes
  ///    [passphraseBytes] in `finally`.
  Future<bool> enrollWithPassphraseAndSync({
    required PrimaryConnectionConfig config,
    required String accountName,
    required Uint8List passphraseBytes,
    bool isTablet = false,
    bool persist = true,
  }) async {
    _clearLastError();
    final String trimmedAcct = accountName.trim();
    final String trimmedHost = config.host.trim();
    if (trimmedHost.isEmpty) {
      zeroizeBytes(passphraseBytes);
      _recordError(
        EnrollmentErrorKind.peerNotFound,
        '暂未搜索到局域网主电脑，可点刷新、扫码或手动填写直连地址',
      );
      return false;
    }
    if (trimmedAcct.isEmpty || passphraseBytes.isEmpty) {
      zeroizeBytes(passphraseBytes);
      _recordError(EnrollmentErrorKind.other, '请输入 BotFlow 账号和口令');
      return false;
    }
    PrimaryConnectionConfig merged = config.copyWith(
      host: trimmedHost,
      accountName: trimmedAcct,
    );
    try {
      final PortableRpcClient rpc = _ref.read(primaryConnectorProvider);
      if (rpc is PrimaryConnector) {
        if (merged.authToken.trim().isEmpty) {
          // Cold-start zero-token sign-in: exchange account + passphrase over 0x04
          // `/rpc/sensitive` against primary C11 core (strict HKDF constant-time check).
          final String passphrase = utf8.decode(passphraseBytes);
          final Map<String, Object?> exResp =
              await HttpWsPrimaryTransport.exchangeEnrollmentCredentials(
            merged,
            params: <String, Object?>{
              'action': 'login',
              'account_name': trimmedAcct,
              'passphrase': passphrase,
              'role_tier': RoleTier.portableCtrl,
            },
          );
          if (exResp['ok'] != true) {
            final ({EnrollmentErrorKind kind, String message}) classified =
                classifyEnrollmentFailure(
              response: exResp,
              targetHost: _displayHost(merged),
              targetPort: _displayPort(merged),
            );
            _recordError(classified.kind, classified.message);
            return false;
          }
          final String issuedTok =
              (exResp['session_token'] ?? '').toString().trim();
          final String issuedPub =
              (exResp['ed25519_pub'] ?? '').toString().trim();
          final String issuedAcct =
              (exResp['account_name'] ?? '').toString().trim();
          merged = merged.copyWith(
            authToken: issuedTok.isNotEmpty ? issuedTok : merged.authToken,
            groupPubKeyHex:
                issuedPub.isNotEmpty ? issuedPub : merged.groupPubKeyHex,
            accountName: issuedAcct.isNotEmpty ? issuedAcct : trimmedAcct,
          );
          if (issuedPub.isNotEmpty) {
            _applyAuthoritativeGroupPublicKeyHex(issuedPub);
          }
          final bool connected = await ensureConnected(merged, isTablet: isTablet);
          if (!connected) {
            return false;
          }
          if (persist) {
            await saveCredentials(merged);
          }
          _ref.read(accountProvider.notifier).applySyncedAccount(
                accountName: merged.accountName,
                enrolled: true,
                primaryHost: trimmedHost,
                primaryPort: merged.port,
                lastStatusMessage: '账号登录成功：${merged.accountName}',
              );
          await syncAllFromCore();
          return true;
        }

        final bool connected = await ensureConnected(merged, isTablet: isTablet);
        if (!connected) {
          return false;
        }
      } else {
        _ref.read(primaryConnectionConfigProvider.notifier).state = merged;
      }
      final bool ok = await _ref
          .read(accountProvider.notifier)
          .enrollWithAccountPassphrase(
            accountName: trimmedAcct,
            passphraseBytes: passphraseBytes,
            host: trimmedHost,
            port: merged.port,
          );
      if (!ok) {
        final String? acctMsg = _ref.read(accountProvider).lastStatusMessage;
        final ({EnrollmentErrorKind kind, String message}) classified =
            classifyEnrollmentFailure(
          response: <String, Object?>{
            'ok': false,
            if (acctMsg != null && acctMsg.isNotEmpty) 'error_message': acctMsg,
          },
          targetHost: _displayHost(merged),
          targetPort: _displayPort(merged),
        );
        _recordError(classified.kind, classified.message);
        return false;
      }
      if (persist) {
        await saveCredentials(merged);
      }
      if (rpc is PrimaryConnector) {
        await syncAllFromCore();
      }
      return true;
    } finally {
      zeroizeBytes(passphraseBytes);
    }
  }

  Future<bool> _connectAndSyncInternal(
    PrimaryConnectionConfig config, {
    required bool isTablet,
    required bool persist,
  }) async {
    final String host = config.host.trim();
    if (host.isEmpty || config.port <= 0 || config.port > 65535) {
      return false;
    }
    final PrimaryConnectionConfig normalized = config.copyWith(host: host);
    final bool connected = await ensureConnected(
      normalized,
      isTablet: isTablet,
    );
    if (!connected) {
      return false;
    }

    if (persist) {
      await saveCredentials(normalized);
    }

    _ref.read(accountProvider.notifier).applySyncedAccount(
          accountName: normalized.accountName.isNotEmpty
              ? normalized.accountName
              : host,
          enrolled: true,
          primaryHost: host,
          primaryPort: normalized.port,
          lastStatusMessage: '已连接到主电脑',
        );

    await syncAllFromCore();
    return true;
  }

  /// Fetches authoritative live data from C11 `botflow-core` across all core RPCs
  /// and hydrates every Riverpod domain notifier.
  Future<void> syncAllFromCore() => syncAllStoresFromCore(_ref);

  /// Single-flight manual pull-to-refresh for the Phone Bot directory (`BF-726`):
  /// coalesces concurrent pulls into 1 RPC wave and always settles cleanly on
  /// success or RPC error without throwing.
  Future<bool> refreshBotDirectory() {
    final Future<bool>? existing = _botDirectoryRefreshInFlight;
    if (existing != null) {
      return existing;
    }
    late final Future<bool> run;
    run = () async {
      try {
        return await refreshBotDirectoryFromCore(_ref);
      } on Object {
        return false;
      } finally {
        if (identical(_botDirectoryRefreshInFlight, run)) {
          _botDirectoryRefreshInFlight = null;
        }
      }
    }();
    _botDirectoryRefreshInFlight = run;
    return run;
  }

  /// Disconnects from primary device and wipes stored credentials.
  Future<void> disconnectAndClear() async {
    ServerClock.instance.reset();
    _ref.read(primaryConnectionConfigProvider.notifier).state = null;
    await _ref.read(secureStorageChannelProvider).delete(_storageKey);
    _ref.read(accountProvider.notifier).applySyncedAccount(
          enrolled: false,
          primaryHost: '',
          lastStatusMessage: '已断开主设备连接',
        );
  }
}

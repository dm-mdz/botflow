import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:crypto/crypto.dart';

import '../../plat/secure_storage_channel.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/gen/wire.gen.dart';
import 'http_ws_models.dart';
import 'primary_connector.dart';

export 'http_ws_models.dart';
export 'ws_media_transport.dart';

/// Real HTTP RPC + WebSocket push transport directly talking to C11 `botflow-core`.
///
/// Protocol contract:
/// - Regular RPC -> `POST /rpc`, JSON `{"id":seq,"linkId":id,"method":name,"params":{...}}`
/// - Sensitive RPC (`0x04`) -> `POST /rpc/sensitive`,
///   `Content-Type: application/json; x-bf-frame-flags=sensitive`,
///   `X-BF-Frame-Flags: 4`, request body bytes deterministically zeroed in `finally`
/// - Auth headers -> `Authorization: Bearer <token>` + `X-BotFlow-Token: <token>`
/// - WS push -> `ws(s)://<host>:<port>/ws` (never puts token in URL query);
///   first frame `dm.hello` (`flags: 4`) MUST return `ok: true` before considering connected.
class HttpWsPrimaryTransport implements PrimaryTransport {
  static const Duration kDefaultWsPingInterval = Duration(seconds: 20);

  /// `BF-711` `P1.2`: `5696 tool.file.preview_token` per-RPC timeout (`25,000 ms`)
  /// strictly exceeding BE `T1 + T2 <= 20,000 ms` cross-device M7 staging cap,
  /// while all normal RPCs retain `config.requestTimeout` (`12s`).
  static const Duration kPreviewTokenRpcTimeout = Duration(milliseconds: 25000);

  static Duration resolveEffectiveRpcTimeout({
    required String method,
    required Duration defaultTimeout,
    Map<String, Object?> params = const <String, Object?>{},
  }) {
    Duration effectiveTimeout = defaultTimeout;
    if (method == 'tool.file.preview_token' &&
        kPreviewTokenRpcTimeout > effectiveTimeout) {
      effectiveTimeout = kPreviewTokenRpcTimeout;
    }
    final Object? rawTimeoutMs = params['timeout_ms'];
    if (rawTimeoutMs is num && rawTimeoutMs.toInt() > 0) {
      final int clampedMs = rawTimeoutMs.toInt().clamp(3000, 60000);
      final Duration perReq = Duration(milliseconds: clampedMs + 3000);
      if (perReq > effectiveTimeout) {
        effectiveTimeout = perReq;
      }
    }
    return effectiveTimeout;
  }

  HttpWsPrimaryTransport({
    required this.connectionId,
    required this.config,
    required this.endpoint,
    this.onPushEnvelope,
    this.onDisconnected,
    this.enablePushWebSocket = true,
    this.wsPingInterval = kDefaultWsPingInterval,
  }) : _httpClient = createHttpClient(config);

  @override
  final int connectionId;

  final PrimaryConnectionConfig config;

  @override
  final PrimaryEndpoint endpoint;

  final PushEnvelopeSink? onPushEnvelope;
  final VoidCallback? onDisconnected;
  final bool enablePushWebSocket;
  final Duration wsPingInterval;

  final HttpClient _httpClient;
  WebSocket? _ws;
  StreamSubscription<Object?>? _wsSub;
  int _seq = 1;
  bool _closed = false;
  bool _wsHelloConfirmed = false;
  String _peerFingerprint = '';

  @override
  bool get isClosed => _closed;

  bool get isWsPushReady => _ws != null && _wsHelloConfirmed && !_closed;
  Duration? get activeWsPingInterval => _ws?.pingInterval;

  @override
  String get peerSpkiFingerprint {
    if (_peerFingerprint.isNotEmpty) {
      return _peerFingerprint;
    }
    if (config.normalizedScheme == 'http') {
      return endpoint.spkiFingerprint;
    }
    return '';
  }

  static HttpClient createHttpClient(PrimaryConnectionConfig cfg) {
    final HttpClient client = HttpClient();
    client.connectionTimeout = cfg.connectTimeout;
    client.idleTimeout = const Duration(seconds: 30);
    if (cfg.normalizedScheme == 'https') {
      final String expected =
          cfg.spkiFingerprint.trim().toLowerCase().replaceAll(':', '');
      client.badCertificateCallback =
          (X509Certificate cert, String host, int port) {
        if (expected.isEmpty) {
          return false;
        }
        final String derSha = sha256.convert(cert.der).toString().toLowerCase();
        return PrimaryConnector.verifySpkiFingerprint(expected, derSha);
      };
    }
    return client;
  }

  /// Performs unauthenticated `dm.ping` reachability check (used for LAN or
  /// cross-network direct peer readiness verification prior to account sign-in).
  static Future<PrimaryConnectivityResult> pingOnly(
    PrimaryConnectionConfig cfg,
  ) async {
    final HttpWsPrimaryTransport probe = HttpWsPrimaryTransport(
      connectionId: 0,
      config: cfg,
      endpoint: cfg.toEndpoint(),
      enablePushWebSocket: false,
    );
    try {
      final Stopwatch sw = Stopwatch()..start();
      final Map<String, Object?> pingResp = await probe.sendRpc(
        linkId: BfRpcIds.dmPing,
        method: 'dm.ping',
        params: const <String, Object?>{},
        frameFlags: 0,
      );
      sw.stop();
      if (pingResp['ok'] != true) {
        return PrimaryConnectivityResult(
          ok: false,
          errorMessage: _friendlyErrorMessage(pingResp, '无法联系主电脑'),
        );
      }
      return PrimaryConnectivityResult(
        ok: true,
        rttMs: sw.elapsedMilliseconds < 1 ? 1 : sw.elapsedMilliseconds,
        deviceId: (pingResp['device_id'] ?? '').toString(),
        bootId: (pingResp['boot_id'] ?? '').toString(),
      );
    } on TimeoutException {
      return const PrimaryConnectivityResult(
        ok: false,
        errorMessage: '连接超时，请确认主电脑在线且网络畅通',
      );
    } on SocketException catch (e) {
      return PrimaryConnectivityResult(
        ok: false,
        errorMessage: '网络暂不可达：${e.message}',
      );
    } on HandshakeException catch (e) {
      return PrimaryConnectivityResult(
        ok: false,
        errorMessage: '安全证书校验未通过：${e.message}',
      );
    } on Object catch (e) {
      return PrimaryConnectivityResult(
        ok: false,
        errorMessage: '连接失败：$e',
      );
    } finally {
      await probe.closeGracefully();
    }
  }

  /// Exchanges account passphrase or signed pairing QR via `POST /rpc/sensitive`
  /// (`0x04` sensitive frame, zeroized in `finally`) to obtain an authenticated
  /// session credential and authoritative cluster Ed25519 public key.
  static Future<Map<String, Object?>> exchangeEnrollmentCredentials(
    PrimaryConnectionConfig cfg, {
    required Map<String, Object?> params,
  }) async {
    final HttpWsPrimaryTransport client = HttpWsPrimaryTransport(
      connectionId: 0,
      config: cfg,
      endpoint: cfg.toEndpoint(),
      enablePushWebSocket: false,
    );
    try {
      return await client.sendRpc(
        linkId: BfRpcIds.devClusterEnroll,
        method: 'dev.cluster.enroll',
        params: params,
        frameFlags: DmFrameFlags.dmFrameFSensitive,
      );
    } on TimeoutException {
      return <String, Object?>{
        'ok': false,
        'http_status': 0,
        'error_kind': 'timeout',
        'error_message': '连接主电脑 ${cfg.host}:${cfg.port} 超时',
      };
    } on SocketException catch (e) {
      return <String, Object?>{
        'ok': false,
        'http_status': 0,
        'error_kind': 'network',
        'error_message': '无法连接主电脑 ${cfg.host}:${cfg.port}（${e.message}）',
      };
    } on HandshakeException catch (e) {
      return <String, Object?>{
        'ok': false,
        'http_status': 0,
        'error_kind': 'tls',
        'error_message': '与主电脑 ${cfg.host}:${cfg.port} 安全握手失败（${e.message}）',
      };
    } on HttpException catch (e) {
      return <String, Object?>{
        'ok': false,
        'http_status': 0,
        'error_kind': 'network',
        'error_message': '无法连接主电脑 ${cfg.host}:${cfg.port}（${e.message}）',
      };
    } on Object catch (e) {
      return <String, Object?>{
        'ok': false,
        'http_status': 0,
        'error_kind': 'other',
        'error_message': '无法完成安全身份验证：$e',
      };
    } finally {
      await client.closeGracefully();
    }
  }

  /// Performs live `dm.ping` + `dm.hello` connectivity probe against C11 `botflow-core`.
  static Future<PrimaryConnectivityResult> testConnectivity(
    PrimaryConnectionConfig cfg, {
    bool isTablet = false,
  }) async {
    final HttpWsPrimaryTransport probe = HttpWsPrimaryTransport(
      connectionId: 0,
      config: cfg,
      endpoint: cfg.toEndpoint(),
      enablePushWebSocket: false,
    );
    try {
      final Stopwatch sw = Stopwatch()..start();
      final Map<String, Object?> pingResp = await probe.sendRpc(
        linkId: BfRpcIds.dmPing,
        method: 'dm.ping',
        params: const <String, Object?>{},
        frameFlags: 0,
      );
      sw.stop();
      if (pingResp['ok'] != true) {
        return PrimaryConnectivityResult(
          ok: false,
          errorMessage: _friendlyErrorMessage(pingResp, '无法连接主电脑'),
        );
      }

      final Map<String, Object?> helloResp = await probe.sendRpc(
        linkId: BfRpcIds.dmHello,
        method: 'dm.hello',
        params: <String, Object?>{
          'role': 'ui',
          'device_form_factor': isTablet
              ? DeviceFormFactor.tablet.wireValue
              : DeviceFormFactor.phone.wireValue,
          'role_tier': RoleTier.portableCtrl,
          if (cfg.authToken.isNotEmpty) 'token': cfg.authToken,
        },
        frameFlags: DmFrameFlags.dmFrameFSensitive,
      );
      if (helloResp['ok'] != true) {
        return PrimaryConnectivityResult(
          ok: false,
          rttMs: sw.elapsedMilliseconds,
          errorMessage: _friendlyErrorMessage(helloResp, '主电脑身份验证未通过'),
        );
      }
      return PrimaryConnectivityResult(
        ok: true,
        rttMs: sw.elapsedMilliseconds < 1 ? 1 : sw.elapsedMilliseconds,
        deviceId: (helloResp['device_id'] ?? '').toString(),
        bootId: (helloResp['boot_id'] ?? '').toString(),
        protoVer: (helloResp['proto_ver'] as num?)?.toInt() ?? 0,
      );
    } on TimeoutException {
      return const PrimaryConnectivityResult(
        ok: false,
        errorMessage: '连接超时，请确认主电脑在线且网络畅通',
      );
    } on SocketException catch (e) {
      return PrimaryConnectivityResult(
        ok: false,
        errorMessage: '网络暂不可达：${e.message}',
      );
    } on HandshakeException catch (e) {
      return PrimaryConnectivityResult(
        ok: false,
        errorMessage: '安全证书校验未通过：${e.message}',
      );
    } on Object catch (e) {
      return PrimaryConnectivityResult(
        ok: false,
        errorMessage: '连接失败：$e',
      );
    } finally {
      await probe.closeGracefully();
    }
  }

  static String _friendlyErrorMessage(
    Map<String, Object?> resp,
    String fallback,
  ) {
    final int httpStatus = (resp['http_status'] as num?)?.toInt() ?? 0;
    final String raw =
        (resp['error_message'] ?? resp['error'] ?? '').toString().trim();
    if (httpStatus == 401 ||
        raw.contains('BAD_TOKEN') ||
        raw.contains('unauthorized') ||
        raw.contains('invalid auth token')) {
      return '登录凭据无效或已过期 (HTTP 401 unauthorized)，请重新登录或扫码连接';
    }
    if (raw.isNotEmpty) {
      return '$fallback：$raw';
    }
    return fallback;
  }

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {
    if (_closed) {
      throw StateError('Transport is closed');
    }
    final String formFactor =
        (payload['device_form_factor'] ?? DeviceFormFactor.phone.wireValue)
            .toString();

    // Verify HTTP dm.hello first (also captures TLS certificate fingerprint when https).
    final Map<String, Object?> helloResp = await sendRpc(
      linkId: BfRpcIds.dmHello,
      method: 'dm.hello',
      params: <String, Object?>{
        'role': 'ui',
        'device_form_factor': formFactor,
        'role_tier': RoleTier.portableCtrl,
        if (config.authToken.isNotEmpty) 'token': config.authToken,
      },
      frameFlags: DmFrameFlags.dmFrameFSensitive,
    );
    if (helloResp['ok'] != true) {
      throw StateError(_friendlyErrorMessage(helloResp, '主设备握手失败'));
    }

    if (enablePushWebSocket) {
      await _openAndAuthenticateWs(formFactor: formFactor);
    }
  }

  Future<void> _openAndAuthenticateWs({required String formFactor}) async {
    final Uri wsUri = Uri.parse(config.wsUrl);
    late final WebSocket socket;
    try {
      socket = await WebSocket.connect(
        wsUri.toString(),
        customClient: _httpClient,
      ).timeout(config.connectTimeout);
    } on Object {
      await closeGracefully();
      rethrow;
    }

    if (_closed) {
      await _safeCloseSocket(socket);
      throw StateError('Transport is closed');
    }

    socket.pingInterval = wsPingInterval;
    final StreamSubscription<Object?>? prevSub = _wsSub;
    final WebSocket? prevWs = _ws;
    _wsSub = null;
    _ws = socket;
    _wsHelloConfirmed = false;
    await prevSub?.cancel();
    if (prevWs != null && !identical(prevWs, socket)) {
      await _safeCloseSocket(prevWs);
    }

    final int helloId = _seq++;
    final Completer<bool> helloCompleter = Completer<bool>();

    _wsSub = socket.listen(
      (Object? rawData) {
        if (_closed || !identical(_ws, socket)) {
          return;
        }
        final Map<String, Object?>? msg = _tryDecodeJsonMap(rawData);
        if (msg == null) {
          return;
        }
        if (!helloCompleter.isCompleted &&
            ((msg['id'] as num?)?.toInt() == helloId ||
                (msg['link_id'] as num?)?.toInt() == BfRpcIds.dmHello ||
                msg.containsKey('ok'))) {
          final bool ok = msg['ok'] == true;
          _wsHelloConfirmed = ok;
          helloCompleter.complete(ok);
          return;
        }
        final int? topic = (msg['topic'] as num?)?.toInt();
        if (topic != null && topic > 0) {
          final int seq = (msg['seq'] as num?)?.toInt() ?? 0;
          final Map<String, Object?> payload = _normalizeMap(msg['payload']);
          onPushEnvelope?.call(topic: topic, seq: seq, payload: payload);
        }
      },
      onError: (_) {
        if (!helloCompleter.isCompleted) {
          helloCompleter.complete(false);
        }
        if (_closed || !identical(_ws, socket)) {
          return;
        }
        if (_wsHelloConfirmed) {
          onDisconnected?.call();
        }
      },
      onDone: () {
        if (!helloCompleter.isCompleted) {
          helloCompleter.complete(false);
        }
        if (!identical(_ws, socket)) {
          return;
        }
        final bool wasConfirmed = _wsHelloConfirmed;
        _wsHelloConfirmed = false;
        _ws = null;
        if (!_closed && wasConfirmed) {
          onDisconnected?.call();
        }
      },
      cancelOnError: false,
    );

    final String helloFrame = jsonEncode(<String, Object?>{
      'id': helloId,
      'linkId': BfRpcIds.dmHello,
      'method': 'dm.hello',
      'flags': DmFrameFlags.dmFrameFSensitive,
      'params': <String, Object?>{
        'role': 'ui',
        'device_form_factor': formFactor,
        'role_tier': RoleTier.portableCtrl,
        if (config.authToken.isNotEmpty) 'token': config.authToken,
      },
    });
    try {
      socket.add(helloFrame);
    } on Object {
      await closeGracefully();
      await _safeCloseSocket(socket);
      rethrow;
    }

    final bool handshakeOk = await helloCompleter.future.timeout(
      config.connectTimeout,
      onTimeout: () => false,
    );
    if (!handshakeOk || _closed || !identical(_ws, socket)) {
      await closeGracefully();
      await _safeCloseSocket(socket);
      throw StateError('实时推送通道握手失败（未收到主设备确认）');
    }
  }

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) async {
    if (_closed) {
      throw StateError('Transport is closed');
    }
    final bool isSensitive =
        (frameFlags & DmFrameFlags.dmFrameFSensitive) != 0 ||
        bfSensitiveLinkIds.contains(linkId);
    final Uri url = Uri.parse(
      '${config.baseHttpUrl}${isSensitive ? '/rpc/sensitive' : '/rpc'}',
    );
    final int reqId = _seq++;
    final String bodyText = jsonEncode(<String, Object?>{
      'id': reqId,
      'linkId': linkId,
      'method': method,
      'params': params,
    });
    final Uint8List bodyBytes = Uint8List.fromList(utf8.encode(bodyText));

    try {
      final HttpClientRequest req =
          await _httpClient.postUrl(url).timeout(config.connectTimeout);
      req.headers.set(
        HttpHeaders.contentTypeHeader,
        isSensitive
            ? 'application/json; x-bf-frame-flags=sensitive'
            : 'application/json',
      );
      if (isSensitive) {
        req.headers.set(
          'X-BF-Frame-Flags',
          DmFrameFlags.dmFrameFSensitive.toString(),
        );
      }
      if (config.authToken.isNotEmpty) {
        req.headers.set(
          HttpHeaders.authorizationHeader,
          'Bearer ${config.authToken}',
        );
        req.headers.set('X-BotFlow-Token', config.authToken);
      }
      req.contentLength = bodyBytes.length;
      req.add(bodyBytes);

      final Duration effectiveTimeout = resolveEffectiveRpcTimeout(
        method: method,
        defaultTimeout: config.requestTimeout,
        params: params,
      );

      final HttpClientResponse resp =
          await req.close().timeout(effectiveTimeout);
      final X509Certificate? cert = resp.certificate;
      if (cert != null && _peerFingerprint.isEmpty) {
        _peerFingerprint = sha256.convert(cert.der).toString().toLowerCase();
      }

      final String respText =
          await utf8.decoder.bind(resp).join().timeout(effectiveTimeout);
      return unpackC11Response(respText, resp.statusCode);
    } finally {
      if (isSensitive) {
        zeroizeBytes(bodyBytes);
      }
    }
  }

  /// Unpacks C11 `botflow-core` JSON RPC envelopes:
  /// `{"id":1,"ok":true,"result":{...}}` -> unwrapped result map with `ok` preserved,
  /// or structured error map preserving `http_status` and `error_kind`.
  static Map<String, Object?> unpackC11Response(
    String rawBody,
    int statusCode,
  ) {
    final Object? decoded;
    try {
      decoded = jsonDecode(rawBody);
    } on Object {
      return <String, Object?>{
        'ok': false,
        'http_status': statusCode,
        'error_code': statusCode,
        'error_kind': statusCode == 401 || statusCode == 403 ? 'auth' : 'server',
        'error_message': '主设备返回非 JSON 响应（HTTP $statusCode）',
        'error': 'HTTP $statusCode',
      };
    }
    if (decoded is! Map<Object?, Object?>) {
      return <String, Object?>{
        'ok': false,
        'http_status': statusCode,
        'error_code': statusCode,
        'error_kind': statusCode == 401 || statusCode == 403 ? 'auth' : 'server',
        'error_message': '主设备响应结构异常',
        'error': 'invalid_response',
      };
    }
    final Map<String, Object?> env = _normalizeMap(decoded);
    if (env['ok'] == true && statusCode < 400) {
      final Object? res = env['result'];
      if (res is Map<Object?, Object?>) {
        final Map<String, Object?> out = _normalizeMap(res);
        // Preserve any top-level credential fields if omitted from nested result.
        for (final String k in const <String>[
          'session_token',
          'ed25519_pub',
          'account_name',
        ]) {
          if (!out.containsKey(k) && env.containsKey(k)) {
            out[k] = env[k];
          }
        }
        if (out['ok'] == false) {
          out['http_status'] = statusCode;
          final String innerMsg =
              (out['error_message'] ?? out['error'] ?? '').toString();
          out.putIfAbsent(
            'error_kind',
            () => _classifyHttpErrorKind(statusCode, '', innerMsg),
          );
          return out;
        }
        out['ok'] = true;
        return out;
      }
      final Map<String, Object?> flat = Map<String, Object?>.of(env);
      flat['ok'] = true;
      return flat;
    }
    return extractHttpRpcErrorResponse(statusCode, env);
  }

  static String _classifyHttpErrorKind(int statusCode, String errName, String errMsg) =>
      classifyHttpErrorKind(statusCode, errName, errMsg);

  static Map<String, Object?>? _tryDecodeJsonMap(Object? raw) =>
      tryDecodeHttpJsonMap(raw);

  static Map<String, Object?> _normalizeMap(Object? raw) =>
      normalizeHttpJsonMap(raw);

  Future<void> _safeCloseSocket(WebSocket socket) async {
    try {
      await socket.close().timeout(const Duration(milliseconds: 200));
    } on Object {
      // Ignore close timeout or already-closed socket.
    }
  }

  @override
  Future<void> closeGracefully() async {
    if (_closed) {
      return;
    }
    _closed = true;
    _wsHelloConfirmed = false;
    final StreamSubscription<Object?>? sub = _wsSub;
    _wsSub = null;
    await sub?.cancel();
    final WebSocket? socket = _ws;
    _ws = null;
    if (socket != null) {
      await _safeCloseSocket(socket);
    }
    _httpClient.close(force: true);
  }
}

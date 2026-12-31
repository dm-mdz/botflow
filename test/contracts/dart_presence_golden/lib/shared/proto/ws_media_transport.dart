import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import '../media/remote_media_controller.dart';
import 'gen/rpc.gen.dart';
import 'gen/wire.gen.dart';
import 'http_ws_transport.dart';

/// Real WebSocket-backed binary media transport for remote desktop frames (`0x01..0x06`)
/// and bounded emergency kill (`0x04 MEDIA_KILL`).
class WebSocketMediaTransport implements MediaSocketTransport {
  WebSocketMediaTransport({
    required this.deviceId,
    required this.configProvider,
    this.onIncomingFrame,
  });

  final String deviceId;
  final PrimaryConnectionConfig? Function() configProvider;
  final void Function(Uint8List frameBytes)? onIncomingFrame;

  WebSocket? _socket;
  HttpClient? _httpClient;
  StreamSubscription<Object?>? _sub;
  Future<WebSocket?>? _connectingFuture;
  int _connectGen = 0;
  bool _closed = false;

  @override
  bool get isClosed => _closed;

  Future<WebSocket?> _ensureConnected() {
    if (_closed) {
      return Future<WebSocket?>.value(null);
    }
    final WebSocket? existing = _socket;
    if (existing != null && existing.readyState == WebSocket.open) {
      return Future<WebSocket?>.value(existing);
    }
    final Future<WebSocket?>? inFlight = _connectingFuture;
    if (inFlight != null) {
      return inFlight;
    }
    final int gen = ++_connectGen;
    final Future<WebSocket?> attempt = _connectFresh(gen);
    _connectingFuture = attempt;
    attempt.whenComplete(() {
      if (identical(_connectingFuture, attempt)) {
        _connectingFuture = null;
      }
    });
    return attempt;
  }

  Future<WebSocket?> _connectFresh(int gen) async {
    final PrimaryConnectionConfig? cfg = configProvider();
    if (_closed ||
        gen != _connectGen ||
        cfg == null ||
        cfg.host.trim().isEmpty) {
      return null;
    }
    await _cleanupCurrentSocket();
    if (_closed || gen != _connectGen) {
      return null;
    }
    final String wsUrl = '${cfg.wsScheme}://${cfg.host}:${cfg.port}/ws';
    final HttpClient pinnedClient = HttpWsPrimaryTransport.createHttpClient(cfg);
    WebSocket? ws;
    try {
      ws = await WebSocket.connect(
        wsUrl,
        customClient: pinnedClient,
      ).timeout(cfg.connectTimeout);
      if (_closed || gen != _connectGen) {
        await _safeCloseSocket(ws);
        pinnedClient.close(force: true);
        return null;
      }
      await _cleanupCurrentSocket();
      _httpClient = pinnedClient;
      _socket = ws;

      // Authenticate WebSocket stream via first-frame dm.hello (never pass token in URL query).
      final Map<String, Object?> helloParams = <String, Object?>{
        'role': 'ui',
        'device_form_factor': DeviceFormFactor.phone.wireValue,
        'role_tier': RoleTier.portableCtrl,
        'target_device_id': deviceId,
        if (cfg.authToken.isNotEmpty) 'token': cfg.authToken,
      };
      ws.add(
        jsonEncode(<String, Object?>{
          'id': 1,
          'linkId': BfRpcIds.dmHello,
          'method': 'dm.hello',
          'flags': DmFrameFlags.dmFrameFSensitive,
          'params': helloParams,
        }),
      );

      final WebSocket boundWs = ws;
      _sub = boundWs.listen(
        (Object? data) {
          if (_closed || !identical(_socket, boundWs)) {
            return;
          }
          if (data is List<int>) {
            onIncomingFrame?.call(Uint8List.fromList(data));
          }
        },
        onDone: () {
          if (!identical(_socket, boundWs)) {
            return;
          }
          _socket = null;
          _sub = null;
        },
        onError: (_) {
          if (!identical(_socket, boundWs)) {
            return;
          }
          _socket = null;
          _sub = null;
        },
      );
      return boundWs;
    } on Object {
      if (ws != null) {
        await _safeCloseSocket(ws);
      }
      if (identical(_socket, ws)) {
        _socket = null;
      }
      if (identical(_httpClient, pinnedClient)) {
        _httpClient = null;
      }
      pinnedClient.close(force: true);
      return null;
    }
  }

  Future<void> _cleanupCurrentSocket() async {
    final StreamSubscription<Object?>? oldSub = _sub;
    _sub = null;
    final WebSocket? oldWs = _socket;
    _socket = null;
    final HttpClient? oldClient = _httpClient;
    _httpClient = null;
    if (oldSub != null) {
      try {
        await oldSub.cancel();
      } on Object {
        // Ignore cancel failure on stale stream.
      }
    }
    if (oldWs != null) {
      await _safeCloseSocket(oldWs);
    }
    oldClient?.close(force: true);
  }

  Future<void> _safeCloseSocket(WebSocket socket) async {
    try {
      await socket.close().timeout(const Duration(milliseconds: 200));
    } on Object {
      // Ignore close timeout or already-closed socket.
    }
  }

  @override
  Future<void> sendFrame(Uint8List frameBytes) async {
    if (_closed) {
      return;
    }
    final WebSocket? ws = await _ensureConnected();
    if (_closed || ws == null || ws.readyState != WebSocket.open) {
      return;
    }
    ws.add(frameBytes);
  }

  @override
  Future<void> sendKillAndCloseBounded({
    Duration timeout = const Duration(milliseconds: 50),
  }) async {
    if (_closed) {
      return;
    }
    _closed = true;
    _connectGen += 1;
    _connectingFuture = null;
    final WebSocket? ws = _socket;
    _socket = null;
    if (ws != null && ws.readyState == WebSocket.open) {
      try {
        ws.add(encodeMediaFrame(MediaFrameOpcode.mediaKill, Uint8List(0)));
        await ws.close().timeout(timeout);
      } on Object {
        // Bounded close: never block UI lifecycle on kill.
      }
    }
    final StreamSubscription<Object?>? sub = _sub;
    _sub = null;
    await sub?.cancel();
    _httpClient?.close(force: true);
    _httpClient = null;
  }
}

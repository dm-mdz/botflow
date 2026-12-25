import 'dart:async';
import 'dart:convert';
import 'dart:io';

import '../diag/client_diag_ring.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/http_ws_transport.dart';
import 'cluster_state.dart';

/// Result of a `6404 dev.cluster.status` pre-flight probe on a candidate LAN endpoint.
class ClusterStatusProbeResult {
  const ClusterStatusProbeResult({
    required this.httpStatus,
    required this.ok,
    this.role = '',
    this.clusterEpoch = 0,
    this.primaryDeviceId = '',
    this.localDeviceId = '',
    this.errName = '',
    this.rc = 0,
  });

  final int httpStatus;
  final bool ok;
  final String role;
  final int clusterEpoch;
  final String primaryDeviceId;
  final String localDeviceId;
  final String errName;
  final int rc;
}

typedef PortableClusterStatusProbe = Future<ClusterStatusProbeResult> Function({
  required String host,
  required int port,
  required String scheme,
  required String authToken,
  required Duration timeout,
});

/// Parses `addr_lan` (`host:port` or `http(s)://host:port`), rejecting loopback
/// addresses (`127.0.0.1`, `localhost`, `::1`) and invalid ports.
({String host, int port, String scheme})? parseLanHostPort(
  String rawAddrLan, {
  String fallbackScheme = 'http',
}) {
  final String trimmed = rawAddrLan.trim();
  if (trimmed.isEmpty) {
    return null;
  }
  final String withScheme =
      trimmed.contains('://') ? trimmed : '$fallbackScheme://$trimmed';
  final Uri? uri = Uri.tryParse(withScheme);
  if (uri == null || uri.host.isEmpty || uri.port <= 0) {
    return null;
  }
  final String lowerHost = uri.host.trim().toLowerCase();
  if (lowerHost == '127.0.0.1' ||
      lowerHost == 'localhost' ||
      lowerHost == '::1' ||
      lowerHost == '0.0.0.0') {
    return null;
  }
  final String scheme = uri.scheme == 'https' ? 'https' : 'http';
  return (host: uri.host, port: uri.port, scheme: scheme);
}

/// Default real HTTP POST `/rpc` pre-flight probe using `BfRpcIds.devClusterStatus` (`6404`)
/// with `Authorization: Bearer <authToken>` and a strict timeout.
Future<ClusterStatusProbeResult> defaultProbeClusterStatus({
  required String host,
  required int port,
  required String scheme,
  required String authToken,
  required Duration timeout,
}) async {
  final HttpClient client = HttpClient()..connectionTimeout = timeout;
  try {
    final Uri uri = Uri(scheme: scheme, host: host, port: port, path: '/rpc');
    final HttpClientRequest req = await client.postUrl(uri).timeout(timeout);
    req.headers.contentType = ContentType.json;
    if (authToken.isNotEmpty) {
      req.headers.set(HttpHeaders.authorizationHeader, 'Bearer $authToken');
    }
    req.write(
      jsonEncode(<String, Object?>{
        'link_id': BfRpcIds.devClusterStatus,
        'method': 'dev.cluster.status',
        'params': const <String, Object?>{},
      }),
    );
    final HttpClientResponse resp = await req.close().timeout(timeout);
    final String rawBody =
        await resp.transform(utf8.decoder).join().timeout(timeout);
    if (resp.statusCode != 200) {
      return ClusterStatusProbeResult(
        httpStatus: resp.statusCode,
        ok: false,
        rc: resp.statusCode,
        errName: 'HTTP_${resp.statusCode}',
      );
    }
    final Object? decoded = jsonDecode(rawBody);
    if (decoded is! Map<Object?, Object?>) {
      return const ClusterStatusProbeResult(
        httpStatus: 200,
        ok: false,
        rc: -1,
        errName: 'BAD_JSON',
      );
    }
    final Object? rawData = decoded['result'] ?? decoded['data'] ?? decoded;
    final Map<Object?, Object?> data =
        rawData is Map<Object?, Object?> ? rawData : decoded;
    final bool ok = decoded['ok'] != false && !decoded.containsKey('error_code');
    final String role = (data['role'] ?? '').toString().trim();
    final int epoch = (data['cluster_epoch'] as num?)?.toInt() ?? 0;
    final String primaryDev =
        (data['primary_device_id'] ?? '').toString().trim();
    final String localDev = (data['local_device_id'] ?? '').toString().trim();
    return ClusterStatusProbeResult(
      httpStatus: 200,
      ok: ok,
      role: role,
      clusterEpoch: epoch,
      primaryDeviceId: primaryDev,
      localDeviceId: localDev,
      rc: ok ? 0 : ((decoded['error_code'] as num?)?.toInt() ?? -1),
      errName: (decoded['error_name'] ?? '').toString().trim(),
    );
  } on TimeoutException {
    return const ClusterStatusProbeResult(
      httpStatus: 0,
      ok: false,
      rc: -1001,
      errName: 'TIMEOUT',
    );
  } on Object {
    return const ClusterStatusProbeResult(
      httpStatus: 0,
      ok: false,
      rc: -1000,
      errName: 'UNREACHABLE',
    );
  } finally {
    client.close(force: true);
  }
}

/// Portable follower-to-primary auto-redirector (`BF-662` §3.3):
/// Detects `FOLLOWER_*` attachment, probes primary candidate `addrLan` via `6404`
/// (ignoring follower's stale `primaryNode.online`), enforces 3 anti-ping-pong criteria,
/// switches session seamlessly, and records `60s`-coalesced BF-658 diagnostic anchors.
class PortablePrimaryRedirector {
  PortablePrimaryRedirector({
    required ClusterState Function() readClusterState,
    required PrimaryConnectionConfig? Function() readCurrentConfig,
    required Future<bool> Function(PrimaryConnectionConfig nextCfg)
        switchToPrimary,
    this.onAuthRequired,
    PortableClusterStatusProbe? probe,
    ClientDiagRing? diagRing,
    DateTime Function()? clock,
    this.cooldown = const Duration(seconds: 15),
    this.probeTimeout = const Duration(milliseconds: 2500),
  })  : _readClusterState = readClusterState,
        _readCurrentConfig = readCurrentConfig,
        _switchToPrimary = switchToPrimary,
        _probe = probe ?? defaultProbeClusterStatus,
        _diagRing = diagRing ?? clientDiagRing,
        _clock = clock ?? DateTime.now;

  final ClusterState Function() _readClusterState;
  final PrimaryConnectionConfig? Function() _readCurrentConfig;
  final Future<bool> Function(PrimaryConnectionConfig nextCfg) _switchToPrimary;
  final void Function(String host, int port, String deviceName)? onAuthRequired;
  final PortableClusterStatusProbe _probe;
  final ClientDiagRing _diagRing;
  final DateTime Function() _clock;
  final Duration cooldown;
  final Duration probeTimeout;

  bool _inFlight = false;
  DateTime? _lastAttemptAt;

  /// Evaluates follower state and redirects to cluster primary if all 3 probe gates pass.
  Future<bool> maybeRedirectFromFollower({
    required String reason,
    bool urgent = false,
  }) async {
    if (_inFlight) {
      return false;
    }
    final ClusterState cluster = _readClusterState();
    if (!cluster.isFollowerAttached) {
      return false;
    }
    final PrimaryConnectionConfig? curCfg = _readCurrentConfig();
    if (curCfg == null) {
      return false;
    }
    final DateTime now = _clock();
    if (!urgent &&
        _lastAttemptAt != null &&
        now.difference(_lastAttemptAt!) < cooldown) {
      return false;
    }

    // Extract primary candidate addrLan WITHOUT trusting follower's stale primaryNode.online.
    ClusterNode? primaryNode;
    for (final ClusterNode n in cluster.nodes) {
      if (n.deviceId == cluster.primaryDeviceId || n.isPrimary) {
        primaryNode = n;
        break;
      }
    }
    if (primaryNode == null || primaryNode.addrLan.isEmpty) {
      return false;
    }
    final ({String host, int port, String scheme})? parsed = parseLanHostPort(
      primaryNode.addrLan,
      fallbackScheme: curCfg.scheme,
    );
    if (parsed == null) {
      return false;
    }
    if (parsed.host == curCfg.host && parsed.port == curCfg.port) {
      return false;
    }

    _inFlight = true;
    _lastAttemptAt = now;
    final Stopwatch sw = Stopwatch()..start();
    final String fromDev = cluster.localDeviceId;
    final String toDev = primaryNode.deviceId;
    try {
      final ClusterStatusProbeResult res = await _probe(
        host: parsed.host,
        port: parsed.port,
        scheme: parsed.scheme,
        authToken: curCfg.authToken,
        timeout: probeTimeout,
      );
      if (res.httpStatus == 401) {
        _diagRing.record(
          DiagMod.cliWs,
          3,
          'PRIMARY_REDIRECT_FAIL',
          fields: <String, Object?>{
            'from_dev': fromDev,
            'to_dev': toDev,
            'rc': 401,
            'err_name': 'HTTP_401',
            'control_only': 1,
          },
          coalesceKey: '$toDev|401',
          windowMs: 60000,
          nowMs: _clock().toUtc().millisecondsSinceEpoch,
        );
        onAuthRequired?.call(parsed.host, parsed.port, primaryNode.displayName);
        return false;
      }
      final bool isPrimaryRole = res.role.trim().toUpperCase() == 'PRIMARY';
      final bool epochOk = res.clusterEpoch >= cluster.clusterEpoch;
      if (res.httpStatus != 200 || !res.ok || !isPrimaryRole || !epochOk) {
        final int rc = !res.ok
            ? (res.rc != 0 ? res.rc : -1)
            : (!isPrimaryRole ? -2 : -3);
        final String errName = !res.ok
            ? (res.errName.isNotEmpty ? res.errName : 'PROBE_FAIL')
            : (!isPrimaryRole ? 'NOT_PRIMARY' : 'STALE_EPOCH');
        _diagRing.record(
          DiagMod.cliWs,
          4,
          'PRIMARY_REDIRECT_SKIP',
          fields: <String, Object?>{
            'from_dev': fromDev,
            'to_dev': toDev,
            'rc': rc,
            'err_name': errName,
            'control_only': 1,
          },
          coalesceKey: '$toDev|$rc',
          windowMs: 60000,
          nowMs: _clock().toUtc().millisecondsSinceEpoch,
        );
        return false;
      }

      final PrimaryConnectionConfig nextCfg = curCfg.copyWith(
        host: parsed.host,
        port: parsed.port,
        scheme: parsed.scheme,
        deviceId: toDev,
        spkiFingerprint: parsed.scheme == 'http' ? '' : null,
      );
      final bool switched = await _switchToPrimary(nextCfg);
      if (switched) {
        _diagRing.record(
          DiagMod.cliWs,
          6,
          'PROXY_FAILOVER',
          fields: <String, Object?>{
            'from_dev': fromDev,
            'to_dev': toDev,
            'mode': reason,
            'ms': sw.elapsedMilliseconds,
            'control_only': 1,
            'failover': 1,
          },
          nowMs: _clock().toUtc().millisecondsSinceEpoch,
        );
      }
      return switched;
    } on Object {
      _diagRing.record(
        DiagMod.cliWs,
        3,
        'PRIMARY_REDIRECT_FAIL',
        fields: <String, Object?>{
          'from_dev': fromDev,
          'to_dev': toDev,
          'rc': -1,
          'err_name': 'SWITCH_ERR',
          'control_only': 1,
        },
        coalesceKey: '$toDev|-1',
        windowMs: 60000,
        nowMs: _clock().toUtc().millisecondsSinceEpoch,
      );
      return false;
    } finally {
      _inFlight = false;
    }
  }
}

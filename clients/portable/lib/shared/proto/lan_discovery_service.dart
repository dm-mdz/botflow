import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:math';
import 'dart:typed_data';

import '../state/account_state.dart';
import 'gen/wire.gen.dart';
import 'http_ws_transport.dart';

typedef LanPeerReachabilityProber = Future<bool> Function(LanDiscoveredPeer peer);
typedef LanSubnetPingProber = Future<LanDiscoveredPeer?> Function(
  String ip,
  int port,
  Duration timeout,
);
typedef LanLocalIpv4Provider = Future<List<String>> Function();

/// Event-driven LAN discovery client combining:
/// 1. C11 UDP broadcast discovery (`src/biz/cluster/bf_biz_cluster_lan.c`, port `45889`)
/// 2. Zero-entitlement IPv4 `/24` concurrent HTTP `:41689` `dm.ping` scan (`BF-391`),
///    solving iOS 14+ silent drop of UDP broadcast without Apple multicast entitlement.
/// - iOS/macOS run UDP + `/24` HTTP scan in parallel on `start()` and `sendProbe()`.
/// - Android/other platforms run UDP first and auto-fallback to `/24` HTTP after 1.2s if
///   no UDP beacon/reply arrives (and on manual `sendProbe()` refresh).
/// - Zero idle background polling; `stop()` immediately cancels in-flight scans and closes
///   all sockets/HttpClients with zero leaks.
class LanDiscoveryService {
  LanDiscoveryService({
    this.beaconPort = defaultBeaconPort,
    this.httpRpcPort = PrimaryConnectionConfig.defaultHttpPort,
    this.enableNetworkSocket = true,
    this.subnetPingProber,
    this.localIpv4Provider,
    this.immediateSubnetScan,
    this.fallbackSubnetDelay = defaultFallbackSubnetDelay,
    this.subnetProbeTimeout = defaultSubnetProbeTimeout,
    this.subnetMaxConcurrency = defaultSubnetMaxConcurrency,
  });

  static const int defaultBeaconPort = 45889;
  static const int minPrimaryRoleTier = RoleTier.laptop;
  static const Duration defaultFallbackSubnetDelay = Duration(milliseconds: 1200);
  static const Duration defaultSubnetProbeTimeout = Duration(milliseconds: 450);
  static const int defaultSubnetMaxConcurrency = 40;

  static final Uint8List _dmPingPayloadBytes = Uint8List.fromList(
    utf8.encode('{"id":1,"method":"dm.ping","params":{}}'),
  );

  /// Probes whether a discovered LAN candidate responds on HTTP `:41689` (`dm.ping`).
  static Future<bool> defaultProbeReachability(LanDiscoveredPeer peer) async {
    final String host = peer.host.trim();
    if (host.isEmpty) {
      return false;
    }
    final int port =
        peer.port > 0 ? peer.port : PrimaryConnectionConfig.defaultHttpPort;
    final PrimaryConnectivityResult res = await HttpWsPrimaryTransport.pingOnly(
      PrimaryConnectionConfig(
        host: host,
        port: port,
        spkiFingerprint: peer.spkiFingerprint,
        connectTimeout: const Duration(milliseconds: 1800),
        requestTimeout: const Duration(milliseconds: 1800),
      ),
    );
    return res.ok;
  }

  /// Returns true strictly for RFC 1918 private LAN IPv4 addresses
  /// (`10.0.0.0/8`, `172.16.0.0/12`, `192.168.0.0/16`), excluding loopback (`127/8`),
  /// link-local (`169.254/16`), carrier-grade NAT (`100.64/10`), and multicast.
  static bool isPrivateLanIpv4(String ip) {
    final List<String> parts = ip.trim().split('.');
    if (parts.length != 4) {
      return false;
    }
    final List<int> octets = <int>[];
    for (final String p in parts) {
      final int? n = int.tryParse(p);
      if (n == null || n < 0 || n > 255) {
        return false;
      }
      octets.add(n);
    }
    final int a = octets[0];
    final int b = octets[1];
    if (a == 10) return true;
    if (a == 192 && b == 168) return true;
    if (a == 172 && b >= 16 && b <= 31) return true;
    return false;
  }

  /// Builds `.1..254` scan target IPs for each unique private LAN `/24` prefix
  /// present in [localIpv4s], excluding the device's own IP addresses.
  static List<String> buildSubnetScanTargets(Iterable<String> localIpv4s) {
    final Set<String> selfIps = <String>{};
    final List<String> prefixes = <String>[];
    final Set<String> seenPrefixes = <String>{};
    for (final String raw in localIpv4s) {
      final String ip = raw.trim();
      if (!isPrivateLanIpv4(ip)) {
        continue;
      }
      selfIps.add(ip);
      final int lastDot = ip.lastIndexOf('.');
      if (lastDot <= 0) continue;
      final String prefix = ip.substring(0, lastDot);
      if (seenPrefixes.add(prefix)) {
        prefixes.add(prefix);
      }
    }
    final List<String> targets = <String>[];
    for (final String prefix in prefixes) {
      for (int hostOctet = 1; hostOctet <= 254; hostOctet += 1) {
        final String candidate = '$prefix.$hostOctet';
        if (!selfIps.contains(candidate)) {
          targets.add(candidate);
        }
      }
    }
    return targets;
  }

  /// Enumerates local private LAN IPv4 addresses (prioritizing Wi-Fi interfaces such as `en0`/`wlan0`).
  static Future<List<String>> defaultLocalIpv4s() async {
    try {
      final List<NetworkInterface> ifaces = await NetworkInterface.list(
        includeLoopback: false,
        includeLinkLocal: false,
        type: InternetAddressType.IPv4,
      );
      final List<String> preferred = <String>[];
      final List<String> others = <String>[];
      for (final NetworkInterface iface in ifaces) {
        final String lowerName = iface.name.toLowerCase();
        final bool isPrimaryLanIface = lowerName.startsWith('en') ||
            lowerName.startsWith('wlan') ||
            lowerName.startsWith('eth') ||
            lowerName.startsWith('wi');
        for (final InternetAddress addr in iface.addresses) {
          final String ip = addr.address.trim();
          if (!isPrivateLanIpv4(ip)) continue;
          if (isPrimaryLanIface) {
            preferred.add(ip);
          } else {
            others.add(ip);
          }
        }
      }
      return <String>[...preferred, ...others];
    } on Object {
      return const <String>[];
    }
  }

  /// Parses an HTTP `dm.ping` RPC response from `<ip>:41689/rpc` into a reachable
  /// [LanDiscoveredPeer]. Tolerates both raw C11 envelopes (`{"ok":true,"result":{"pong":true,...}}`)
  /// and unwrapped result maps, as well as older cores omitting optional cluster metadata.
  static LanDiscoveredPeer? parsePingDiscoveryResponse(
    Map<Object?, Object?> decoded, {
    required String host,
    int port = PrimaryConnectionConfig.defaultHttpPort,
  }) {
    final String trimmedHost = host.trim();
    if (trimmedHost.isEmpty) {
      return null;
    }
    if (decoded['ok'] != true) {
      return null;
    }
    final Object? rawResult = decoded['result'];
    final Map<Object?, Object?> payload = rawResult is Map<Object?, Object?>
        ? rawResult
        : decoded;
    if (payload['pong'] != true) {
      return null;
    }

    final int rawTier = (payload['role_tier'] as num?)?.toInt() ?? 0;
    if (rawTier > 0 && rawTier < minPrimaryRoleTier) {
      return null;
    }
    final int effectiveTier = rawTier > 0 ? rawTier : minPrimaryRoleTier;

    final String deviceId = (payload['device_id'] ?? '').toString().trim();
    final String rawName = (payload['device_name'] ??
            payload['name'] ??
            payload['host_name'] ??
            '')
        .toString()
        .trim();
    final String displayName = rawName.isNotEmpty
        ? rawName
        : (deviceId.isNotEmpty ? deviceId : trimmedHost);

    final int rawPort = (payload['http_port'] as num?)?.toInt() ??
        (payload['port'] as num?)?.toInt() ??
        port;
    final int effectivePort = (rawPort > 0 && rawPort <= 65535)
        ? rawPort
        : PrimaryConnectionConfig.defaultHttpPort;

    final String role = (payload['role'] ?? payload['cluster_role'] ?? '')
        .toString()
        .trim()
        .toLowerCase();
    final String primaryDeviceId =
        (payload['primary_device_id'] ?? '').toString().trim();
    final int clusterEpoch = (payload['cluster_epoch'] as num?)?.toInt() ?? 0;
    final String accountHint = (payload['account_hint'] ??
            payload['account'] ??
            payload['account_name'] ??
            '')
        .toString()
        .trim();
    final String spki =
        (payload['spki_fingerprint'] ?? payload['spki'] ?? '').toString().trim();

    return LanDiscoveredPeer(
      deviceName: displayName,
      host: trimmedHost,
      port: effectivePort,
      accountHint: accountHint,
      spkiFingerprint: spki,
      role: role,
      deviceId: deviceId,
      primaryDeviceId: primaryDeviceId,
      roleTier: effectiveTier,
      clusterEpoch: clusterEpoch,
      reachable: true,
    );
  }

  /// Parses a C11 LAN UDP beacon/reply datagram into a [LanDiscoveredPeer].
  /// Filters out non-BotFlow packets and non-primary portable peers (`role_tier < 10`).
  static LanDiscoveredPeer? parseBeaconDatagram(
    List<int> data, {
    required String sourceIp,
  }) {
    if (data.isEmpty || data.length > 4096) {
      return null;
    }
    final String trimmedIp = sourceIp.trim();
    if (trimmedIp.isEmpty) {
      return null;
    }
    final Object? decoded;
    try {
      decoded = jsonDecode(utf8.decode(data, allowMalformed: false));
    } on Object {
      return null;
    }
    if (decoded is! Map<Object?, Object?>) {
      return null;
    }
    final String kind = (decoded['kind'] ?? '').toString().trim();
    if (kind != 'bf_lan_beacon' && kind != 'bf_lan_reply') {
      return null;
    }
    final int roleTier = (decoded['role_tier'] as num?)?.toInt() ?? 0;
    if (roleTier < minPrimaryRoleTier) {
      return null;
    }
    final String deviceId = (decoded['device_id'] ?? '').toString().trim();
    final String rawName = (decoded['name'] ?? '').toString().trim();
    final String displayName = rawName.isNotEmpty
        ? rawName
        : (deviceId.isNotEmpty ? deviceId : 'BotFlow 主电脑');
    final int rawPort = (decoded['port'] as num?)?.toInt() ??
        PrimaryConnectionConfig.defaultHttpPort;
    final int port = (rawPort > 0 && rawPort <= 65535)
        ? rawPort
        : PrimaryConnectionConfig.defaultHttpPort;
    final String accountHint =
        (decoded['account'] ?? decoded['account_name'] ?? '').toString().trim();
    final String spki = (decoded['spki'] ?? '').toString().trim();
    final String role = (decoded['role'] ?? decoded['cluster_role'] ?? '')
        .toString()
        .trim()
        .toLowerCase();
    final String primaryDeviceId =
        (decoded['primary_device_id'] ?? '').toString().trim();
    final int clusterEpoch = (decoded['cluster_epoch'] as num?)?.toInt() ?? 0;

    return LanDiscoveredPeer(
      deviceName: displayName,
      host: trimmedIp,
      port: port,
      accountHint: accountHint,
      spkiFingerprint: spki,
      role: role,
      deviceId: deviceId,
      primaryDeviceId: primaryDeviceId,
      roleTier: roleTier,
      clusterEpoch: clusterEpoch,
    );
  }

  final int beaconPort;
  final int httpRpcPort;
  final bool enableNetworkSocket;
  final LanSubnetPingProber? subnetPingProber;
  final LanLocalIpv4Provider? localIpv4Provider;
  final bool? immediateSubnetScan;
  final Duration fallbackSubnetDelay;
  final Duration subnetProbeTimeout;
  final int subnetMaxConcurrency;

  RawDatagramSocket? _socket;
  StreamSubscription<RawSocketEvent>? _sub;
  void Function(LanDiscoveredPeer peer)? _onPeer;
  Timer? _fallbackScanTimer;
  HttpClient? _scanClient;
  int _scanGeneration = 0;
  bool _udpPeerFound = false;
  bool _running = false;

  bool get isRunning => _running;

  bool get _shouldImmediateSubnetScan =>
      immediateSubnetScan ?? (Platform.isIOS || Platform.isMacOS);

  bool get _canRunSubnetScan =>
      enableNetworkSocket ||
      (subnetPingProber != null && localIpv4Provider != null);

  /// Starts passive UDP reception + `bf_lan_probe` broadcast, plus parallel or
  /// fallback `/24 :41689` HTTP `dm.ping` subnet scanning (`BF-391`).
  Future<void> start(void Function(LanDiscoveredPeer peer) onPeer) async {
    _onPeer = onPeer;
    if (!_canRunSubnetScan || _running) {
      return;
    }
    _running = true;
    _udpPeerFound = false;

    if (enableNetworkSocket) {
      await _startUdpListener();
    }
    if (!_running) {
      return;
    }

    if (_shouldImmediateSubnetScan) {
      unawaited(_triggerSubnetScan());
    } else {
      _fallbackScanTimer?.cancel();
      _fallbackScanTimer = Timer(fallbackSubnetDelay, () {
        if (_running && !_udpPeerFound) {
          unawaited(_triggerSubnetScan());
        }
      });
    }
  }

  Future<void> _startUdpListener() async {
    RawDatagramSocket? bound;
    try {
      bound = await RawDatagramSocket.bind(
        InternetAddress.anyIPv4,
        beaconPort,
        reuseAddress: true,
        reusePort: false,
      );
    } on Object {
      try {
        bound = await RawDatagramSocket.bind(
          InternetAddress.anyIPv4,
          0,
          reuseAddress: true,
        );
      } on Object {
        // Keep _running=true so /24 HTTP subnet discovery still succeeds on restricted OSes.
        return;
      }
    }

    if (!_running) {
      bound.close();
      return;
    }

    try {
      bound.broadcastEnabled = true;
    } on Object {
      // Restricted environments may disallow broadcast; still accept unicast & /24 HTTP.
    }

    _socket = bound;
    _sub = bound.listen(
      (RawSocketEvent event) {
        if (event != RawSocketEvent.read) {
          return;
        }
        final RawDatagramSocket? sock = _socket;
        if (sock == null) {
          return;
        }
        Datagram? dgram = sock.receive();
        while (dgram != null) {
          final LanDiscoveredPeer? peer = parseBeaconDatagram(
            dgram.data,
            sourceIp: dgram.address.address,
          );
          if (peer != null) {
            _udpPeerFound = true;
            _fallbackScanTimer?.cancel();
            _fallbackScanTimer = null;
            _onPeer?.call(peer);
          }
          dgram = sock.receive();
        }
      },
      onError: (_) {},
      cancelOnError: false,
    );

    _sendUdpProbeOnly();
  }

  void _sendUdpProbeOnly() {
    final RawDatagramSocket? sock = _socket;
    if (!_running || sock == null) {
      return;
    }
    final int nonce = Random().nextInt(1 << 30);
    final Uint8List payload = Uint8List.fromList(
      utf8.encode(
        jsonEncode(<String, Object?>{
          'kind': 'bf_lan_probe',
          'v': wireCurrentProtoVer,
          'nonce': 'p_$nonce',
        }),
      ),
    );
    try {
      sock.send(
        payload,
        InternetAddress('255.255.255.255'),
        beaconPort,
      );
    } on Object {
      // Ignore transient broadcast send failures (e.g. iOS without multicast entitlement).
    }
  }

  /// Sends a `bf_lan_probe` UDP broadcast and triggers a fresh `/24 :41689` HTTP scan.
  void sendProbe() {
    if (!_running) {
      return;
    }
    _sendUdpProbeOnly();
    if (_canRunSubnetScan) {
      unawaited(_triggerSubnetScan());
    }
  }

  /// Runs a bounded-concurrency IPv4 `/24` HTTP `:41689` `dm.ping` scan (`BF-391`).
  Future<void> _triggerSubnetScan() async {
    if (!_running || !_canRunSubnetScan) {
      return;
    }
    final int gen = ++_scanGeneration;
    _closeScanClient();

    final LanLocalIpv4Provider ipProvider =
        localIpv4Provider ?? defaultLocalIpv4s;
    final List<String> localIps = await ipProvider();
    if (!_running || gen != _scanGeneration) {
      return;
    }
    final List<String> targets = buildSubnetScanTargets(localIps);
    if (targets.isEmpty) {
      return;
    }

    HttpClient? ownedClient;
    if (subnetPingProber == null) {
      ownedClient = HttpClient()
        ..connectionTimeout = subnetProbeTimeout
        ..idleTimeout = const Duration(seconds: 2)
        ..maxConnectionsPerHost = 2;
      _scanClient = ownedClient;
    }

    final int workerCount =
        targets.length < subnetMaxConcurrency ? targets.length : subnetMaxConcurrency;
    int nextIndex = 0;

    Future<void> worker() async {
      while (_running && gen == _scanGeneration) {
        final int idx = nextIndex++;
        if (idx >= targets.length) {
          return;
        }
        final String ip = targets[idx];
        LanDiscoveredPeer? peer;
        try {
          if (subnetPingProber != null) {
            peer = await subnetPingProber!(ip, httpRpcPort, subnetProbeTimeout);
          } else if (ownedClient != null) {
            peer = await _probeIpViaHttpClient(
              ownedClient,
              ip: ip,
              port: httpRpcPort,
              timeout: subnetProbeTimeout,
            );
          }
        } on Object {
          peer = null;
        }
        if (peer != null && _running && gen == _scanGeneration) {
          _onPeer?.call(peer);
        }
      }
    }

    try {
      await Future.wait<void>(
        List<Future<void>>.generate(workerCount, (_) => worker()),
      );
    } finally {
      if (ownedClient != null) {
        ownedClient.close(force: true);
        if (identical(_scanClient, ownedClient)) {
          _scanClient = null;
        }
      }
    }
  }

  static Future<LanDiscoveredPeer?> _probeIpViaHttpClient(
    HttpClient client, {
    required String ip,
    required int port,
    required Duration timeout,
  }) async {
    try {
      final Uri uri = Uri.http('$ip:$port', '/rpc');
      final HttpClientRequest req = await client.postUrl(uri).timeout(timeout);
      req.persistentConnection = false;
      req.headers.set(HttpHeaders.contentTypeHeader, 'application/json');
      req.contentLength = _dmPingPayloadBytes.length;
      req.add(_dmPingPayloadBytes);
      final HttpClientResponse resp = await req.close().timeout(timeout);
      if (resp.statusCode != 200) {
        await resp.drain<void>().timeout(timeout);
        return null;
      }
      final String body =
          await utf8.decoder.bind(resp).join().timeout(timeout);
      final Object? decoded = jsonDecode(body);
      if (decoded is! Map<Object?, Object?>) {
        return null;
      }
      return parsePingDiscoveryResponse(decoded, host: ip, port: port);
    } on Object {
      return null;
    }
  }

  void _closeScanClient() {
    final HttpClient? client = _scanClient;
    _scanClient = null;
    client?.close(force: true);
  }

  /// Stops UDP listening and immediately cancels any in-flight `/24` HTTP scan.
  Future<void> stop() async {
    _running = false;
    _scanGeneration += 1;
    _onPeer = null;
    _fallbackScanTimer?.cancel();
    _fallbackScanTimer = null;
    _closeScanClient();
    final StreamSubscription<RawSocketEvent>? sub = _sub;
    _sub = null;
    if (sub != null) {
      await sub.cancel();
    }
    final RawDatagramSocket? sock = _socket;
    _socket = null;
    sock?.close();
  }
}

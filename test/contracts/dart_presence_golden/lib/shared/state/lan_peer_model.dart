/// Discovered LAN candidate peer for quick enrollment, ranked with strict
/// `role == "primary"` and `:41689` reachability priority (`BF-370`).
class LanDiscoveredPeer {
  const LanDiscoveredPeer({
    required this.deviceName,
    required this.host,
    required this.port,
    required this.accountHint,
    required this.spkiFingerprint,
    this.role = '',
    this.deviceId = '',
    this.primaryDeviceId = '',
    this.roleTier = 0,
    this.clusterEpoch = 0,
    this.reachable,
  });

  final String deviceName;
  final String host;
  final int port;
  final String accountHint;
  final String spkiFingerprint;
  final String role;
  final String deviceId;
  final String primaryDeviceId;
  final int roleTier;
  final int clusterEpoch;

  /// `:41689` reachability probe result (`null` = not yet probed / unknown).
  final bool? reachable;

  bool get isPrimary {
    final String norm = role.trim().toLowerCase();
    if (norm == 'primary' || norm == 'master' || norm == 'leader') {
      return true;
    }
    if (norm == 'follower' || norm == 'secondary' || norm == 'standby') {
      return false;
    }
    return deviceId.isNotEmpty &&
        primaryDeviceId.isNotEmpty &&
        deviceId == primaryDeviceId;
  }

  bool get isFollower {
    final String norm = role.trim().toLowerCase();
    if (norm == 'follower' || norm == 'secondary' || norm == 'standby') {
      return true;
    }
    return deviceId.isNotEmpty &&
        primaryDeviceId.isNotEmpty &&
        deviceId != primaryDeviceId;
  }

  LanDiscoveredPeer copyWith({
    String? deviceName,
    String? host,
    int? port,
    String? accountHint,
    String? spkiFingerprint,
    String? role,
    String? deviceId,
    String? primaryDeviceId,
    int? roleTier,
    int? clusterEpoch,
    bool? reachable,
    bool clearReachable = false,
  }) {
    return LanDiscoveredPeer(
      deviceName: deviceName ?? this.deviceName,
      host: host ?? this.host,
      port: port ?? this.port,
      accountHint: accountHint ?? this.accountHint,
      spkiFingerprint: spkiFingerprint ?? this.spkiFingerprint,
      role: role ?? this.role,
      deviceId: deviceId ?? this.deviceId,
      primaryDeviceId: primaryDeviceId ?? this.primaryDeviceId,
      roleTier: roleTier ?? this.roleTier,
      clusterEpoch: clusterEpoch ?? this.clusterEpoch,
      reachable: clearReachable ? null : (reachable ?? this.reachable),
    );
  }
}

/// Deterministic priority score (`BF-370`):
/// reachable primary (60) > unknown primary (50) > reachable generic (40) >
/// unknown generic (30) > reachable follower (20) > unknown follower (10) >
/// unreachable primary (5) > unreachable follower/generic (0).
int lanPeerPriorityScore(LanDiscoveredPeer p) {
  if (p.reachable == false) {
    return p.isPrimary ? 5 : 0;
  }
  if (p.isPrimary) {
    return p.reachable == true ? 60 : 50;
  }
  if (!p.isFollower) {
    return p.reachable == true ? 40 : 30;
  }
  return p.reachable == true ? 20 : 10;
}

/// Stable priority sort for discovered LAN peers (`BF-370`).
List<LanDiscoveredPeer> sortLanPeers(List<LanDiscoveredPeer> input) {
  final List<({int idx, LanDiscoveredPeer peer})> indexed =
      <({int idx, LanDiscoveredPeer peer})>[
    for (int i = 0; i < input.length; i++) (idx: i, peer: input[i]),
  ];
  indexed.sort((
    ({int idx, LanDiscoveredPeer peer}) a,
    ({int idx, LanDiscoveredPeer peer}) b,
  ) {
    final int scoreDiff =
        lanPeerPriorityScore(b.peer) - lanPeerPriorityScore(a.peer);
    if (scoreDiff != 0) {
      return scoreDiff;
    }
    final int epochDiff = b.peer.clusterEpoch - a.peer.clusterEpoch;
    if (epochDiff != 0) {
      return epochDiff;
    }
    final int tierDiff = b.peer.roleTier - a.peer.roleTier;
    if (tierDiff != 0) {
      return tierDiff;
    }
    return a.idx - b.idx;
  });
  return indexed.map((({int idx, LanDiscoveredPeer peer}) e) => e.peer).toList();
}

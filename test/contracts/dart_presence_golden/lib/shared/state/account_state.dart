import 'dart:convert';
import 'dart:typed_data';

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/qr_scanner_channel.dart';
import '../../plat/secure_storage_channel.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/gen/wire.gen.dart';
import '../proto/http_ws_transport.dart';
import '../proto/primary_connector.dart';
import 'account_quota_helpers.dart';
import 'lan_peer_model.dart';
import 'primary_session_hydrator.dart';

export 'account_quota_helpers.dart';
export 'lan_peer_model.dart';

/// Account & direct-network enrollment state for portable controller (`role_tier = 1`).
class AccountState {
  const AccountState({
    required this.accountName,
    required this.avatarJson,
    required this.enrolled,
    required this.primaryHost,
    required this.primaryPort,
    required this.lanPeers,
    required this.quotaBuckets,
    this.selectedQuotaDeviceId = '',
    this.quotaBucketsByDevice = const <String, List<QuotaBucketItem>>{},
    this.quotaOfflineByDevice = const <String, bool>{},
    this.quotaRefreshing = false,
    this.lastStatusMessage,
    this.lastProbedAtMs = 0, this.isStale = false, this.quotaError,
  });

  const AccountState.empty()
      : accountName = '',
        avatarJson = '',
        enrolled = false,
        primaryHost = '',
        primaryPort = PrimaryConnectionConfig.defaultHttpPort,
        lanPeers = const <LanDiscoveredPeer>[],
        quotaBuckets = const <QuotaBucketItem>[],
        selectedQuotaDeviceId = '',
        quotaBucketsByDevice = const <String, List<QuotaBucketItem>>{},
        quotaOfflineByDevice = const <String, bool>{},
        quotaRefreshing = false,
        lastStatusMessage = null,
        lastProbedAtMs = 0, isStale = false, quotaError = null;

  final String accountName;
  final String avatarJson;
  final bool enrolled;
  final String primaryHost;
  final int primaryPort;
  final List<LanDiscoveredPeer> lanPeers;
  final List<QuotaBucketItem> quotaBuckets;
  final String selectedQuotaDeviceId;
  final Map<String, List<QuotaBucketItem>> quotaBucketsByDevice;
  final Map<String, bool> quotaOfflineByDevice;
  final bool quotaRefreshing;
  final String? lastStatusMessage;
  final int lastProbedAtMs;
  final bool isStale;
  final String? quotaError;

  /// Active quota buckets for the currently selected host, falling back to
  /// legacy/default synced [quotaBuckets] when no host-specific snapshot exists yet.
  List<QuotaBucketItem> get activeQuotaBuckets {
    final String key = selectedQuotaDeviceId.trim();
    if (key.isNotEmpty && quotaBucketsByDevice.containsKey(key)) {
      return quotaBucketsByDevice[key]!;
    }
    if (key.isEmpty && quotaBucketsByDevice.containsKey('')) {
      return quotaBucketsByDevice['']!;
    }
    return quotaBuckets;
  }

  /// Returns cached quota buckets strictly isolated to [deviceId].
  List<QuotaBucketItem> quotaBucketsForDevice(String deviceId) {
    final String key = deviceId.trim();
    if (quotaBucketsByDevice.containsKey(key)) {
      return quotaBucketsByDevice[key]!;
    }
    if (key.isEmpty || selectedQuotaDeviceId.trim().isEmpty) {
      return quotaBuckets;
    }
    return const <QuotaBucketItem>[];
  }

  bool isQuotaDeviceOffline(String deviceId) {
    return quotaOfflineByDevice[deviceId.trim()] == true;
  }

  AccountState copyWith({
    String? accountName,
    String? avatarJson,
    bool? enrolled,
    String? primaryHost,
    int? primaryPort,
    List<LanDiscoveredPeer>? lanPeers,
    List<QuotaBucketItem>? quotaBuckets,
    String? selectedQuotaDeviceId,
    Map<String, List<QuotaBucketItem>>? quotaBucketsByDevice,
    Map<String, bool>? quotaOfflineByDevice,
    bool? quotaRefreshing,
    String? lastStatusMessage,
    int? lastProbedAtMs, bool? isStale, String? quotaError, bool clearQuotaError = false,
  }) {
    return AccountState(
      accountName: accountName ?? this.accountName,
      avatarJson: avatarJson ?? this.avatarJson,
      enrolled: enrolled ?? this.enrolled,
      primaryHost: primaryHost ?? this.primaryHost,
      primaryPort: primaryPort ?? this.primaryPort,
      lanPeers: lanPeers ?? this.lanPeers,
      quotaBuckets: quotaBuckets ?? this.quotaBuckets,
      selectedQuotaDeviceId:
          selectedQuotaDeviceId ?? this.selectedQuotaDeviceId,
      quotaBucketsByDevice:
          quotaBucketsByDevice ?? this.quotaBucketsByDevice,
      quotaOfflineByDevice:
          quotaOfflineByDevice ?? this.quotaOfflineByDevice,
      quotaRefreshing: quotaRefreshing ?? this.quotaRefreshing,
      lastStatusMessage: lastStatusMessage ?? this.lastStatusMessage,
      lastProbedAtMs: lastProbedAtMs ?? this.lastProbedAtMs,
      isStale: isStale ?? this.isStale,
      quotaError: clearQuotaError ? null : (quotaError ?? this.quotaError),
    );
  }
}

class AccountNotifier extends StateNotifier<AccountState> {
  AccountNotifier(
    super.initial, {
    required PortableRpcClient rpc,
  }) : _rpc = rpc;

  static const List<String> defaultQuotaVendors = kDefaultQuotaVendors;

  final PortableRpcClient _rpc;
  int _quotaReqGen = 0;
  final Map<String, int> _quotaReqGenByDevice = <String, int>{};

  void applySyncedAccount({
    String? accountName,
    String? avatarJson,
    bool? enrolled,
    String? primaryHost,
    int? primaryPort,
    List<QuotaBucketItem>? quotaBuckets,
    String? quotaDeviceId,
    String? lastStatusMessage,
  }) {
    Map<String, List<QuotaBucketItem>>? nextByDevice;
    List<QuotaBucketItem>? nextVisibleBuckets = quotaBuckets;
    if (quotaBuckets != null) {
      final String targetKey = (quotaDeviceId ?? '').trim();
      final Map<String, List<QuotaBucketItem>> copy =
          Map<String, List<QuotaBucketItem>>.from(state.quotaBucketsByDevice);
      copy[targetKey] = List<QuotaBucketItem>.unmodifiable(quotaBuckets);
      nextByDevice = Map<String, List<QuotaBucketItem>>.unmodifiable(copy);
      final String activeKey = state.selectedQuotaDeviceId.trim();
      if (activeKey.isNotEmpty && targetKey != activeKey) {
        nextVisibleBuckets = state.quotaBuckets;
      }
    }
    state = state.copyWith(
      accountName: accountName,
      avatarJson: avatarJson,
      enrolled: enrolled,
      primaryHost: primaryHost,
      primaryPort: primaryPort,
      quotaBuckets: nextVisibleBuckets,
      quotaBucketsByDevice: nextByDevice,
      lastStatusMessage: lastStatusMessage,
    );
  }

  /// Inserts or updates a LAN UDP discovered peer (deduplicated by host) and
  /// re-ranks strictly by `role == primary` & `:41689` reachability (`BF-370`).
  void upsertLanPeer(LanDiscoveredPeer peer) {
    final String key = peer.host.trim();
    if (key.isEmpty) {
      return;
    }
    final List<LanDiscoveredPeer> next = List<LanDiscoveredPeer>.from(
      state.lanPeers,
    );
    final int idx = next.indexWhere((LanDiscoveredPeer p) => p.host == key);
    if (idx >= 0) {
      final LanDiscoveredPeer existing = next[idx];
      final bool? mergedReachable = peer.reachable ??
          (existing.port == peer.port ? existing.reachable : null);
      final LanDiscoveredPeer merged = peer.copyWith(
        role: peer.role.isNotEmpty ? peer.role : existing.role,
        deviceId: peer.deviceId.isNotEmpty ? peer.deviceId : existing.deviceId,
        primaryDeviceId: peer.primaryDeviceId.isNotEmpty
            ? peer.primaryDeviceId
            : existing.primaryDeviceId,
        roleTier: peer.roleTier > 0 ? peer.roleTier : existing.roleTier,
        clusterEpoch: peer.clusterEpoch > 0
            ? peer.clusterEpoch
            : existing.clusterEpoch,
        reachable: mergedReachable,
      );
      if (existing.deviceName == merged.deviceName &&
          existing.port == merged.port &&
          existing.accountHint == merged.accountHint &&
          existing.spkiFingerprint == merged.spkiFingerprint &&
          existing.role == merged.role &&
          existing.deviceId == merged.deviceId &&
          existing.primaryDeviceId == merged.primaryDeviceId &&
          existing.roleTier == merged.roleTier &&
          existing.clusterEpoch == merged.clusterEpoch &&
          existing.reachable == merged.reachable) {
        return;
      }
      next[idx] = merged;
    } else {
      next.add(peer);
    }
    state = state.copyWith(lanPeers: sortLanPeers(next));
  }

  /// Updates `:41689` reachability for [host] and re-ranks candidates so
  /// unreachable hosts are automatically demoted below reachable primaries.
  void updateLanPeerReachability(String host, bool reachable) {
    final String key = host.trim();
    if (key.isEmpty) {
      return;
    }
    final int idx =
        state.lanPeers.indexWhere((LanDiscoveredPeer p) => p.host == key);
    if (idx < 0 || state.lanPeers[idx].reachable == reachable) {
      return;
    }
    final List<LanDiscoveredPeer> next = List<LanDiscoveredPeer>.from(
      state.lanPeers,
    );
    next[idx] = next[idx].copyWith(reachable: reachable);
    state = state.copyWith(lanPeers: sortLanPeers(next));
  }

  void clearLanPeers() {
    if (state.lanPeers.isEmpty) {
      return;
    }
    state = state.copyWith(lanPeers: const <LanDiscoveredPeer>[]);
  }

  /// Executes real `dev.cluster.enroll(6421)` via mandatory `0x04` sensitive frame
  /// after QR signature validation succeeds.
  Future<bool> enrollWithQrPayload(PairingQrPayload payload) async {
    final Map<String, Object?> resp = await _rpc.callSensitive(
      BfRpcIds.devClusterEnroll,
      'dev.cluster.enroll',
      <String, Object?>{
        'action': 'join_qr',
        'scheme': payload.schemeType,
        'host': payload.host,
        'port': payload.port,
        'account_id': payload.accountId,
        'spki': payload.spkiFingerprint,
        if (payload.token != null) 'token': payload.token,
        'role_tier': RoleTier.portableCtrl,
      },
    );
    if (resp['ok'] != true) {
      return false;
    }
    state = state.copyWith(
      accountName: payload.accountId,
      enrolled: true,
      primaryHost: payload.host,
      primaryPort: payload.port,
      lastStatusMessage: '已完成扫码入网',
    );
    return true;
  }

  /// Enrolls using manually entered account name + passphrase bytes via C11
  /// `dev.cluster.enroll(6421)` (`action: 'login'`, `0x04` sensitive frame)
  /// and deterministically zeroes [passphraseBytes] in `finally`.
  Future<bool> enrollWithAccountPassphrase({
    required String accountName,
    required Uint8List passphraseBytes,
    required String host,
    int port = PrimaryConnectionConfig.defaultHttpPort,
  }) async {
    final String trimmedAcct = accountName.trim();
    final String trimmedHost = host.trim();
    if (trimmedAcct.isEmpty || trimmedHost.isEmpty || passphraseBytes.isEmpty) {
      zeroizeBytes(passphraseBytes);
      return false;
    }
    try {
      final String passphrase = utf8.decode(passphraseBytes);
      final Map<String, Object?> resp = await _rpc.callSensitive(
        BfRpcIds.devClusterEnroll,
        'dev.cluster.enroll',
        <String, Object?>{
          'action': 'login',
          'account_name': trimmedAcct,
          'passphrase': passphrase,
          'host': trimmedHost,
          'port': port,
          'role_tier': RoleTier.portableCtrl,
        },
      );
      if (resp['ok'] != true) {
        return false;
      }
      state = state.copyWith(
        accountName: trimmedAcct,
        enrolled: true,
        primaryHost: trimmedHost,
        primaryPort: port,
        lastStatusMessage: '账号登录成功：$trimmedAcct',
      );
      return true;
    } finally {
      zeroizeBytes(passphraseBytes);
    }
  }

  /// Syncs account avatar via `dev.account.avatar_set(6424)` (<= 144KB payload).
  Future<bool> setAccountAvatar(String avatarJson) async {
    if (avatarJson.length > 144 * 1024) {
      return false;
    }
    final Map<String, Object?> resp = await _rpc.call(
      'dev.account.avatar_set',
      <String, Object?>{'avatar_json': avatarJson},
      linkId: BfRpcIds.devAccountAvatarSet,
    );
    if (resp['ok'] != true) {
      return false;
    }
    state = state.copyWith(
      avatarJson: avatarJson,
      lastStatusMessage: '账号头像已同步到集群',
    );
    return true;
  }

  /// Switches active quota host with instant cached hydration and race-free fetch (`BF-640`).
  Future<void> selectQuotaDevice(
    String deviceId, {
    List<String> vendors = const <String>[],
    bool isOnline = true,
    bool forceRefresh = false,
    String? previousDeviceId,
  }) async {
    final String devId = deviceId.trim();
    final int selGen = ++_quotaReqGen;

    final Map<String, List<QuotaBucketItem>> nextByDev =
        Map<String, List<QuotaBucketItem>>.from(state.quotaBucketsByDevice);
    final Map<String, bool> nextOffline =
        Map<String, bool>.from(state.quotaOfflineByDevice);

    // Preserve any initial unkeyed buckets under the previous default host so
    // switching back yields an immediate zero-flicker cache hit.
    final String prevKey = (previousDeviceId ?? '').trim();
    if (state.selectedQuotaDeviceId.trim().isEmpty &&
        prevKey.isNotEmpty &&
        prevKey != devId &&
        !nextByDev.containsKey(prevKey) &&
        state.quotaBuckets.isNotEmpty) {
      nextByDev[prevKey] = List<QuotaBucketItem>.unmodifiable(
        state.quotaBuckets,
      );
    }

    final List<QuotaBucketItem> cached =
        nextByDev[devId] ?? const <QuotaBucketItem>[];

    if (!isOnline) {
      _quotaReqGenByDevice[devId] = selGen;
      nextOffline[devId] = true;
      state = state.copyWith(
        selectedQuotaDeviceId: devId,
        quotaBuckets: cached,
        quotaBucketsByDevice:
            Map<String, List<QuotaBucketItem>>.unmodifiable(nextByDev),
        quotaOfflineByDevice: Map<String, bool>.unmodifiable(nextOffline),
        quotaRefreshing: false,
      );
      return;
    }

    nextOffline[devId] = false;
    final bool cacheStaleOrOld = state.isStale ||
        state.lastProbedAtMs <= 0 ||
        (DateTime.now().millisecondsSinceEpoch - state.lastProbedAtMs) > 60000;
    final bool shouldFetch = forceRefresh || cached.isEmpty || cacheStaleOrOld;
    state = state.copyWith(
      selectedQuotaDeviceId: devId,
      quotaBuckets: cached,
      quotaBucketsByDevice: Map<String, List<QuotaBucketItem>>.unmodifiable(nextByDev),
      quotaOfflineByDevice: Map<String, bool>.unmodifiable(nextOffline),
      quotaRefreshing: shouldFetch,
      clearQuotaError: true,
    );

    if (shouldFetch) {
      await refreshQuota(targetDeviceId: devId, force: false, vendors: vendors);
    }
  }

  /// Automatically falls back to [fallbackDeviceId] (local/Primary or first
  /// online harness host) and refreshes quota when the currently selected host
  /// drops offline or loses executable harness capability mid-session (`BF-640`).
  Future<bool> reconcileQuotaDeviceWithOnlineHosts({
    required List<String> onlineHarnessDeviceIds,
    required String fallbackDeviceId,
    List<String> fallbackVendors = const <String>[],
  }) async {
    final String currentSel = state.selectedQuotaDeviceId.trim();
    if (currentSel.isEmpty || onlineHarnessDeviceIds.contains(currentSel)) {
      return false;
    }
    final String nextFallback = fallbackDeviceId.trim();
    if (nextFallback.isEmpty) {
      final int clearGen = ++_quotaReqGen;
      _quotaReqGenByDevice[currentSel] = clearGen;
      _quotaReqGenByDevice[''] = clearGen;
      final Map<String, List<QuotaBucketItem>> nextByDev =
          Map<String, List<QuotaBucketItem>>.from(state.quotaBucketsByDevice)
            ..remove('');
      state = state.copyWith(
        selectedQuotaDeviceId: '',
        quotaBuckets: const <QuotaBucketItem>[],
        quotaBucketsByDevice:
            Map<String, List<QuotaBucketItem>>.unmodifiable(nextByDev),
        quotaRefreshing: false,
      );
      return true;
    }
    await selectQuotaDevice(
      nextFallback,
      vendors: fallbackVendors,
      isOnline: true,
      forceRefresh: true,
    );
    return true;
  }

  /// Refreshes quota for [targetDeviceId] (defaulting to selected host) via
  /// `acct.quota.probe(4880)` when [force] is true or `acct.quota.get(4869)` otherwise.
  /// Strictly isolates per-device snapshots and guards out-of-order completions.
  Future<void> refreshQuota({
    String? targetDeviceId,
    bool force = false,
    List<String> vendors = const <String>[],
    String? fallbackDeviceId,
    List<String> fallbackVendors = const <String>[],
  }) async {
    final int gen = ++_quotaReqGen;
    final String devId = (targetDeviceId ?? state.selectedQuotaDeviceId).trim();
    _quotaReqGenByDevice[devId] = gen;
    final String currentSel = state.selectedQuotaDeviceId.trim();
    final String effectiveSel =
        (currentSel.isEmpty && devId.isNotEmpty) ? devId : currentSel;

    if (effectiveSel == devId) {
      state = state.copyWith(selectedQuotaDeviceId: effectiveSel, quotaRefreshing: true, clearQuotaError: true);
    }

    try {
      final List<String> targetVendors = normalizeQuotaVendors(vendors);
      final List<Map<String, Object?>?> responses = await Future.wait(
        targetVendors.map((String vendor) => _fetchVendorQuota(vendor: vendor, targetDeviceId: devId, force: force)),
      );
      if (!mounted) return;

      bool sawOffline = false;
      bool sawTimeout = false;
      bool sawStale = false;
      bool sawValidOnline = false;
      bool sawAnySucceededResponse = false;
      final Set<String> seenResponseVendors = <String>{};
      final Set<String> seenLegacyKeys = <String>{};
      final List<QuotaBucketItem> merged = <QuotaBucketItem>[];

      for (final Map<String, Object?>? resp in responses) {
        if (resp == null) continue;
        final String respDevId = (resp['device_id'] ?? '').toString().trim();
        if (devId.isNotEmpty && respDevId.isNotEmpty && respDevId != devId) continue;
        if (isOfflineQuotaResponse(resp)) {
          sawOffline = true;
          continue;
        }
        if (isTimeoutQuotaResponse(resp)) {
          sawTimeout = true;
          continue;
        }
        if (resp['ok'] == false) continue;
        if (isQuotaResponseStale(resp)) sawStale = true;
        sawAnySucceededResponse = true;
        final String respVendor = (resp['vendor'] ?? '').toString().trim().toLowerCase();
        if (respVendor.isNotEmpty && !seenResponseVendors.add(respVendor)) continue;
        final List<QuotaBucketItem> parsed = _parseQuotaResponse(resp);
        if (parsed.isNotEmpty) {
          sawValidOnline = true;
          if (respVendor.isEmpty) {
            for (final QuotaBucketItem item in parsed) {
              final String grp = normalizeQuotaGroupLabel(item.groupLabel).toLowerCase();
              final String k = '${item.vendorId.toLowerCase()}::$grp::${item.windowLabel.toLowerCase()}';
              if (seenLegacyKeys.add(k)) merged.add(item);
            }
          } else {
            merged.addAll(parsed);
          }
        } else if (resp['valid'] == true) {
          sawValidOnline = true;
        }
      }

      final bool isLatestForDevice = _quotaReqGenByDevice[devId] == gen;
      final bool isOfflineResult = sawOffline && !sawValidOnline;
      Map<String, List<QuotaBucketItem>>? nextByDev;
      Map<String, bool>? nextOffline;

      if (isLatestForDevice) {
        if (isOfflineResult) {
          nextOffline = Map<String, bool>.from(state.quotaOfflineByDevice)..[devId] = true;
        } else if (sawValidOnline) {
          nextOffline = Map<String, bool>.from(state.quotaOfflineByDevice)..[devId] = false;
          nextByDev = Map<String, List<QuotaBucketItem>>.from(state.quotaBucketsByDevice)
            ..[devId] = List<QuotaBucketItem>.unmodifiable(merged);
        } else if (!sawOffline && sawAnySucceededResponse) {
          nextOffline = Map<String, bool>.from(state.quotaOfflineByDevice)..[devId] = false;
        }
      }

      final bool stillCurrent = gen == _quotaReqGen && isLatestForDevice && _isTargetActive(devId);
      final String? errMsg = isOfflineResult
          ? '目标设备离线，显示缓存配额'
          : (sawTimeout && !sawValidOnline
              ? '配额探测超时，请稍后重试'
              : (!sawValidOnline && !sawAnySucceededResponse ? '配额刷新失败，请稍后重试' : null));

      if (isLatestForDevice || stillCurrent) {
        state = state.copyWith(
          quotaBucketsByDevice: nextByDev != null ? Map<String, List<QuotaBucketItem>>.unmodifiable(nextByDev) : null,
          quotaOfflineByDevice: nextOffline != null ? Map<String, bool>.unmodifiable(nextOffline) : null,
          quotaBuckets: stillCurrent && !isOfflineResult && sawValidOnline ? List<QuotaBucketItem>.unmodifiable(merged) : state.quotaBuckets,
          quotaRefreshing: stillCurrent ? false : state.quotaRefreshing,
          lastProbedAtMs: (stillCurrent && (sawValidOnline || sawAnySucceededResponse)) ? DateTime.now().millisecondsSinceEpoch : state.lastProbedAtMs,
          isStale: stillCurrent ? (sawStale || isOfflineResult) : state.isStale,
          quotaError: stillCurrent ? errMsg : state.quotaError,
          clearQuotaError: stillCurrent && errMsg == null,
        );
      }

      final String nextFallback = (fallbackDeviceId ?? '').trim();
      if (stillCurrent && isOfflineResult && nextFallback.isNotEmpty && nextFallback != devId) {
        await selectQuotaDevice(nextFallback, vendors: fallbackVendors, isOnline: true, forceRefresh: true);
      }
    } on Object {
      if (mounted && gen == _quotaReqGen && _isTargetActive(devId)) {
        state = state.copyWith(quotaRefreshing: false, quotaError: '配额刷新失败，请稍后重试');
      }
    }
  }

  bool _isTargetActive(String devId) {
    final String current = state.selectedQuotaDeviceId.trim();
    return current == devId;
  }

  Future<Map<String, Object?>?> _fetchVendorQuota({
    required String vendor,
    required String targetDeviceId,
    required bool force,
  }) async {
    final String primaryMethod =
        force ? 'acct.quota.probe' : 'acct.quota.get';
    final int primaryLinkId =
        force ? BfRpcIds.acctQuotaProbe : BfRpcIds.acctQuotaGet;
    final Map<String, Object?> params = <String, Object?>{
      if (vendor.isNotEmpty) 'vendor': vendor,
      if (targetDeviceId.isNotEmpty) 'target_device_id': targetDeviceId,
      if (force) 'force': true,
      'timeout_ms': force ? 25000 : 12000,
    };
    try {
      final Map<String, Object?> resp = await _rpc.call(
        primaryMethod,
        params,
        linkId: primaryLinkId,
      );
      if (hasStructuredQuotaOutcome(resp) || !force) {
        return resp;
      }
      return await _rpc.call(
        'acct.quota.get',
        <String, Object?>{
          if (vendor.isNotEmpty) 'vendor': vendor,
          if (targetDeviceId.isNotEmpty) 'target_device_id': targetDeviceId,
          'force': true,
          'timeout_ms': 12000,
        },
        linkId: BfRpcIds.acctQuotaGet,
      );
    } on Object {
      if (!force) {
        return null;
      }
      try {
        return await _rpc.call(
          'acct.quota.get',
          <String, Object?>{
            if (vendor.isNotEmpty) 'vendor': vendor,
            if (targetDeviceId.isNotEmpty) 'target_device_id': targetDeviceId,
            'force': true,
            'timeout_ms': 12000,
          },
          linkId: BfRpcIds.acctQuotaGet,
        );
      } on Object {
        return null;
      }
    }
  }

  static List<QuotaBucketItem> _parseQuotaResponse(Map<String, Object?> resp) {
    final List<QuotaBucketItem> hydrated =
        CoreHydrationMapper.parseQuotaBuckets(resp);
    if (hydrated.isNotEmpty) {
      return hydrated;
    }
    final Object? raw = resp['buckets'];
    if (raw is! List<Object?> || raw.isEmpty) {
      return const <QuotaBucketItem>[];
    }
    final List<QuotaBucketItem> parsed = <QuotaBucketItem>[];
    for (final Object? entry in raw) {
      if (entry is Map<Object?, Object?>) {
        parsed.add(
          QuotaBucketItem(
            vendorId: (entry['vendor_id'] ?? '').toString(),
            vendorLabel: (entry['vendor_label'] ?? '').toString(),
            windowLabel: (entry['window_label'] ?? '5h').toString(),
            usedRatio: ((entry['used_ratio'] as num?)?.toDouble() ?? 0.0)
                .clamp(0.0, 1.0),
            remainingLabel: (entry['remaining_label'] ?? '').toString(),
            resetLabel: (entry['reset_label'] ?? '').toString(),
            groupLabel: normalizeQuotaGroupLabel(
              (entry['group_label'] ?? entry['group'] ?? entry['bucket'] ?? '')
                  .toString(),
            ),
          ),
        );
      }
    }
    return parsed;
  }
}

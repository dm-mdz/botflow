import 'dart:async';

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../diag/client_diag_ring.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'cluster_models.dart';
import 'cluster_primary_policy.dart';
import 'cluster_snapshot_cache.dart';
import 'portable_rpc_error_format.dart';
import 'primary_session_hydrator.dart';

export 'cluster_models.dart';
export 'cluster_primary_policy.dart';
export 'cluster_snapshot_cache.dart';

/// Authoritative cluster & per-Bot device state.
class ClusterState {
  const ClusterState({
    required this.clusterEpoch,
    required this.primaryDeviceId,
    required this.nodes,
    required this.managedByBot,
    required this.auditEntries,
    this.role = '',
    this.localDeviceId = '',
    this.primaryUnreachableBannerVisible = false,
    this.failoverCountdownSeconds = 0,
    this.switchingDeviceId,
    this.pendingHandoverTargetId,
    this.lastSwitchNotice = '',
    this.refreshing = false, this.lastRefreshError, this.lastRefreshedAtMs = 0,
  });

  const ClusterState.empty()
      : clusterEpoch = 0,
        primaryDeviceId = '',
        nodes = const <ClusterNode>[],
        managedByBot = const <int, Set<String>>{},
        auditEntries = const <CrossDeviceAuditEntry>[],
        role = '',
        localDeviceId = '',
        primaryUnreachableBannerVisible = false,
        failoverCountdownSeconds = 0,
        switchingDeviceId = null,
        pendingHandoverTargetId = null,
        lastSwitchNotice = '',
        refreshing = false, lastRefreshError = null, lastRefreshedAtMs = 0;

  final int clusterEpoch;
  final String primaryDeviceId;
  final List<ClusterNode> nodes;
  final Map<int, Set<String>> managedByBot;
  final List<CrossDeviceAuditEntry> auditEntries;
  final String role;
  final String localDeviceId;
  final bool primaryUnreachableBannerVisible;
  final int failoverCountdownSeconds;
  final String? switchingDeviceId;
  final String? pendingHandoverTargetId;
  final String lastSwitchNotice;
  final bool refreshing;
  final String? lastRefreshError;
  final int lastRefreshedAtMs;

  /// True when connected to a follower node while a different device is cluster primary.
  bool get isFollowerAttached {
    final String upperRole = role.trim().toUpperCase();
    return upperRole.isNotEmpty &&
        upperRole != 'PRIMARY' &&
        upperRole != 'STANDALONE' &&
        primaryDeviceId.isNotEmpty &&
        localDeviceId.isNotEmpty &&
        primaryDeviceId != localDeviceId;
  }

  /// Single-authority compute node list (`BF-692`: `can_run_bot == true`).
  List<ClusterNode> get computeNodes =>
      nodes.where((ClusterNode n) => n.canRunBot).toList();

  /// Strictly filters out `role_tier == 1` phone/tablet controllers.
  List<ClusterNode> get computerNodes =>
      nodes.where((ClusterNode n) => n.isComputer).toList();

  List<ClusterNode> get portableNodes =>
      nodes.where((ClusterNode n) => n.isPortableController).toList();

  ClusterNode? nodeById(String deviceId) {
    for (final ClusterNode n in nodes) {
      if (n.deviceId == deviceId) {
        return n;
      }
    }
    return null;
  }

  Set<String> managedDeviceIdsForBot(int botId) {
    return managedByBot[botId] ?? const <String>{};
  }

  ClusterState copyWith({
    int? clusterEpoch,
    String? primaryDeviceId,
    List<ClusterNode>? nodes,
    Map<int, Set<String>>? managedByBot,
    List<CrossDeviceAuditEntry>? auditEntries,
    String? role,
    String? localDeviceId,
    bool? primaryUnreachableBannerVisible,
    int? failoverCountdownSeconds,
    String? switchingDeviceId,
    bool clearSwitchingDeviceId = false,
    String? pendingHandoverTargetId,
    bool clearPendingHandoverTargetId = false,
    String? lastSwitchNotice,
    bool? refreshing, String? lastRefreshError, bool clearLastRefreshError = false, int? lastRefreshedAtMs,
  }) {
    return ClusterState(
      clusterEpoch: clusterEpoch ?? this.clusterEpoch,
      primaryDeviceId: primaryDeviceId ?? this.primaryDeviceId,
      nodes: nodes ?? this.nodes,
      managedByBot: managedByBot ?? this.managedByBot,
      auditEntries: auditEntries ?? this.auditEntries,
      role: role ?? this.role,
      localDeviceId: localDeviceId ?? this.localDeviceId,
      primaryUnreachableBannerVisible: primaryUnreachableBannerVisible ??
          this.primaryUnreachableBannerVisible,
      failoverCountdownSeconds:
          failoverCountdownSeconds ?? this.failoverCountdownSeconds,
      switchingDeviceId: clearSwitchingDeviceId
          ? null
          : (switchingDeviceId ?? this.switchingDeviceId),
      pendingHandoverTargetId: clearPendingHandoverTargetId
          ? null
          : (pendingHandoverTargetId ?? this.pendingHandoverTargetId),
      lastSwitchNotice: lastSwitchNotice ?? this.lastSwitchNotice,
      refreshing: refreshing ?? this.refreshing,
      lastRefreshError: clearLastRefreshError ? null : (lastRefreshError ?? this.lastRefreshError),
      lastRefreshedAtMs: lastRefreshedAtMs ?? this.lastRefreshedAtMs,
    );
  }
}

class ClusterNotifier extends StateNotifier<ClusterState> {
  ClusterNotifier(
    super.initial, {
    required PortableRpcClient rpc,
    ClusterSnapshotCache? snapshotCache,
  })  : _rpc = rpc,
        _snapshotCache = snapshotCache {
    if (_snapshotCache != null && state.nodes.isEmpty) {
      unawaited(hydrateFromSnapshot());
    }
  }

  final PortableRpcClient _rpc;
  final ClusterSnapshotCache? _snapshotCache;
  Timer? _handoverFallbackTimer;

  @override
  void dispose() {
    _handoverFallbackTimer?.cancel();
    _handoverFallbackTimer = null;
    super.dispose();
  }

  /// Hydrates cached `can_run_bot` nodes from `SecureStorageChannel` (`BF-692`)
  /// before first live `6401` frame arrives (never overwrites live nodes).
  Future<void> hydrateFromSnapshot() async {
    final ClusterSnapshotCache? cache = _snapshotCache;
    if (cache == null) return;
    final List<ClusterNode> cached = await cache.loadSnapshot();
    if (!mounted || cached.isEmpty || state.nodes.isNotEmpty || state.lastRefreshedAtMs > 0) {
      return;
    }
    state = state.copyWith(nodes: cached);
  }

  Future<void> clearCachedSnapshot() async {
    await _snapshotCache?.clearSnapshot();
  }

  void replaceState(ClusterState next) {
    state = next;
    if (next.computeNodes.isNotEmpty) {
      unawaited(_snapshotCache?.saveSnapshot(next.nodes));
    }
  }

  /// Refreshes authoritative cluster status (`6404`) + node topology (`6401`, `BF-672`: never wipes nodes on error).
  Future<void> refreshCluster() async {
    state = state.copyWith(refreshing: true, clearLastRefreshError: true);
    try {
      final (Map<String, Object?> statusResp, Map<String, Object?> nodesResp) = await (
        _rpc.call('dev.cluster.status', const <String, Object?>{}, linkId: BfRpcIds.devClusterStatus),
        _rpc.call('dev.node.list', const <String, Object?>{}, linkId: BfRpcIds.devNodeList),
      ).wait;
      final bool statusOk = statusResp['ok'] != false;
      final String primaryDevId = statusOk
          ? (statusResp['primary_device_id'] ?? statusResp['local_device_id'] ?? state.primaryDeviceId).toString().trim()
          : state.primaryDeviceId;
      final String localDevId = statusOk ? (statusResp['local_device_id'] ?? state.localDeviceId).toString().trim() : state.localDeviceId;
      final String role = statusOk ? (statusResp['role'] ?? state.role).toString().trim() : state.role;
      final int epoch = statusOk ? CoreHydrationMapper.readInt(statusResp['cluster_epoch'], fallback: state.clusterEpoch) : state.clusterEpoch;
      final bool nodesOk = nodesResp['ok'] == true && (nodesResp['nodes'] is List || nodesResp['items'] is List);
      final List<ClusterNode> nextNodes = nodesOk
          ? CoreHydrationMapper.parseClusterNodes(nodesResp, primaryDeviceId: primaryDevId)
          : state.nodes;
      final bool pendingSettled = state.pendingHandoverTargetId != null && state.pendingHandoverTargetId == primaryDevId;
      if (pendingSettled) {
        _handoverFallbackTimer?.cancel();
        _handoverFallbackTimer = null;
      }
      state = state.copyWith(
        clusterEpoch: epoch, primaryDeviceId: primaryDevId, role: role, localDeviceId: localDevId,
        nodes: nextNodes, refreshing: false,
        lastRefreshedAtMs: nodesOk ? DateTime.now().millisecondsSinceEpoch : state.lastRefreshedAtMs,
        lastRefreshError: nodesOk ? null : '设备列表刷新失败，已保留上次结果',
        clearLastRefreshError: nodesOk, clearPendingHandoverTargetId: pendingSettled,
        lastSwitchNotice: pendingSettled ? '主设备切换完成' : state.lastSwitchNotice,
      );
      if (nodesOk && nextNodes.any((ClusterNode n) => n.canRunBot)) {
        unawaited(_snapshotCache?.saveSnapshot(nextNodes));
      }
    } on Object {
      state = state.copyWith(refreshing: false, lastRefreshError: '设备列表刷新失败，请检查网络连接');
    }
  }

  /// Switches cluster primary via `6407 dev.primary.handover` (online graceful)
  /// or `6406 dev.primary.promote({force: true})` (offline emergency takeover).
  /// Never optimistically flips `primaryDeviceId` during `freezing`/`pending`.
  Future<PrimarySwitchResult> switchPrimaryDevice({
    required String targetDeviceId,
    required bool force,
  }) async {
    if (state.switchingDeviceId != null) {
      return const PrimarySwitchResult(
        ok: false,
        message: '正在切换主设备，请稍候',
      );
    }
    final String mode = force ? 'force_6406' : 'handover_6407';
    state = state.copyWith(switchingDeviceId: targetDeviceId);
    Map<String, Object?> resp;
    try {
      resp = force
          ? await _rpc.call(
              'dev.primary.promote',
              <String, Object?>{
                'target_device_id': targetDeviceId,
                'force': true,
              },
              linkId: BfRpcIds.devPrimaryPromote,
            )
          : await _rpc.call(
              'dev.primary.handover',
              <String, Object?>{
                'target_device_id': targetDeviceId,
                'wait_idle': true,
              },
              linkId: BfRpcIds.devPrimaryHandover,
            );
    } on Object catch (err) {
      final ({int code, String errorName, String message}) parsed =
          extractPortableRpcError(err);
      clientDiagRing.record(
        DiagMod.cliWs,
        3,
        'PRIMARY_SWITCH_FAIL',
        fields: <String, Object?>{
          'to_dev': targetDeviceId,
          'mode': mode,
          'rc': parsed.code != 0 ? parsed.code : -1,
          'err_name': parsed.errorName.isNotEmpty ? parsed.errorName : 'RPC_ERR',
          'reason': 'rpc_throw',
        },
      );
      state = state.copyWith(clearSwitchingDeviceId: true);
      return PrimarySwitchResult(
        ok: false,
        errorCode: parsed.code,
        errorName: parsed.errorName,
        message: mapPrimarySwitchErrorMessage(
          parsed.code,
          parsed.errorName,
          rawMessage: parsed.message,
        ),
      );
    }

    if (resp['ok'] == true) {
      final String respState = (resp['state'] ?? '').toString().trim().toLowerCase();
      final int epoch = CoreHydrationMapper.readInt(
        resp['cluster_epoch'],
        fallback: state.clusterEpoch,
      );
      clientDiagRing.record(
        DiagMod.cliWs,
        6,
        'PRIMARY_SWITCH',
        fields: <String, Object?>{
          'to_dev': targetDeviceId,
          'mode': mode,
          'state': respState.isNotEmpty
              ? respState
              : (force ? 'committed' : 'pending'),
          'seq': epoch,
        },
      );
      if (!force && (respState == 'freezing' || respState == 'pending')) {
        _handoverFallbackTimer?.cancel();
        _handoverFallbackTimer = Timer(
          const Duration(seconds: 12),
          () => unawaited(refreshCluster()),
        );
        state = state.copyWith(
          clearSwitchingDeviceId: true,
          pendingHandoverTargetId: targetDeviceId,
          lastSwitchNotice: '已发起平滑切主，等待数据冲刷完成…',
        );
        return PrimarySwitchResult(
          ok: true,
          pending: true,
          newEpoch: epoch,
          message: '已发起平滑切主，等待数据冲刷完成…',
        );
      }
      _handoverFallbackTimer?.cancel();
      _handoverFallbackTimer = null;
      state = state.copyWith(
        clearSwitchingDeviceId: true,
        clearPendingHandoverTargetId: true,
        lastSwitchNotice: '主设备切换完成',
      );
      await refreshCluster();
      return PrimarySwitchResult(
        ok: true,
        pending: false,
        newEpoch: epoch,
        message: '主设备切换完成',
      );
    }

    final ({int code, String errorName, String message}) err =
        extractPortableRpcError(resp);
    clientDiagRing.record(
      DiagMod.cliWs,
      3,
      'PRIMARY_SWITCH_FAIL',
      fields: <String, Object?>{
        'to_dev': targetDeviceId,
        'mode': mode,
        'rc': err.code,
        'err_name': err.errorName,
        'reason': err.errorName.isNotEmpty ? err.errorName : 'rpc_rejected',
      },
    );
    state = state.copyWith(clearSwitchingDeviceId: true);

    if (err.code == BfErrors.bfClusterEDeviceOffline ||
        err.errorName == 'BF_CLUSTER_E_DEVICE_OFFLINE') {
      await refreshCluster();
      final ClusterNode? targetNode = state.nodeById(targetDeviceId);
      final bool targetPeerOffline =
          err.message.toLowerCase().contains('target_peer_offline') ||
              targetNode == null ||
              !targetNode.online;
      if (!force && !targetPeerOffline && !isCurrentPrimaryNodeOnline(state)) {
        return PrimarySwitchResult(
          ok: false,
          canEscalateForce: true,
          errorCode: err.code,
          errorName: err.errorName,
          message: '当前主设备已离线，可切换为强制接管',
        );
      }
      return PrimarySwitchResult(
        ok: false,
        errorCode: err.code,
        errorName: err.errorName,
        message: targetPeerOffline
            ? '目标电脑已离线，无法设为主设备'
            : mapPrimarySwitchErrorMessage(
                err.code,
                err.errorName,
                rawMessage: err.message,
              ),
      );
    }

    if (err.code == BfErrors.bfClusterEStaleEpoch ||
        err.errorName == 'BF_CLUSTER_E_STALE_EPOCH') {
      await refreshCluster();
    }
    return PrimarySwitchResult(
      ok: false,
      errorCode: err.code,
      errorName: err.errorName,
      message: mapPrimarySwitchErrorMessage(
        err.code,
        err.errorName,
        rawMessage: err.message,
      ),
    );
  }

  /// Handles Topic 13 `cluster_role_changed` (or structural `{role, primary, cluster_epoch}`).
  Future<void> onClusterRoleChangedPush() async {
    _handoverFallbackTimer?.cancel();
    _handoverFallbackTimer = null;
    state = state.copyWith(
      clearSwitchingDeviceId: true,
      clearPendingHandoverTargetId: true,
    );
    await refreshCluster();
  }

  /// Handles Topic 13 `handover_rollback` (or structural `{target_device_id, reason}`).
  Future<String> onHandoverRollbackPush({
    String targetDeviceId = '',
    String reason = '',
  }) async {
    _handoverFallbackTimer?.cancel();
    _handoverFallbackTimer = null;
    clientDiagRing.record(
      DiagMod.cliWs,
      3,
      'PRIMARY_SWITCH_FAIL',
      fields: <String, Object?>{
        if (targetDeviceId.isNotEmpty) 'to_dev': targetDeviceId,
        'mode': 'handover_6407',
        'reason': reason.isNotEmpty ? reason : 'handover_rollback',
      },
    );
    const String notice = '平滑切主超时已自动回滚，主设备保持不变';
    state = state.copyWith(
      clearSwitchingDeviceId: true,
      clearPendingHandoverTargetId: true,
      lastSwitchNotice: notice,
    );
    await refreshCluster();
    return notice;
  }

  /// Validates rules and calls real `bot.exec_device.switch(6427)` RPC.
  /// Optional [botUid] is forwarded for secondary-to-primary cross-device addressing.
  Future<ExecSwitchResult> switchBotExecDevice({
    required int botId,
    String? botUid,
    required String vendorId,
    required String targetDeviceId,
    required int expectedBindEpoch,
    required int currentBindEpoch,
    required bool botIsBusy,
    ExecSwitchMode mode = ExecSwitchMode.reject,
  }) async {
    if (expectedBindEpoch != currentBindEpoch) {
      return ExecSwitchResult(
        ok: false,
        errorCode: BfErrors.bfClusterEStaleEpoch,
        message: mapClusterErrorMessage(
          BfErrors.bfClusterEStaleEpoch,
          vendorId,
        ),
      );
    }

    final ClusterNode? target = state.nodeById(targetDeviceId);
    if (target == null || target.isPortableController) {
      return ExecSwitchResult(
        ok: false,
        errorCode: -1,
        message: mapClusterErrorMessage(-1, vendorId),
      );
    }

    if (!target.online) {
      return ExecSwitchResult(
        ok: false,
        errorCode: BfErrors.bfClusterEDeviceOffline,
        message: mapClusterErrorMessage(
          BfErrors.bfClusterEDeviceOffline,
          vendorId,
        ),
      );
    }

    if (!target.hasHarnessEnabled(vendorId)) {
      return ExecSwitchResult(
        ok: false,
        errorCode: BfErrors.bfClusterEHarnessNotEnabled,
        message: mapClusterErrorMessage(
          BfErrors.bfClusterEHarnessNotEnabled,
          vendorId,
        ),
      );
    }

    if (botIsBusy && mode == ExecSwitchMode.reject) {
      return ExecSwitchResult(
        ok: false,
        errorCode: BfErrors.bfClusterEBotBusy,
        message: mapClusterErrorMessage(
          BfErrors.bfClusterEBotBusy,
          vendorId,
        ),
      );
    }

    final String trimmedUid = (botUid ?? '').trim();
    final Map<String, Object?> resp = await _rpc.call(
      'bot.exec_device.switch',
      <String, Object?>{
        'bot_id': botId,
        if (trimmedUid.isNotEmpty) 'bot_uid': trimmedUid,
        'target_device_id': targetDeviceId,
        'expected_bind_epoch': expectedBindEpoch,
        'mode': mode.wireValue,
      },
      linkId: BfRpcIds.botExecDeviceSwitch,
    );

    if (resp['ok'] != true) {
      final int errCode = (resp['error_code'] as int?) ?? -1;
      return ExecSwitchResult(
        ok: false,
        errorCode: errCode,
        message: mapClusterErrorMessage(errCode, vendorId),
      );
    }

    final Object? rawEpoch = resp['bind_epoch'];
    final int nextEpoch =
        (rawEpoch is int && rawEpoch > 0) ? rawEpoch : (currentBindEpoch + 1);

    final Map<int, Set<String>> nextManaged =
        Map<int, Set<String>>.from(state.managedByBot);
    final Set<String> botSet =
        Set<String>.from(nextManaged[botId] ?? const <String>{})
          ..add(targetDeviceId);
    nextManaged[botId] = botSet;

    state = state.copyWith(managedByBot: nextManaged);
    return ExecSwitchResult(
      ok: true,
      errorCode: 0,
      message: '已切换主运行设备至 ${target.displayName}',
      newBindEpoch: nextEpoch,
    );
  }

  /// Calls real `bot.managed_devices.set(6429)` RPC for BOTH Category A & B computers,
  /// strictly blocking phone/tablet controllers. Optional [botUid] is forwarded when provided.
  Future<bool> setManagedDevice({
    required int botId,
    String? botUid,
    required String targetDeviceId,
    required bool enabled,
    int scopeMask = 0x07,
  }) async {
    final ClusterNode? target = state.nodeById(targetDeviceId);
    if (target == null || target.isPortableController) {
      return false;
    }

    final String trimmedUid = (botUid ?? '').trim();
    final Map<String, Object?> resp = await _rpc.call(
      'bot.managed_devices.set',
      <String, Object?>{
        'bot_id': botId,
        if (trimmedUid.isNotEmpty) 'bot_uid': trimmedUid,
        'items': <Map<String, Object?>>[
          <String, Object?>{
            'target_device_id': targetDeviceId,
            'scope_mask': scopeMask,
            'enabled': enabled,
          },
        ],
      },
      linkId: BfRpcIds.botManagedDevicesSet,
    );
    if (resp['ok'] != true) {
      return false;
    }

    final Map<int, Set<String>> nextManaged =
        Map<int, Set<String>>.from(state.managedByBot);
    final Set<String> botSet =
        Set<String>.from(nextManaged[botId] ?? const <String>{});
    if (enabled) {
      botSet.add(targetDeviceId);
    } else {
      botSet.remove(targetDeviceId);
    }
    nextManaged[botId] = botSet;
    state = state.copyWith(managedByBot: nextManaged);
    return true;
  }

  void setPrimaryUnreachableBanner({
    required bool visible,
    required int countdownSeconds,
  }) {
    state = state.copyWith(
      primaryUnreachableBannerVisible: visible,
      failoverCountdownSeconds: countdownSeconds,
    );
  }
}

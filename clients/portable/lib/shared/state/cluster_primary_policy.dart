import 'cluster_state.dart';

/// Result of attempting manual cluster primary switch (`6407` / `6406`).
class PrimarySwitchResult {
  const PrimarySwitchResult({
    required this.ok,
    required this.message,
    this.pending = false,
    this.canEscalateForce = false,
    this.errorCode = 0,
    this.errorName = '',
    this.newEpoch,
  });

  final bool ok;
  final String message;
  final bool pending;
  final bool canEscalateForce;
  final int errorCode;
  final String errorName;
  final int? newEpoch;
}

/// Classification of C11 Topic 13 (`BF_CLUSTER_TOPIC_DEV`) payloads (`BF-661` / `BF-662`).
class TopicDevPushClassification {
  const TopicDevPushClassification({
    this.isSyncApplied = false,
    this.isClusterRoleChanged = false,
    this.isHandoverRollback = false,
    this.isTopologyEvent = false,
    this.isSignedFailoverNotice = false,
  });

  final bool isSyncApplied;
  final bool isClusterRoleChanged;
  final bool isHandoverRollback;
  final bool isTopologyEvent;
  final bool isSignedFailoverNotice;
}

final RegExp _kMobileOsLabelRe =
    RegExp(r'^(ios|ipados|android)$', caseSensitive: false);

/// Authoritative eligibility predicate (`BF-661` §1.1 + S3 P2-2):
/// true iff [node] is an online non-primary desktop compute computer (never phone/tablet/control_only).
bool canSetNodeAsPrimary(ClusterNode node, ClusterState status) {
  if (!node.isComputer) {
    return false;
  }
  if (node.botCap.trim().toLowerCase() == 'control_only') {
    return false;
  }
  if (_kMobileOsLabelRe.hasMatch(node.osLabel.trim())) {
    return false;
  }
  if (!node.online) {
    return false;
  }
  if (node.isPrimary ||
      (status.primaryDeviceId.isNotEmpty &&
          node.deviceId == status.primaryDeviceId)) {
    return false;
  }
  return true;
}

/// Determines whether the current cluster primary is online (`6407` handover vs `6406` force promote).
bool isCurrentPrimaryNodeOnline(ClusterState status) {
  if (status.primaryUnreachableBannerVisible) {
    return false;
  }
  ClusterNode? primaryNode;
  for (final ClusterNode n in status.nodes) {
    if (n.isPrimary ||
        (status.primaryDeviceId.isNotEmpty &&
            n.deviceId == status.primaryDeviceId)) {
      primaryNode = n;
      break;
    }
  }
  if (primaryNode != null) {
    return primaryNode.online;
  }
  final String upperRole = status.role.trim().toUpperCase();
  return upperRole == 'PRIMARY' || upperRole == 'STANDALONE';
}

/// Dual-track Topic 13 classifier matching BOTH explicit `event`/`action` AND
/// C11 event-less structural shapes (`{role, primary, cluster_epoch}`, `{target_device_id, reason}`).
TopicDevPushClassification classifyTopicDevClusterPush(
  Map<String, Object?> payload,
) {
  final String ev = (payload['event'] ?? payload['action'] ?? '')
      .toString()
      .trim()
      .toLowerCase();
  final bool isSync = ev == 'sync_applied';
  final bool isRoleChanged = ev == 'cluster_role_changed' ||
      (payload['role'] is String &&
          payload['primary'] is String &&
          payload.containsKey('cluster_epoch'));
  final bool isRollback = ev == 'handover_rollback' ||
      (payload['reason'] is String &&
          payload['target_device_id'] is String &&
          payload['role'] == null);
  final bool isTopology = ev == 'dev.node.updated' ||
      ev == 'dev.node.removed' ||
      ev == 'node_online' ||
      ev == 'node_offline' ||
      ev == 'node_changed' ||
      (payload['device_id'] is String && payload.containsKey('online'));
  final bool isSigned = payload['sig_ed25519'] is String &&
      (payload['sig_ed25519'] as String).trim().isNotEmpty &&
      payload['endpoints'] is List;
  return TopicDevPushClassification(
    isSyncApplied: isSync,
    isClusterRoleChanged: isRoleChanged,
    isHandoverRollback: isRollback,
    isTopologyEvent: isTopology,
    isSignedFailoverNotice: isSigned,
  );
}

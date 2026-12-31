import 'dart:convert';
import 'dart:math' as math;
import 'dart:typed_data';

import 'package:crypto/crypto.dart';

import '../../plat/secure_storage_channel.dart';
import 'gen/rpc.gen.dart';
import 'gen/wire.gen.dart';
import 'primary_connector_types.dart';

/// Standard exponential reconnect backoff steps (`5s -> 10s -> 20s -> 40s -> 60s`).
const List<int> kPrimaryBackoffStepsMs = <int>[5000, 10000, 20000, 40000, 60000];

/// Wire link ID for `5937 chat.msg.promote` (`BF-675`, matches BE Slice A `212452fd`
/// generated `BfRpcIds.chatMsgPromote`, keeping zero manual edits to `proto/gen/rpc.gen.dart`).
const int kChatMsgPromoteLinkId = 5937;

/// Canonical RPC method-name to linkId routing table for [PrimaryConnector].
const Map<String, int> kPrimaryMethodToLinkId = <String, int>{
  'dm.hello': BfRpcIds.dmHello,
  'dm.ping': BfRpcIds.dmPing,
  'dm.stat': BfRpcIds.dmStat,
  'sec.todo.list': BfRpcIds.secTodoList,
  'sec.todo.answer': BfRpcIds.secTodoAnswer,
  'sec.vault.list': BfRpcIds.secVaultList,
  'sec.vault.submit': BfRpcIds.secVaultSubmit,
  'sec.vault.upsert': BfRpcIds.secVaultUpsert,
  'sec.vault.delete': BfRpcIds.secVaultDelete,
  'acct.asset.list': BfRpcIds.acctAssetList,
  'acct.asset.upsert': BfRpcIds.acctAssetUpsert,
  'acct.usage.query': BfRpcIds.acctUsageQuery,
  'acct.budget.get': BfRpcIds.acctBudgetGet,
  'acct.quota.get': BfRpcIds.acctQuotaGet,
  'acct.quota.probe': BfRpcIds.acctQuotaProbe,
  'agent.vendor.list': BfRpcIds.agentVendorList,
  'agent.turn.cancel': BfRpcIds.agentTurnCancel,
  'tool.file.preview_token': BfRpcIds.toolFilePreviewToken,
  'tool.file.attach.add': BfRpcIds.toolFileAttachAdd,
  'tool.file.attach.list': BfRpcIds.toolFileAttachList,
  'tool.attachment.save': BfRpcIds.toolAttachmentSave,
  'tool.attachment.policy_set': BfRpcIds.toolAttachmentPolicySet,
  'tool.attachment.policy_get': BfRpcIds.toolAttachmentPolicyGet,
  'tool.attachment.cleanup': BfRpcIds.toolAttachmentCleanup,
  'chat.proj.list': BfRpcIds.chatProjList,
  'chat.proj.create': BfRpcIds.chatProjCreate,
  'chat.proj.update': BfRpcIds.chatProjUpdate,
  'chat.proj.archive': BfRpcIds.chatProjArchive,
  'chat.bot.list': BfRpcIds.chatBotList,
  'chat.bot.create': BfRpcIds.chatBotCreate,
  'chat.bot.update': BfRpcIds.chatBotUpdate,
  'chat.bot.delete': BfRpcIds.chatBotDelete,
  'chat.group.list': BfRpcIds.chatGroupList,
  'chat.group.upsert': BfRpcIds.chatGroupUpsert,
  'chat.group.delete': BfRpcIds.chatGroupDelete,
  'chat.conv.list': BfRpcIds.chatConvList,
  'chat.conv.create': BfRpcIds.chatConvCreate,
  'chat.conv.update': BfRpcIds.chatConvUpdate,
  'chat.conv.dissolve': BfRpcIds.chatConvDissolve,
  'chat.msg.send': BfRpcIds.chatMsgSend,
  'chat.msg.history': BfRpcIds.chatMsgHistory,
  'chat.msg.search': BfRpcIds.chatMsgSearch,
  'chat.msg.continue': BfRpcIds.chatMsgContinue,
  'chat.snapshot': BfRpcIds.chatSnapshot,
  'chat.mem.get': BfRpcIds.chatMemGet,
  'chat.mem.set': BfRpcIds.chatMemSet,
  'chat.msg.withdraw': BfRpcIds.chatMsgWithdraw,
  'chat.msg.promote': kChatMsgPromoteLinkId,
  'chat.slash.list': BfRpcIds.chatSlashList,
  'chat.slash.exec': BfRpcIds.chatSlashExec,
  'chat.bot.retired.list': BfRpcIds.chatBotRetiredList,
  'chat.bot.worker.spawn': BfRpcIds.chatBotWorkerSpawn,
  'chat.bot.worker.retire': BfRpcIds.chatBotWorkerRetire,
  'chat.bot.worker.wake': BfRpcIds.chatBotWorkerWake,
  'task.list': BfRpcIds.taskList,
  'task.create': BfRpcIds.taskCreate,
  'task.submit': BfRpcIds.taskSubmit,
  'task.accept': BfRpcIds.taskAccept,
  'task.reject': BfRpcIds.taskReject,
  'task.pause': BfRpcIds.taskPause,
  'task.resume': BfRpcIds.taskResume,
  'task.update': BfRpcIds.taskUpdate,
  'task.decision.list': BfRpcIds.taskDecisionList,
  'task.decision.answer': BfRpcIds.taskDecisionAnswer,
  'task.schedule.list': BfRpcIds.taskScheduleList,
  'task.schedule.upsert': BfRpcIds.taskScheduleUpsert,
  'task.schedule.delete': BfRpcIds.taskScheduleDelete,
  'dev.node.list': BfRpcIds.devNodeList,
  'dev.cluster.status': BfRpcIds.devClusterStatus,
  'dev.cluster.enroll': BfRpcIds.devClusterEnroll,
  'dev.account.avatar_set': BfRpcIds.devAccountAvatarSet,
  'dev.turn.cancel': BfRpcIds.devTurnCancel,
  'dev.turn.steer': BfRpcIds.devTurnSteer,
  'bot.exec_device.switch': BfRpcIds.botExecDeviceSwitch,
  'bot.managed_devices.list': BfRpcIds.botManagedDevicesList,
  'bot.managed_devices.set': BfRpcIds.botManagedDevicesSet,
  'catalog.list': BfRpcIds.catalogList,
};

/// Resolves canonical RPC linkId from method name; throws [ArgumentError] on unknown method.
int resolvePrimaryRpcLinkId(String method) =>
    kPrimaryMethodToLinkId[method] ?? (throw ArgumentError('Unknown RPC method: $method'));

/// Returns true only on explicit server replay-gap control payloads (`BF-648`).
bool isExplicitReplayGapPayload(Map<String, Object?> payload) {
  if (payload['replay_gap'] == true) return true;
  final String event = (payload['event'] ?? payload['kind'] ?? '').toString().trim().toLowerCase();
  return event == 'replay_gap' || event == 'push_replay_gap';
}

/// Builds the portable handshake registration payload (`role_tier = 1`).
Map<String, Object?> buildPortableRegisterPayload({
  required bool isTablet,
  required String clientOs,
}) => <String, Object?>{
  'device_form_factor': (isTablet ? DeviceFormFactor.tablet : DeviceFormFactor.phone).wireValue,
  'role_tier': RoleTier.portableCtrl,
  'client_os': clientOs,
  'proto_ver': wireCurrentProtoVer,
};

/// Verifies SPKI SHA-256 fingerprint pinning in constant-time-style loop.
bool verifyPrimarySpkiFingerprint(String expected, String actual) {
  final String normExpected = expected.trim().toLowerCase().replaceAll(':', '');
  final String normActual = actual.trim().toLowerCase().replaceAll(':', '');
  if (normExpected.isEmpty || normExpected.length != normActual.length) return false;
  int diff = 0;
  for (int i = 0; i < normExpected.length; i += 1) {
    diff |= normExpected.codeUnitAt(i) ^ normActual.codeUnitAt(i);
  }
  return diff == 0;
}

/// Computes reconnect probe backoff (`5s..60s` with `+/-10%` jitter).
int computePrimaryReconnectDelayMs(
  int attemptIndex, {
  required math.Random random,
  double? jitterFactor,
}) {
  final int idx = attemptIndex.clamp(0, kPrimaryBackoffStepsMs.length - 1);
  final double factor = (jitterFactor ?? ((random.nextDouble() * 2.0) - 1.0)).clamp(-1.0, 1.0);
  return (kPrimaryBackoffStepsMs[idx] * (1.0 + 0.10 * factor)).round();
}

/// Derives a temporary pairing digest from account + passphrase and zeroes secret bytes.
String derivePrimaryPairingGroupKeyHex({
  required String accountName,
  required Uint8List passphraseBytes,
}) {
  final Uint8List accountBytes = Uint8List.fromList(utf8.encode(accountName));
  final Uint8List combined = Uint8List(accountBytes.length + 1 + passphraseBytes.length);
  try {
    combined.setRange(0, accountBytes.length, accountBytes);
    combined[accountBytes.length] = 0x3A; // ':'
    combined.setRange(accountBytes.length + 1, combined.length, passphraseBytes);
    return sha256.convert(combined).toString();
  } finally {
    zeroizeBytes(passphraseBytes);
    zeroizeBytes(combined);
  }
}

/// Computes unreachable duration, failover countdown, and 30s banner state.
({int unreachableSeconds, int failoverCountdownSeconds, bool showUnreachableBanner})
    computePrimaryUnreachableMetrics({
  required DateTime since,
  required DateTime now,
  required int bannerThresholdSeconds,
  required int failoverTimeoutSeconds,
}) {
  final int elapsed = now.difference(since).inSeconds;
  final int clampedElapsed = elapsed < 0 ? 0 : elapsed;
  return (
    unreachableSeconds: clampedElapsed,
    failoverCountdownSeconds:
        math.max(0, failoverTimeoutSeconds - clampedElapsed),
    showUnreachableBanner: clampedElapsed >= bannerThresholdSeconds,
  );
}

/// Validates failover notice epoch, anti-replay clock window, Ed25519 signature, and endpoints.
({FailoverResult? rejected, String? securityAlert}) validateFailoverNoticeGuard({
  required FailoverNotice notice,
  required int localEpoch,
  required int nowMs,
  required int maxClockSkewMs,
  required Uint8List trustedGroupPublicKey,
  required Ed25519Verifier ed25519Verifier,
}) {
  if (notice.newEpoch <= localEpoch) {
    return (rejected: FailoverResult.ignoredStaleEpoch, securityAlert: null);
  }
  if (notice.tsMs <= 0 || (nowMs - notice.tsMs).abs() > maxClockSkewMs) {
    return (
      rejected: FailoverResult.rejectedTimestampOutOfWindow,
      securityAlert: '切主通知时间戳越界（ts=${notice.tsMs}），防重放已拒绝',
    );
  }
  final Uint8List message =
      Uint8List.fromList(utf8.encode(notice.canonicalSignPayload()));
  final bool validSig = ed25519Verifier(
    publicKey: trustedGroupPublicKey,
    message: message,
    signatureHex: notice.sigEd25519,
  );
  if (!validSig) {
    return (
      rejected: FailoverResult.rejectedInvalidSignature,
      securityAlert:
          '收到伪造切主通知（epoch=${notice.newEpoch}），Ed25519 验签失败已拒绝',
    );
  }
  if (notice.endpoints.isEmpty) {
    return (rejected: FailoverResult.rejectedNoEndpoint, securityAlert: null);
  }
  return (rejected: null, securityAlert: null);
}

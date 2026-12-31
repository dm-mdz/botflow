import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import '../proto/primary_connector_helpers.dart';
import 'chat_models.dart';
import 'chat_ordered_pipe.dart';
import 'chat_push_helpers.dart';
import 'chat_queue_helpers.dart';
import 'chat_telemetry_helpers.dart';
import 'chat_visibility_gate.dart';
import 'portable_rpc_error_format.dart';

/// Fetches three-layer slash commands via `chat.slash.list(5923)`.
Future<List<SlashCommandItem>?> fetchChatSlashCommands(
  PortableRpcClient? rpc, {
  required int botId,
}) async {
  if (rpc == null) return null;
  final Map<String, Object?> resp = await rpc.call(
    'chat.slash.list', <String, Object?>{'bot_id': botId}, linkId: BfRpcIds.chatSlashList,
  );
  if (resp['ok'] == false || resp.containsKey('error_code')) return null;
  final List<SlashCommandItem> items = parseSlashCommandsResponse(resp);
  return items.isNotEmpty ? items : null;
}

/// Loads paginated message history via `chat.msg.history(5911)`, merging into
/// post-`await` latest state when [getLatestState] is supplied (`BF-706 P1-2`).
Future<({ChatState state, bool hasMore})?> fetchAndMergeChatHistory(
  PortableRpcClient? rpc,
  ChatState current, {
  ChatState Function()? getLatestState,
  required int convId,
  int beforeSeq = 0,
  int limit = 50,
  String botDisplayName = 'Bot',
}) async {
  if (rpc == null) return null;
  final Map<String, Object?> resp = await rpc.call(
    'chat.msg.history',
    <String, Object?>{'conv_id': convId, 'before_seq': beforeSeq, 'limit': limit},
    linkId: BfRpcIds.chatMsgHistory,
  );
  if (resp['ok'] == false) return null;
  final ChatState base = getLatestState != null ? getLatestState() : current;
  return reduceApplyHistoryResponseToChatState(
    base, convId: convId, beforeSeq: beforeSeq, botDisplayName: botDisplayName, resp: resp,
  );
}

/// Searches historical messages via `chat.msg.search(5912)`.
Future<List<ChatSearchHit>> fetchChatSearchHits(
  PortableRpcClient? rpc, {
  required int projId,
  required int convId,
  required String query,
  int limit = 20,
  int offset = 0,
}) async {
  if (rpc == null) return const <ChatSearchHit>[];
  final Map<String, Object?> resp = await rpc.call(
    'chat.msg.search',
    <String, Object?>{'proj_id': projId, 'conv_id': convId, 'query': query, 'limit': limit, 'offset': offset},
    linkId: BfRpcIds.chatMsgSearch,
  );
  return parseSearchHitsResponse(resp, convId);
}

/// Executes a three-layer slash command via `chat.slash.exec(5926)`.
Future<({ChatState nextState, String message})?> executeChatSlashCommandRpc(
  PortableRpcClient? rpc,
  ChatState current, {
  int projId = 0,
  required int convId,
  required int botId,
  required String rawCommand,
}) async {
  if (rpc == null) return null;
  final String trimmed = rawCommand.trim();
  if (!trimmed.startsWith('/')) return null;
  final List<String> parts = trimmed.split(RegExp(r'\s+'));
  final String cmdName = parts.first;
  final String args = parts.length > 1 ? trimmed.substring(cmdName.length).trim() : '';
  final Map<String, Object?> resp = await rpc.call(
    'chat.slash.exec',
    <String, Object?>{if (projId > 0) 'proj_id': projId, 'conv_id': convId, 'bot_id': botId, 'cmd': cmdName, 'args': args},
    linkId: BfRpcIds.chatSlashExec,
  );
  if (resp['ok'] == false) return null;
  return (
    nextState: reduceSlashResetResponse(current, convId, cmdName, resp),
    message: (resp['message'] as String?) ?? '已执行命令 $cmdName',
  );
}

/// Executes `chat.msg.send(5910)` and reconciles or rolls back optimistic send state.
Future<({ChatState nextState, bool accepted})> executeChatSubmitDraftRpc({
  required PortableRpcClient rpc,
  required ChatState optimisticState,
  required Map<String, Object?> params,
  required int convId,
  required String clientMsgId,
  required String senderName,
  required String text,
  required List<ChatAttachmentRef> pendingAtts,
  required ChatMessage? replyTarget,
  required int? replyToMsgId,
  required int nowMs,
  void Function()? onPrimaryUnreachable,
}) async {
  late final Map<String, Object?> resp;
  try {
    resp = await rpc.call('chat.msg.send', params, linkId: BfRpcIds.chatMsgSend);
  } on Object catch (err) {
    if (isPortablePrimaryUnreachableError(err)) onPrimaryUnreachable?.call();
    return (
      nextState: reduceRollbackOptimisticSend(
        optimisticState, convId: convId, clientMsgId: clientMsgId, nowMs: nowMs,
        errorText: formatPortableRpcSendError(err),
      ),
      accepted: false,
    );
  }
  if (resp['ok'] == false || resp.containsKey('error_code')) {
    if (isPortablePrimaryUnreachableError(resp, isFollower: true)) onPrimaryUnreachable?.call();
    return (
      nextState: reduceRollbackOptimisticSend(
        optimisticState, convId: convId, clientMsgId: clientMsgId, nowMs: nowMs,
        errorText: formatPortableRpcSendError(resp),
      ),
      accepted: false,
    );
  }
  final ({ChatState state, bool accepted}) reconciled = reduceSubmitDraftResponse(
    optimisticState, convId: convId, clientMsgId: clientMsgId, senderName: senderName,
    text: text, pendingAtts: pendingAtts, replyTarget: replyTarget,
    replyToMsgId: replyToMsgId, nowMs: nowMs, resp: resp,
  );
  if (reconciled.accepted) {
    final int respTurnId = (resp['turn_id'] as num?)?.toInt() ?? 0;
    final ChatState next = reduceAdvanceStreamAfterSendAck(
      reconciled.state, convId: convId, clientMsgId: clientMsgId, respTurnId: respTurnId, nowMs: nowMs,
    );
    final Map<int, List<ChatAttachmentRef>> nextAtts = Map<int, List<ChatAttachmentRef>>.from(next.pendingAttachmentsByConv)..remove(convId);
    final Map<int, ChatMessage> nextReply = Map<int, ChatMessage>.from(next.replyTargetByConv)..remove(convId);
    return (
      nextState: next.copyWith(pendingAttachmentsByConv: nextAtts, replyTargetByConv: nextReply, clearSendError: true),
      accepted: true,
    );
  }
  return (
    nextState: reduceRollbackOptimisticSend(
      optimisticState, convId: convId, clientMsgId: clientMsgId, nowMs: nowMs,
      errorText: '主设备未确认发送结果，已保留草稿',
    ),
    accepted: false,
  );
}

/// Continues an aborted/crashed assistant turn via `5913 chat.msg.continue`.
Future<bool> continueChatInterruptedTurnRpc(
  PortableRpcClient? rpc, {
  required int convId,
  String convUid = '',
  required int botId,
  String botUid = '',
  required String targetTurnUid,
}) async {
  if (rpc == null) return false;
  final String cUid = convUid.trim(), bUid = botUid.trim(), tUid = targetTurnUid.trim();
  try {
    final Map<String, Object?> resp = await rpc.call(
      'chat.msg.continue',
      <String, Object?>{
        'conv_id': convId, if (cUid.isNotEmpty) 'conv_uid': cUid,
        'bot_id': botId, if (bUid.isNotEmpty) 'bot_uid': bUid,
        if (tUid.isNotEmpty) 'target_turn_uid': tUid,
      },
      linkId: BfRpcIds.chatMsgContinue,
    );
    return resp['ok'] == true;
  } on Object {
    return false;
  }
}

/// Atomically promotes a server-queued message via `5937 chat.msg.promote` (`BF-675`).
Future<({ChatState nextState, bool ok, bool alreadyDispatched, String action, String message})>
    promoteChatQueuedMessageRpc(
  PortableRpcClient? rpc,
  ChatState current, {
  required int convId,
  required int msgId,
  String convUid = '',
  String msgUid = '',
}) async {
  if (rpc == null || convId <= 0 || msgId <= 0) {
    return (
      nextState: current,
      ok: false,
      alreadyDispatched: false,
      action: '',
      message: '当前未连接主设备，暂不支持插队',
    );
  }
  final String cUid = convUid.trim(), mUid = msgUid.trim();
  late final Map<String, Object?> resp;
  try {
    resp = await rpc.call(
      'chat.msg.promote',
      <String, Object?>{
        'conv_id': convId,
        'msg_id': msgId,
        if (cUid.isNotEmpty) 'conv_uid': cUid,
        if (mUid.isNotEmpty) 'msg_uid': mUid,
      },
      linkId: kChatMsgPromoteLinkId,
    );
  } on Object catch (err) {
    return (
      nextState: current,
      ok: false,
      alreadyDispatched: false,
      action: '',
      message: formatPortableRpcSendError(err),
    );
  }
  if (resp['ok'] != true || resp.containsKey('error_code')) {
    final int code = (resp['error_code'] as num?)?.toInt() ?? 0;
    final bool already = code == BfErrors.bfChatEAlreadyDispatched ||
        resp['already_dispatched'] == true;
    return (
      nextState: current,
      ok: false,
      alreadyDispatched: already,
      action: '',
      message: mapPromoteActionError(resp),
    );
  }
  final String action = (resp['action'] ?? '').toString().trim().toLowerCase();
  final String qState = (resp['queue_state'] ?? '').toString().trim().toUpperCase();
  final int turnId = (resp['turn_id'] as num?)?.toInt() ?? 0;
  final ChatState nextState =
      (qState == 'DISPATCHED' || action == 'dispatched' || action == 'steered')
          ? reduceDispatchedBatch(current, convId, <int>{msgId}, turnId)
          : current;
  return (
    nextState: nextState,
    ok: true,
    alreadyDispatched: false,
    action: action,
    message: '',
  );
}

/// Calls real `agent.turn.cancel(5380)` RPC; NEVER fabricates local M2 IDLE presence.
Future<bool> cancelChatActiveTurnRpc(
  PortableRpcClient? rpc, {
  required int botId,
  required int convId,
}) async {
  if (rpc == null) return false;
  final Map<String, Object?> resp = await rpc.call(
    'agent.turn.cancel', <String, Object?>{'bot_id': botId, 'conv_id': convId},
    linkId: BfRpcIds.agentTurnCancel,
  );
  return resp['ok'] == true;
}

/// Withdraws a server-queued message via `chat.msg.withdraw(5921)`.
Future<({ChatState nextState, bool ok})?> withdrawChatQueuedMessageRpc(
  PortableRpcClient? rpc,
  ChatState current, {
  required int convId,
  required String queueId,
}) async {
  if (rpc == null) return null;
  final List<QueuedMessage> existingList = current.queuedByConv[convId] ?? const <QueuedMessage>[];
  final int targetIdx = existingList.indexWhere((QueuedMessage q) => q.queueId == queueId);
  final QueuedMessage? target = targetIdx >= 0 ? existingList[targetIdx] : null;
  final int parsedMsgId = target?.msgId ?? int.tryParse(queueId) ?? 0;
  final Map<String, Object?> resp = await rpc.call(
    'chat.msg.withdraw',
    <String, Object?>{'conv_id': convId, if (parsedMsgId > 0) 'msg_id': parsedMsgId, 'queue_id': queueId},
    linkId: BfRpcIds.chatMsgWithdraw,
  );
  if (resp['already_dispatched'] == true || resp['error_code'] == BfErrors.bfChatEAlreadyDispatched) {
    return (nextState: current.copyWith(lastWithdrawNotice: 'AI 已开始处理，无法撤回'), ok: false);
  }
  if (resp['ok'] != true) return null;
  final ({ChatState state, bool ok}) res = reduceWithdrawServerAck(
    current, convId: convId, queueId: queueId, parsedMsgId: parsedMsgId, target: target, resp: resp,
  );
  return (nextState: res.state, ok: res.ok);
}

/// Pure state migration of draft & pending attachments across host switch (`BF-662`).
ChatState reduceMigrateDraftOnHostSwitch(
  ChatState current, {
  required int fromConvId,
  required int toConvId,
  bool clearOldHostMessages = true,
}) {
  final String draft = fromConvId > 0 ? current.draftFor(fromConvId) : '';
  final List<ChatAttachmentRef> atts = fromConvId > 0
      ? List<ChatAttachmentRef>.of(current.pendingAttachmentsFor(fromConvId))
      : const <ChatAttachmentRef>[];
  final Map<int, String> nextDrafts = clearOldHostMessages
      ? <int, String>{}
      : (Map<int, String>.of(current.draftsByConv)..remove(fromConvId));
  final Map<int, List<ChatAttachmentRef>> nextAtts = clearOldHostMessages
      ? <int, List<ChatAttachmentRef>>{}
      : (Map<int, List<ChatAttachmentRef>>.of(current.pendingAttachmentsByConv)..remove(fromConvId));
  if (toConvId > 0 && draft.isNotEmpty) nextDrafts[toConvId] = draft;
  if (toConvId > 0 && atts.isNotEmpty) nextAtts[toConvId] = atts;
  return (clearOldHostMessages ? const ChatState.empty() : current).copyWith(
    draftsByConv: nextDrafts, pendingAttachmentsByConv: nextAtts,
    replyTargetByConv: clearOldHostMessages ? const <int, ChatMessage>{} : (Map<int, ChatMessage>.of(current.replyTargetByConv)..remove(fromConvId)),
    activeConvId: toConvId > 0 ? toConvId : (clearOldHostMessages ? 0 : current.activeConvId),
  );
}

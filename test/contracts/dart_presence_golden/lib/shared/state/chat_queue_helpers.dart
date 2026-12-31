import 'dart:convert';

import '../proto/gen/rpc.gen.dart';
import 'chat_models.dart';
import 'chat_ordered_pipe.dart';

/// Engines verified to natively support mid-turn steering (`BF-475`):
/// - `agy` / `claude`: concurrent `session/prompt` with smooth handoff
/// - `codex`: `turn/steer`
/// - `opencode`: `_session/steering`
const Set<String> nativeSteerVendors = <String>{
  'agy',
  'claude',
  'codex',
  'opencode',
};

/// Returns true when [vendorId] natively supports mid-turn steering without
/// cancelling the active turn (`BF-475`).
bool supportsNativeSteerVendor(String? vendorId) {
  if (vendorId == null) {
    return false;
  }
  return nativeSteerVendors.contains(vendorId.trim().toLowerCase());
}

/// Resolves the wire `delivery_mode` (`'auto' | 'steer' | 'queue' | 'interrupt'`)
/// for `chat.msg.send(5910)` (`BF-674` Option A).
String resolveDeliveryMode({
  String? requestedMode,
  bool isBusy = false,
  String? vendorId,
}) {
  final String normalized = (requestedMode ?? '').trim().toLowerCase();
  if (normalized == 'steer' ||
      normalized == 'auto' ||
      normalized == 'queue' ||
      normalized == 'interrupt') {
    return normalized;
  }
  if (isBusy && supportsNativeSteerVendor(vendorId)) {
    return 'steer';
  }
  return 'auto';
}

/// Extracts `steered: true` from top-level fields or `card_json` (JSON string or Map).
bool parseSteeredFlag(Map<Object?, Object?> entry) {
  if (entry['steered'] == true) {
    return true;
  }
  final String actualMode =
      (entry['actual_delivery_mode'] ?? '').toString().trim().toLowerCase();
  if (actualMode == 'steered') {
    return true;
  }
  final Object? rawCard = entry['card_json'] ?? entry['card'];
  if (rawCard is Map<Object?, Object?>) {
    return rawCard['steered'] == true;
  }
  if (rawCard is String && rawCard.trim().isNotEmpty) {
    try {
      final Object? decoded = jsonDecode(rawCard);
      if (decoded is Map<Object?, Object?>) {
        return decoded['steered'] == true;
      }
    } on Object {
      return false;
    }
  }
  return false;
}

/// Extracts `last_turn_status` from `chat.msg.history` top-level or `telemetry`.
String extractLastTurnStatus(Map<String, Object?> resp) {
  final Object? direct = resp['last_turn_status'];
  if (direct != null && direct.toString().trim().isNotEmpty) {
    return direct.toString().trim().toLowerCase();
  }
  final Object? rawTelemetry = resp['telemetry'];
  if (rawTelemetry is Map<Object?, Object?>) {
    final Object? nested = rawTelemetry['last_turn_status'];
    if (nested != null && nested.toString().trim().isNotEmpty) {
      return nested.toString().trim().toLowerCase();
    }
  }
  return '';
}

/// Pure reducer storing `lastTurnStatusByConv[convId]` (`BF-475`).
ChatState reduceLastTurnStatus(
  ChatState state,
  int convId,
  String rawStatus,
) {
  if (convId <= 0) {
    return state;
  }
  final String normalized = rawStatus.trim().toLowerCase();
  if (state.lastTurnStatusByConv[convId] == normalized) {
    return state;
  }
  final Map<int, String> next = Map<int, String>.from(state.lastTurnStatusByConv);
  next[convId] = normalized;
  return state.copyWith(lastTurnStatusByConv: next);
}

/// Maps a terminal `TOPIC_TURN_STREAM` kind into canonical `last_turn_status`.
String? terminalKindToLastTurnStatus(String kind) {
  return switch (kind.trim().toLowerCase()) {
    'done' => 'done',
    'error' => 'error',
    'cancelled' || 'aborted' => 'aborted',
    'interrupted' => 'interrupted',
    _ => null,
  };
}

/// Pure reducer applying `TOPIC_MSG` `msg_updated` in-place onto
/// `messagesByConv` and offline `queuedByConv`.
({ChatState state, bool matched}) reduceMessageUpdated(
  ChatState state,
  int convId,
  int msgId,
  String bodyText,
) {
  if (convId <= 0 || msgId <= 0) {
    return (state: state, matched: false);
  }
  bool matched = false;
  final Map<int, List<ChatMessage>> nextMsgMap =
      Map<int, List<ChatMessage>>.from(state.messagesByConv);
  final List<ChatMessage> curMsgs =
      List<ChatMessage>.from(nextMsgMap[convId] ?? const <ChatMessage>[]);
  for (int i = 0; i < curMsgs.length; i += 1) {
    if (curMsgs[i].msgId == msgId) {
      curMsgs[i] = curMsgs[i].copyWith(content: bodyText);
      matched = true;
    }
  }
  if (matched) {
    nextMsgMap[convId] = curMsgs;
  }

  bool qMatched = false;
  final Map<int, List<QueuedMessage>> nextQMap =
      Map<int, List<QueuedMessage>>.from(state.queuedByConv);
  final List<QueuedMessage> curQ =
      List<QueuedMessage>.from(nextQMap[convId] ?? const <QueuedMessage>[]);
  for (int i = 0; i < curQ.length; i += 1) {
    if (curQ[i].msgId == msgId || curQ[i].queueId == 'msg_$msgId') {
      curQ[i] = curQ[i].copyWith(text: bodyText);
      qMatched = true;
    }
  }
  if (qMatched) {
    nextQMap[convId] = curQ;
  }

  if (!matched && !qMatched) {
    return (state: state, matched: false);
  }
  return (
    state: state.copyWith(
      messagesByConv: matched ? nextMsgMap : state.messagesByConv,
      queuedByConv: qMatched ? nextQMap : state.queuedByConv,
    ),
    matched: true,
  );
}

/// Maps `5937 chat.msg.promote` error responses into user-facing Chinese copy (`BF-675`).
String mapPromoteActionError(
  Map<String, Object?> resp, {
  String fallback = '插队失败，请稍后重试',
}) {
  final int code = (resp['error_code'] as num?)?.toInt() ?? 0;
  if (code == BfErrors.bfChatEAlreadyDispatched ||
      resp['already_dispatched'] == true) {
    return 'AI 已开始处理';
  }
  if (code == BfErrors.bfChatEExecOffline) {
    return '执行设备已离线，暂不支持插队';
  }
  if (code == BfErrors.bfChatEDissolved) {
    return '会话已解散';
  }
  if (code == BfErrors.bfChatEPaused) {
    return 'Bot 当前已暂停';
  }
  final String raw =
      (resp['error'] ?? resp['error_message'] ?? resp['message'] ?? '')
          .toString()
          .trim();
  return raw.isNotEmpty ? raw : fallback;
}

/// Maps offline message action error responses to Chinese copy (`BF-622`).
String mapQueueActionError(
  Map<String, Object?> resp, {
  required String fallback,
}) {
  final int code = (resp['error_code'] as num?)?.toInt() ?? 0;
  if (code == BfErrors.bfChatEExecOffline) {
    return '执行设备离线，消息暂存待发，设备上线后自动发送';
  }
  if (code == BfErrors.bfChatEQueueFull) {
    return '离线待发消息已达上限，请等待执行设备上线或撤回部分消息';
  }
  if (code == BfErrors.bfChatEAlreadyDispatched ||
      resp['already_dispatched'] == true) {
    return 'AI 已开始处理该消息，无法撤回';
  }
  final String raw =
      (resp['error'] ?? resp['error_message'] ?? resp['message'] ?? '')
          .toString()
          .trim();
  return raw.isNotEmpty ? raw : fallback;
}

/// Reconciles a successful `chat.msg.withdraw` server response by marking
/// `WITHDRAWN`, removing from `queuedByConv`, and restoring text + attachments.
({ChatState state, bool ok}) reduceWithdrawServerAck(
  ChatState state, {
  required int convId,
  required String queueId,
  required int parsedMsgId,
  required QueuedMessage? target,
  required Map<String, Object?> resp,
}) {
  ChatState next = parsedMsgId > 0
      ? reduceMarkWithdrawn(state, convId, parsedMsgId)
      : state;
  final Map<int, List<QueuedMessage>> qMap =
      Map<int, List<QueuedMessage>>.from(next.queuedByConv);
  final List<QueuedMessage> list = List<QueuedMessage>.from(
    qMap[convId] ?? const <QueuedMessage>[],
  );
  final int idx = list.indexWhere((QueuedMessage q) => q.queueId == queueId);
  final QueuedMessage? removed = idx >= 0 ? list.removeAt(idx) : target;
  if (removed == null) {
    return (state: next, ok: false);
  }
  qMap[convId] = list;
  final String restoreText = (resp['body_text'] is String &&
          (resp['body_text'] as String).trim().isNotEmpty)
      ? (resp['body_text'] as String).trim()
      : removed.text;
  return (
    state: reduceRestoreWithdrawnToDraft(
      next,
      convId,
      restoreText,
      removed.attachments,
      queuedByConv: qMap,
    ),
    ok: true,
  );
}

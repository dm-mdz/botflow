import 'chat_models.dart';
import 'chat_ordered_pipe.dart';
import 'chat_queue_helpers.dart';

/// Pure helper (`BF-394`): seeds an immediate optimistic user message and
/// `sending` stream phase before awaiting `chat.msg.send(5910)`.
ChatState reduceOptimisticDraftSend(
  ChatState state, {
  required int convId,
  required String clientMsgId,
  required String senderName,
  required String text,
  required List<ChatAttachmentRef> pendingAtts,
  required ChatMessage? replyTarget,
  required int? replyToMsgId,
  required int nowMs,
  bool skipSendingStream = false,
}) {
  final TurnStreamSnapshot? prevStream = state.streamsByConv[convId];
  final bool hadServerActiveTurn = skipSendingStream ||
      (prevStream != null &&
          prevStream.active &&
          prevStream.phase != 'sending' &&
          prevStream.phase != 'waking');
  final ChatMessage optimisticMsg = ChatMessage(
    convId: convId,
    convSeq: 0,
    msgId: 0,
    clientMsgId: clientMsgId,
    senderName: senderName,
    isUser: true,
    content: text.isEmpty ? '[已发送 ${pendingAtts.length} 个附件]' : text,
    createdAtMs: nowMs,
    replyToSeq: replyTarget?.convSeq,
    replyToMsgId: replyToMsgId,
    queueState: 'SENDING',
    attachments: List<ChatAttachmentRef>.unmodifiable(pendingAtts),
  );
  ChatState next = reduceUpsertOrderedMessage(
    state,
    optimisticMsg,
    explicitQueueState: true,
  );
  if (!hadServerActiveTurn) {
    final Map<int, TurnStreamSnapshot> optStreams =
        Map<int, TurnStreamSnapshot>.from(next.streamsByConv);
    optStreams[convId] = TurnStreamSnapshot(
      convId: convId,
      botId: 0,
      turnId: 0,
      active: true,
      phase: 'sending',
      startedAtMs: nowMs,
    );
    next = next.copyWith(streamsByConv: optStreams, clearSendError: true);
  }
  return next;
}

/// Pure helper (`BF-394`): rolls back an unconfirmed optimistic user message and
/// local `sending` placeholder when `chat.msg.send` fails or throws.
ChatState reduceRollbackOptimisticSend(
  ChatState state, {
  required int convId,
  required String clientMsgId,
  required int nowMs,
  required String errorText,
}) {
  final Map<int, List<ChatMessage>> nextMsgs =
      Map<int, List<ChatMessage>>.from(state.messagesByConv);
  final List<ChatMessage> curList =
      List<ChatMessage>.from(nextMsgs[convId] ?? const <ChatMessage>[])
        ..removeWhere(
          (ChatMessage m) =>
              m.clientMsgId == clientMsgId && m.convSeq == 0 && m.msgId == 0,
        );
  nextMsgs[convId] = List<ChatMessage>.unmodifiable(curList);
  final Map<int, TurnStreamSnapshot> nextStreams =
      Map<int, TurnStreamSnapshot>.from(state.streamsByConv);
  if (nextStreams[convId]?.phase == 'sending' &&
      nextStreams[convId]?.startedAtMs == nowMs) {
    nextStreams.remove(convId);
  }
  return state.copyWith(
    messagesByConv: nextMsgs,
    streamsByConv: nextStreams,
    lastSendError: errorText,
  );
}

/// Pure helper: reconciles a `chat.msg.send` RPC response into ordered messages / queue state.
({ChatState state, bool accepted}) reduceSubmitDraftResponse(
  ChatState state, {
  required int convId,
  required String clientMsgId,
  required String senderName,
  required String text,
  required List<ChatAttachmentRef> pendingAtts,
  required ChatMessage? replyTarget,
  required int? replyToMsgId,
  required int nowMs,
  required Map<String, Object?> resp,
}) {
  final Object? status = resp['status'];
  final Object? rawQueueState = resp['queue_state'];
  final String actualDeliveryMode =
      (resp['actual_delivery_mode'] ?? '').toString().trim().toLowerCase();
  final bool isSteered = parseSteeredFlag(resp);
  final int respSeq = (resp['conv_seq'] as num?)?.toInt() ?? 0;
  final int respMsgId =
      (resp['msg_id'] as num?)?.toInt() ?? (resp['id'] as num?)?.toInt() ?? 0;
  final String respMsgUid =
      (resp['msg_uid'] ?? resp['msgUid'] ?? '').toString().trim();
  final int respTurnId = (resp['turn_id'] as num?)?.toInt() ?? 0;
  // BF-685 Follower P_id !== F_id: if local M3 sync already persisted F_id with
  // matching msgUid or real clientMsgId, preserve canonical local msgId.
  ChatMessage? existingMatch;
  final String cleanCid = clientMsgId.trim();
  for (final ChatMessage m
      in state.messagesByConv[convId] ?? const <ChatMessage>[]) {
    if ((respMsgUid.isNotEmpty && m.msgUid.trim() == respMsgUid) ||
        (isRealClientMsgId(cleanCid) && m.clientMsgId.trim() == cleanCid)) {
      existingMatch = m;
      break;
    }
  }
  final int canonicalMsgId = (existingMatch != null &&
          existingMatch.msgId > 0 &&
          existingMatch.msgId != respMsgId)
      ? existingMatch.msgId
      : respMsgId;
  final bool hasExplicitState = rawQueueState != null ||
      (status is String && status.trim().isNotEmpty) ||
      actualDeliveryMode == 'queued' ||
      actualDeliveryMode == 'steered' ||
      actualDeliveryMode == 'interrupted' ||
      actualDeliveryMode == 'immediate';
  final String rawQNorm = (rawQueueState ?? '').toString().trim().toUpperCase();
  final String parsedState = rawQNorm == 'QUEUED' ||
          actualDeliveryMode == 'queued' ||
          resp['exec_device_offline'] == true
      ? 'QUEUED'
      : (actualDeliveryMode == 'steered' ||
              actualDeliveryMode == 'interrupted' ||
              actualDeliveryMode == 'immediate'
          ? 'DISPATCHED'
          : (hasExplicitState
              ? normalizeQueueState(rawQueueState, status)
              : (respTurnId > 0 ? 'DISPATCHED' : 'SENT')));

  ChatState next = state;
  if (parsedState == 'QUEUED') {
    final bool queuedSteered = isSteered ||
        actualDeliveryMode == 'steered' ||
        actualDeliveryMode == 'interrupted';
    if (respSeq > 0 || canonicalMsgId > 0 || respMsgUid.isNotEmpty) {
      next = reduceUpsertOrderedMessage(
        next,
        ChatMessage(
          convId: convId,
          convSeq: respSeq,
          msgId: canonicalMsgId,
          msgUid: respMsgUid,
          clientMsgId: clientMsgId,
          senderName: senderName,
          isUser: true,
          content: text.isEmpty ? '[已发送 ${pendingAtts.length} 个附件]' : text,
          createdAtMs: nowMs,
          replyToSeq: replyTarget?.convSeq,
          replyToMsgId: replyToMsgId,
          queueState: 'QUEUED',
          steered: queuedSteered,
          attachments: List<ChatAttachmentRef>.unmodifiable(pendingAtts),
        ),
        explicitQueueState: true,
      );
    } else {
      final Object? rawQueueId = resp['queue_id'];
      final String queueId = (rawQueueId is String && rawQueueId.isNotEmpty)
          ? rawQueueId
          : 'q_${convId}_$nowMs';
      final Map<int, List<QueuedMessage>> qMap =
          Map<int, List<QueuedMessage>>.from(next.queuedByConv);
      qMap[convId] = List<QueuedMessage>.from(qMap[convId] ?? const <QueuedMessage>[])
        ..add(
          QueuedMessage(
            queueId: queueId,
            convId: convId,
            clientMsgId: clientMsgId,
            text: text,
            enqueuedAtMs: nowMs,
            msgId: canonicalMsgId,
            convSeq: respSeq,
            attachments: List<ChatAttachmentRef>.unmodifiable(pendingAtts),
          ),
        );
      next = next.copyWith(queuedByConv: qMap);
    }
    return (state: next, accepted: true);
  }

  // Path C (BF-706 P1-3): immediate new-turn interrupt when backend returns a
  // strictly newer respTurnId > active Turn 1; Path A native same-turn steer
  // (respTurnId == active Turn 1) preserves BF-653 streaming Turn 1 intact.
  final TurnStreamSnapshot? existingStream = next.streamsByConv[convId];
  if (respTurnId > 0 &&
      existingStream != null &&
      existingStream.active &&
      existingStream.turnId > 0 &&
      respTurnId > existingStream.turnId) {
    final List<ChatMessage> curMsgs =
        next.messagesByConv[convId] ?? const <ChatMessage>[];
    final List<ChatMessage> settled = finalizeSupersededStreamingMessages(
      curMsgs,
      keepTurnId: respTurnId,
      nowMs: nowMs,
    );
    final Map<int, TurnStreamSnapshot> cleanedStreams =
        Map<int, TurnStreamSnapshot>.from(next.streamsByConv)..remove(convId);
    final Map<int, List<ChatMessage>> nextMsgMap =
        Map<int, List<ChatMessage>>.from(next.messagesByConv);
    if (!identical(settled, curMsgs)) {
      nextMsgMap[convId] = List<ChatMessage>.from(settled)
        ..sort(compareOrderedMessages);
    }
    next = next.copyWith(messagesByConv: nextMsgMap, streamsByConv: cleanedStreams);
  }

  if (respSeq > 0 || canonicalMsgId > 0 || respMsgUid.isNotEmpty) {
    next = reduceUpsertOrderedMessage(
      next,
      ChatMessage(
        convId: convId,
        convSeq: respSeq,
        msgId: canonicalMsgId,
        msgUid: respMsgUid,
        clientMsgId: clientMsgId,
        senderName: senderName,
        isUser: true,
        content: text.isEmpty ? '[已发送 ${pendingAtts.length} 个附件]' : text,
        createdAtMs: nowMs,
        replyToSeq: replyTarget?.convSeq,
        replyToMsgId: replyToMsgId,
        fedTurnId: respTurnId > 0 ? respTurnId : null,
        queueState: parsedState,
        attachments: List<ChatAttachmentRef>.unmodifiable(pendingAtts),
        steered: isSteered,
      ),
      explicitQueueState: hasExplicitState || respTurnId > 0,
    );
    return (state: next, accepted: true);
  }

  if (resp['ok'] == true && isSteered) {
    next = reduceUpsertOrderedMessage(
      next,
      ChatMessage(
        convId: convId,
        convSeq: respSeq,
        msgId: canonicalMsgId,
        msgUid: respMsgUid,
        clientMsgId: clientMsgId,
        senderName: senderName,
        isUser: true,
        content: text.isEmpty ? '[已发送 ${pendingAtts.length} 个附件]' : text,
        createdAtMs: nowMs,
        replyToSeq: replyTarget?.convSeq,
        replyToMsgId: replyToMsgId,
        fedTurnId: respTurnId > 0 ? respTurnId : null,
        queueState: parsedState,
        attachments: List<ChatAttachmentRef>.unmodifiable(pendingAtts),
        steered: true,
      ),
      explicitQueueState: true,
    );
    return (state: next, accepted: true);
  }

  return (state: next, accepted: resp['ok'] == true);
}

/// Pure helper (`BF-394`): promotes local `sending` placeholder to `waking`
/// once `chat.msg.send` succeeds (unless queued or superseded by a server push).
ChatState reduceAdvanceStreamAfterSendAck(
  ChatState state, {
  required int convId,
  required String clientMsgId,
  required int respTurnId,
  required int nowMs,
}) {
  final bool wasQueued = state.queuedFor(convId).any(
        (QueuedMessage q) => q.clientMsgId == clientMsgId,
      );
  final TurnStreamSnapshot? curStream = state.streamsByConv[convId];
  if (wasQueued) {
    if (curStream != null && curStream.phase == 'sending') {
      final Map<int, TurnStreamSnapshot> cleaned =
          Map<int, TurnStreamSnapshot>.from(state.streamsByConv)..remove(convId);
      return state.copyWith(streamsByConv: cleaned);
    }
    return state;
  }
  if (curStream == null || curStream.phase == 'sending') {
    final Map<int, TurnStreamSnapshot> nextStreams =
        Map<int, TurnStreamSnapshot>.from(state.streamsByConv);
    nextStreams[convId] = TurnStreamSnapshot(
      convId: convId,
      botId: curStream?.botId ?? 0,
      turnId: respTurnId > 0 ? respTurnId : (curStream?.turnId ?? 0),
      active: true,
      phase: 'waking',
      startedAtMs: curStream?.startedAtMs ?? nowMs,
    );
    return state.copyWith(streamsByConv: nextStreams);
  }
  return state;
}

/// Finds the user prompt preceding [assistantMessage] for one-tap retry (`BF-394`).
String? findRetryPromptForAssistant(
  List<ChatMessage> msgs,
  ChatMessage assistantMessage,
) {
  final int idx = msgs.indexWhere(
    (ChatMessage m) => m.clientMsgId == assistantMessage.clientMsgId,
  );
  if (idx > 0) {
    for (int i = idx - 1; i >= 0; i--) {
      if (msgs[i].isUser && msgs[i].content.trim().isNotEmpty) {
        return msgs[i].content;
      }
    }
  }
  for (int i = msgs.length - 1; i >= 0; i--) {
    if (msgs[i].isUser && msgs[i].content.trim().isNotEmpty) {
      return msgs[i].content;
    }
  }
  return null;
}

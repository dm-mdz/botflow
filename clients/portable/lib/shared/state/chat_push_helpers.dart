import 'chat_models.dart';
import 'chat_ordered_pipe.dart';
import 'chat_push_wire_parser.dart';
import 'chat_queue_helpers.dart';
import 'server_clock.dart';
import 'stream_handoff_state.dart';

export 'chat_push_wire_parser.dart';

export 'chat_send_reducers.dart'
    show
        findRetryPromptForAssistant,
        reduceAdvanceStreamAfterSendAck,
        reduceOptimisticDraftSend,
        reduceRollbackOptimisticSend;
export 'chat_telemetry_helpers.dart' show reduceClearStaleSnapshotStreams;

/// Returns true for lightweight `TOPIC_TURN_STREAM` heartbeat frames that must
/// refresh liveness without mutating text/thinking/blocks or forcing UI rebuilds.
bool isTurnStreamHeartbeatPayload(Map<String, Object?> payload) {
  final String kind = (payload['kind'] ?? '').toString().trim().toLowerCase();
  final String event = (payload['event'] ?? '').toString().trim().toLowerCase();
  final String type = (payload['type'] ?? '').toString().trim().toLowerCase();
  return kind == 'heartbeat' ||
      kind == 'stream_heartbeat' ||
      event == 'stream_heartbeat' ||
      event == 'heartbeat' ||
      type == 'heartbeat' ||
      type == 'stream_heartbeat';
}

/// Returns conversation IDs whose active stream matches a live bot presence heartbeat.
List<int> findActiveConvIdsForBotHeartbeat(
  Map<int, TurnStreamSnapshot> streamsByConv, {
  required int botId,
  int? activeConvId,
  int? activeTurnId,
}) {
  if (botId <= 0) return const <int>[];
  final List<int> matched = <int>[];
  streamsByConv.forEach((int convId, TurnStreamSnapshot cur) {
    if (!cur.active) return;
    final bool matchesBot =
        cur.botId == botId || (cur.botId == 0 && activeConvId == convId);
    if (!matchesBot) return;
    if (activeConvId != null && activeConvId > 0 && convId != activeConvId) return;
    if (activeTurnId != null &&
        activeTurnId > 0 &&
        cur.turnId > 0 &&
        cur.turnId != activeTurnId) {
      return;
    }
    matched.add(convId);
  });
  return matched;
}

/// Pure reducer applying a `BF_TOPIC_TURN_STREAM` (topic=5) push payload onto
/// the existing [TurnStreamSnapshot] for a conversation.
TurnStreamSnapshot? reduceTurnStreamPush({
  required TurnStreamSnapshot? existing,
  required Map<String, Object?> payload,
  required int nowMs,
}) {
  final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
  if (convId <= 0) {
    return null;
  }
  final String kind = (payload['kind'] ?? '').toString().trim().toLowerCase();
  if (kind.isEmpty) {
    return null;
  }
  final int botId = (payload['bot_id'] as num?)?.toInt() ?? 0;
  final int turnId = (payload['turn_id'] as num?)?.toInt() ?? 0;
  final String turnUid =
      (payload['turn_uid'] ?? payload['turnUid'] ?? '').toString().trim();
  final int payloadMsgId = (payload['msg_id'] as num?)?.toInt() ?? 0;

  // Guard against out-of-order stale turn events corrupting a newer active turn (BF-266).
  if (existing != null &&
      existing.active &&
      existing.turnId > 0 &&
      turnId > 0 &&
      turnId < existing.turnId) {
    return existing;
  }

  final bool isTerminalKind =
      kind == 'done' || kind == 'error' || kind == 'cancelled';
  final bool existingSettled = existing != null &&
      !existing.active &&
      (existing.isTerminal || existing.finishedAtMs > 0);
  final bool sameTurn = existing != null &&
      (!existingSettled || isTerminalKind) &&
      ((turnUid.isNotEmpty && existing.turnUid.isNotEmpty)
          ? turnUid == existing.turnUid
          : (turnId == 0 || existing.turnId == 0 || existing.turnId == turnId));
  final ({int anchorStartMs, bool authoritative}) resolvedClock =
      ServerClock.instance.resolvePayloadLocalAnchorStartMs(
    payload,
    existingAnchorMs: sameTurn ? existing.startedAtMs : 0,
    existingAuthoritative: sameTurn && existing.hasAuthoritativeStart,
    sameTurn: sameTurn,
    localNowMs: nowMs,
  );
  final int resolvedStart = resolvedClock.anchorStartMs;
  final bool resolvedAuth = resolvedClock.authoritative;

  final TurnStreamSnapshot base = sameTurn
      ? existing
      : TurnStreamSnapshot(
          convId: convId,
          botId: botId,
          turnId: turnId,
          turnUid: turnUid,
          active: true,
          phase: 'connecting',
          startedAtMs: resolvedStart,
          hasAuthoritativeStart: resolvedAuth,
          msgId: payloadMsgId,
        );
  final String resolvedTurnUid =
      turnUid.isNotEmpty ? turnUid : base.turnUid;

  if (kind == 'phase') {
    final String phase =
        (payload['phase'] ?? 'connecting').toString().trim().toLowerCase();
    final String customLabel =
        (payload['phase_label'] ?? payload['label'] ?? '').toString().trim();
    return base.copyWith(
      botId: botId > 0 ? botId : base.botId,
      turnId: turnId > 0 ? turnId : base.turnId,
      turnUid: resolvedTurnUid,
      msgId: payloadMsgId > 0 ? payloadMsgId : base.msgId,
      active: true,
      phase: phase.isEmpty ? 'connecting' : phase,
      customPhaseLabel: customLabel,
      startedAtMs: resolvedStart,
      hasAuthoritativeStart: resolvedAuth,
      errorCode: '',
      errorMessage: '',
    );
  }

  if (kind == 'delta' || kind == 'text') {
    final String delta = (payload['delta'] ?? payload['text'] ?? '').toString();
    final int blockSeq = (payload['block_seq'] as num?)?.toInt() ?? 0;
    final List<StreamTimelineBlock> nextBlocks =
        StreamTimelineNotifier.appendBlockEvent(
      base.blocks,
      kind: 'text',
      blockSeq: blockSeq,
      textDelta: delta,
    );
    final int nextSeq = blockSeq > base.blockSeq
        ? blockSeq
        : (nextBlocks.isNotEmpty ? nextBlocks.last.seq : base.blockSeq);
    return base.copyWith(
      botId: botId > 0 ? botId : base.botId,
      turnId: turnId > 0 ? turnId : base.turnId,
      turnUid: resolvedTurnUid,
      msgId: payloadMsgId > 0 ? payloadMsgId : base.msgId,
      active: true,
      phase: 'streaming',
      customPhaseLabel: '',
      startedAtMs: resolvedStart,
      hasAuthoritativeStart: resolvedAuth,
      content: '${base.content}$delta',
      blocks: nextBlocks,
      blockSeq: nextSeq,
    );
  }

  if (kind == 'thinking') {
    final String delta = (payload['delta'] ??
            payload['text'] ??
            payload['thinking'] ??
            payload['thinking_text'] ??
            '')
        .toString();
    final int blockSeq = (payload['block_seq'] as num?)?.toInt() ?? 0;
    final List<StreamTimelineBlock> nextBlocks =
        StreamTimelineNotifier.appendBlockEvent(
      base.blocks,
      kind: 'thinking',
      blockSeq: blockSeq,
      textDelta: delta,
    );
    final int nextSeq = blockSeq > base.blockSeq
        ? blockSeq
        : (nextBlocks.isNotEmpty ? nextBlocks.last.seq : base.blockSeq);
    return base.copyWith(
      botId: botId > 0 ? botId : base.botId,
      turnId: turnId > 0 ? turnId : base.turnId,
      turnUid: resolvedTurnUid,
      msgId: payloadMsgId > 0 ? payloadMsgId : base.msgId,
      active: true,
      phase: base.content.isEmpty ? 'thinking' : base.phase,
      customPhaseLabel: '',
      startedAtMs: resolvedStart,
      hasAuthoritativeStart: resolvedAuth,
      thinkingText: '${base.thinkingText}$delta',
      blocks: nextBlocks,
      blockSeq: nextSeq,
    );
  }

  if (kind == 'tool_step' || kind == 'tool') {
    final String toolId =
        (payload['tool_id'] ?? payload['id'] ?? '').toString().trim();
    final String toolName = (payload['name'] ?? 'tool').toString().trim();
    final String toolStatus = (payload['status'] ?? 'running').toString().trim();
    final String toolDetail =
        (payload['detail'] ?? payload['summary'] ?? '').toString().trim();
    final int blockSeq = (payload['block_seq'] as num?)?.toInt() ?? 0;
    final String effectiveId = toolId.isNotEmpty
        ? toolId
        : 'tool_${base.toolSteps.length + 1}_$toolName';
    final List<TurnToolStep> steps = List<TurnToolStep>.from(base.toolSteps);
    final int idx =
        steps.indexWhere((TurnToolStep s) => s.toolId == effectiveId);
    final TurnToolStep updated = TurnToolStep(
      toolId: effectiveId,
      name: toolName.isEmpty ? 'tool' : toolName,
      status: toolStatus.isEmpty ? 'running' : toolStatus,
      detail: toolDetail,
    );
    if (idx >= 0) {
      steps[idx] = updated;
    } else {
      steps.add(updated);
    }
    final List<StreamTimelineBlock> nextBlocks =
        StreamTimelineNotifier.appendBlockEvent(
      base.blocks,
      kind: 'tool',
      blockSeq: blockSeq,
      toolId: effectiveId,
      toolName: updated.name,
      toolStatus: updated.status,
      toolSummary: toolDetail,
    );
    final int nextSeq = blockSeq > base.blockSeq
        ? blockSeq
        : (nextBlocks.isNotEmpty ? nextBlocks.last.seq : base.blockSeq);
    final String nextPhase =
        (base.phase.isEmpty ||
                base.phase == 'connecting' ||
                base.phase == 'waking' ||
                base.phase == 'sending' ||
                base.phase == 'session' ||
                base.phase == 'configuring' ||
                base.phase == 'ready')
            ? 'tool_calling'
            : base.phase;
    return base.copyWith(
      botId: botId > 0 ? botId : base.botId,
      turnId: turnId > 0 ? turnId : base.turnId,
      turnUid: resolvedTurnUid,
      msgId: payloadMsgId > 0 ? payloadMsgId : base.msgId,
      active: true,
      phase: nextPhase,
      customPhaseLabel: '',
      startedAtMs: resolvedStart,
      hasAuthoritativeStart: resolvedAuth,
      toolSteps: List<TurnToolStep>.unmodifiable(steps),
      blocks: nextBlocks,
      blockSeq: nextSeq,
    );
  }

  if (kind == 'turn_segment_reset' ||
      kind == 'stream_segment_reset' ||
      kind == 'turn_segment') {
    final int flushedMsgId = (payload['flushed_msg_id'] as num?)?.toInt() ?? 0;
    final int nextMsgId = (payload['next_msg_id'] as num?)?.toInt() ??
        (payload['new_msg_id'] as num?)?.toInt() ??
        0;
    final Set<int> nextFlushed = <int>{
      ...base.flushedMsgIds,
      if (flushedMsgId > 0) flushedMsgId,
      if (base.msgId > 0 && base.msgId != nextMsgId) base.msgId,
    };
    final int nextStart =
        base.startedAtMs > 0 ? base.startedAtMs : resolvedStart;
    return base.copyWith(
      botId: botId > 0 ? botId : base.botId,
      turnId: turnId > 0 ? turnId : base.turnId,
      turnUid: resolvedTurnUid,
      msgId: nextMsgId > 0 ? nextMsgId : 0,
      flushedMsgIds: nextFlushed.isEmpty
          ? const <int>{}
          : Set<int>.unmodifiable(nextFlushed),
      active: true,
      phase: 'thinking',
      startedAtMs: nextStart,
      hasAuthoritativeStart: base.hasAuthoritativeStart || resolvedAuth,
      elapsedMs: 0,
      content: '',
      thinkingText: '',
      toolSteps: const <TurnToolStep>[],
      blocks: const <StreamTimelineBlock>[],
      blockSeq: 0,
      errorCode: '',
      errorMessage: '',
    );
  }

  if (kind == 'done' || kind == 'error' || kind == 'cancelled') {
    final int rawElapsed = (payload['elapsed_ms'] as num?)?.toInt() ??
        (payload['thinking_ms'] as num?)?.toInt() ??
        0;
    final int computedElapsed =
        nowMs >= resolvedStart ? (nowMs - resolvedStart) : 0;
    final int frozenElapsed = rawElapsed > 0 ? rawElapsed : computedElapsed;
    final int msgId = (payload['msg_id'] as num?)?.toInt() ?? 0;
    final int finishedAtMs = (payload['finished_at_ms'] as num?)?.toInt() ??
        (kind == 'done' ? nowMs : 0);
    final String errCode = (payload['error_code'] ?? '').toString().trim();
    final String errMsg = (payload['error_message'] ?? '').toString().trim();
    final String finalThinking =
        (payload['thinking_text'] ?? payload['thinking'] ?? '').toString();
    return base.copyWith(
      botId: botId > 0 ? botId : base.botId,
      turnId: turnId > 0 ? turnId : base.turnId,
      turnUid: resolvedTurnUid,
      active: false,
      phase: kind,
      customPhaseLabel: '',
      startedAtMs: resolvedStart,
      elapsedMs: frozenElapsed,
      finishedAtMs: finishedAtMs > 0 ? finishedAtMs : base.finishedAtMs,
      msgId: msgId > 0 ? msgId : base.msgId,
      thinkingText:
          base.thinkingText.isNotEmpty ? base.thinkingText : finalThinking,
      errorCode: errCode,
      errorMessage: errMsg,
    );
  }

  return null;
}

/// Parses `chat.msg.search(5912)` response payload into [ChatSearchHit]s.
List<ChatSearchHit> parseSearchHitsResponse(
  Map<String, Object?> resp,
  int fallbackConvId,
) {
  final Object? rawItems = resp['items'];
  if (rawItems is! List<Object?>) {
    return const <ChatSearchHit>[];
  }
  final List<ChatSearchHit> hits = <ChatSearchHit>[];
  for (final Object? entry in rawItems) {
    if (entry is Map<Object?, Object?>) {
      hits.add(
        ChatSearchHit(
          msgId: (entry['msg_id'] as num?)?.toInt() ??
              (entry['id'] as num?)?.toInt() ??
              0,
          convId: (entry['conv_id'] as num?)?.toInt() ?? fallbackConvId,
          convSeq: (entry['conv_seq'] as num?)?.toInt() ?? 0,
          snippet: (entry['snippet'] ?? entry['body_text'] ?? '').toString(),
        ),
      );
    }
  }
  return hits;
}

/// Attaches a terminal (`done`) stream snapshot's frozen elapsed time, thinking
/// summary, and tool steps onto an already-persisted bot message if present.
ChatState? reduceAttachTerminalStreamToMessage(
  ChatState state,
  int convId,
  TurnStreamSnapshot next,
) {
  if (next.phase != 'done' || next.active || (next.msgId <= 0 && next.turnId <= 0)) {
    return null;
  }
  final List<ChatMessage> existingMsgs =
      state.messagesByConv[convId] ?? const <ChatMessage>[];
  int msgIdx = next.msgId > 0
      ? existingMsgs.indexWhere((ChatMessage m) => m.msgId == next.msgId)
      : -1;
  if (msgIdx < 0 && next.turnId > 0) {
    msgIdx = existingMsgs.lastIndexWhere(
      (ChatMessage m) =>
          !m.isUser &&
          !m.isTurnTrace &&
          !m.isSessionHandoff &&
          m.turnId == next.turnId,
    );
  }
  if (msgIdx < 0) {
    return null;
  }
  final ChatMessage target = existingMsgs[msgIdx];
  final List<ChatMessage> updatedMsgs = List<ChatMessage>.from(existingMsgs);
  updatedMsgs[msgIdx] = target.copyWith(
    isStreaming: false,
    elapsedMs: next.elapsedMs,
    finishedAtMs: target.finishedAtMs > 0
        ? target.finishedAtMs
        : (next.finishedAtMs > 0 ? next.finishedAtMs : 0),
    blocks: target.blocks.isNotEmpty ? target.blocks : next.blocks,
    thinkingSummary: (target.thinkingSummary?.isNotEmpty == true)
        ? target.thinkingSummary
        : (next.thinkingText.isNotEmpty ? next.thinkingText : null),
    processSteps: target.processSteps.isNotEmpty
        ? target.processSteps
        : next.toolSteps.map((TurnToolStep s) => s.formattedLabel).toList(),
  );
  final Map<int, List<ChatMessage>> nextMsgMap =
      Map<int, List<ChatMessage>>.from(state.messagesByConv)
        ..[convId] = updatedMsgs;
  final Map<int, TurnStreamSnapshot> nextStreams =
      Map<int, TurnStreamSnapshot>.from(state.streamsByConv)..remove(convId);
  return state.copyWith(messagesByConv: nextMsgMap, streamsByConv: nextStreams);
}

/// Pure reducer applying a `BF_CHAT_TOPIC_MSG` (`msg_created` / `msg_dispatched` /
/// `msg_withdrawn` / `msg_updated`) push payload onto [ChatState].
ChatState reduceApplyMessagePush(
  ChatState state,
  Map<String, Object?> payload, {
  String botDisplayName = 'Bot',
}) {
  final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
  if (convId <= 0) {
    return state;
  }
  final String event =
      (payload['event'] ?? payload['kind'] ?? '').toString().trim().toLowerCase();

  if (event == 'msg_dispatched') {
    final Object? rawIds = payload['fed_msg_ids'] ?? payload['msg_ids'];
    final int fedTurnId = (payload['fed_turn_id'] as num?)?.toInt() ??
        (payload['turn_id'] as num?)?.toInt() ??
        0;
    final String fedTurnUid =
        (payload['fed_turn_uid'] ?? payload['turn_uid'] ?? '').toString().trim();
    if (rawIds is List<Object?>) {
      final Set<int> idSet = rawIds
          .map((Object? v) => (v as num?)?.toInt() ?? 0)
          .where((int id) => id > 0)
          .toSet();
      if (idSet.isNotEmpty) {
        final ChatState dispatched =
            reduceDispatchedBatch(state, convId, idSet, fedTurnId);
        if (fedTurnUid.isNotEmpty && dispatched.streamsByConv.containsKey(convId)) {
          final TurnStreamSnapshot curSnap = dispatched.streamsByConv[convId]!;
          if (curSnap.turnUid.isEmpty) {
            final Map<int, TurnStreamSnapshot> nextStreams =
                Map<int, TurnStreamSnapshot>.from(dispatched.streamsByConv)
                  ..[convId] = curSnap.copyWith(turnUid: fedTurnUid);
            return dispatched.copyWith(streamsByConv: nextStreams);
          }
        }
        return dispatched;
      }
    }
    return state;
  }

  if (event == 'msg_requeued') {
    final Object? rawIds = payload['msg_ids'] ?? payload['fed_msg_ids'];
    if (rawIds is List<Object?>) {
      final Set<int> idSet = rawIds
          .map((Object? v) => (v as num?)?.toInt() ?? 0)
          .where((int id) => id > 0)
          .toSet();
      if (idSet.isNotEmpty) {
        return reduceRequeuedBatch(state, convId, idSet);
      }
    }
    final int singleId =
        (payload['msg_id'] as num?)?.toInt() ?? (payload['id'] as num?)?.toInt() ?? 0;
    return singleId > 0 ? reduceRequeuedBatch(state, convId, <int>{singleId}) : state;
  }

  if (event == 'msg_withdrawn') {
    final int msgId = (payload['msg_id'] as num?)?.toInt() ??
        (payload['id'] as num?)?.toInt() ??
        0;
    return msgId > 0 ? reduceMarkWithdrawn(state, convId, msgId) : state;
  }

  final int payloadMsgId =
      (payload['msg_id'] as num?)?.toInt() ?? (payload['id'] as num?)?.toInt() ?? 0;
  final bool hasRichUpdateFields = payload.containsKey('status') ||
      payload.containsKey('thinking') ||
      payload.containsKey('thinking_text') ||
      payload.containsKey('blocks') ||
      payload.containsKey('blocks_json') ||
      payload.containsKey('sender_type');
  if (event == 'msg_updated' && !hasRichUpdateFields) {
    final Object? rawBody = payload['body_text'] ?? payload['content'] ?? payload['text'];
    if (payloadMsgId > 0 && rawBody != null) {
      final ({ChatState state, bool matched}) res =
          reduceMessageUpdated(state, convId, payloadMsgId, rawBody.toString());
      if (res.matched) return res.state;
    }
  }

  final String payloadMsgUid =
      (payload['msg_uid'] ?? payload['msgUid'] ?? '').toString().trim();
  final String payloadClientMsgId =
      (payload['client_msg_id'] ?? payload['clientMsgId'] ?? '').toString().trim();
  ChatMessage? prevMsg;
  final List<ChatMessage> existingConvMsgs =
      state.messagesByConv[convId] ?? const <ChatMessage>[];
  if (payloadMsgUid.isNotEmpty || isRealClientMsgId(payloadClientMsgId)) {
    for (final ChatMessage m in existingConvMsgs) {
      if ((payloadMsgUid.isNotEmpty && m.msgUid.trim() == payloadMsgUid) ||
          (isRealClientMsgId(payloadClientMsgId) &&
              m.clientMsgId.trim() == payloadClientMsgId)) {
        prevMsg = m;
        break;
      }
    }
  }
  if (prevMsg == null && payloadMsgId > 0) {
    for (final ChatMessage m in existingConvMsgs) {
      if (m.msgId == payloadMsgId) {
        prevMsg = m;
        break;
      }
    }
  }
  final TurnStreamSnapshot? liveStream = state.streamsByConv[convId];
  final int senderBotId = (payload['sender_bot_id'] as num?)?.toInt() ??
      (payload['bot_id'] as num?)?.toInt() ??
      (prevMsg?.senderBotId ?? 0);
  final bool sameBotForStream = liveStream == null ||
      senderBotId <= 0 ||
      liveStream.botId <= 0 ||
      senderBotId == liveStream.botId;

  Map<String, Object?> eff = payload;
  if (event == 'msg_updated') {
    eff = Map<String, Object?>.of(payload);
    if (!payload.containsKey('status') || (payload['status'] ?? '').toString().trim().isEmpty) {
      eff['status'] = (prevMsg != null && prevMsg.msgStatus.isNotEmpty)
          ? prevMsg.msgStatus
          : ((liveStream != null && sameBotForStream) ? 'streaming' : 'done');
    }
    if (prevMsg != null) {
      if (!payload.containsKey('sender_type') && !payload.containsKey('is_user')) {
        if (prevMsg.isUser) {
          eff['is_user'] = true;
        } else if (prevMsg.isSystem) {
          eff['sender_type'] = 'system';
        }
        if (!payload.containsKey('sender_name') && prevMsg.senderName.isNotEmpty) {
          eff['sender_name'] = prevMsg.senderName;
        }
      }
      if (!payload.containsKey('created_ms') &&
          !payload.containsKey('created_at_ms') &&
          prevMsg.createdAtMs > 0) {
        eff['created_ms'] = prevMsg.createdAtMs;
      }
      if (!isRealClientMsgId(payloadClientMsgId) &&
          isRealClientMsgId(prevMsg.clientMsgId)) {
        eff['client_msg_id'] = prevMsg.clientMsgId.trim();
      }
      if (payloadMsgUid.isEmpty && prevMsg.msgUid.trim().isNotEmpty) {
        eff['msg_uid'] = prevMsg.msgUid.trim();
      }
    }
  } else if (prevMsg != null &&
      ((!isRealClientMsgId(payloadClientMsgId) &&
              isRealClientMsgId(prevMsg.clientMsgId)) ||
          (payloadMsgUid.isEmpty && prevMsg.msgUid.trim().isNotEmpty))) {
    eff = Map<String, Object?>.of(payload);
    if (!isRealClientMsgId(payloadClientMsgId) &&
        isRealClientMsgId(prevMsg.clientMsgId)) {
      eff['client_msg_id'] = prevMsg.clientMsgId.trim();
    }
    if (payloadMsgUid.isEmpty && prevMsg.msgUid.trim().isNotEmpty) {
      eff['msg_uid'] = prevMsg.msgUid.trim();
    }
  }

  final String senderType = (eff['sender_type'] ?? '').toString().trim().toLowerCase();
  final bool isHandoff = SessionHandoffCard.isSessionHandoffPayload(eff);
  final bool isTurnTrace = isTurnTracePayload(eff);
  final bool isUser = !isHandoff &&
      !isTurnTrace &&
      (senderType == 'human' || senderType == 'user' || eff['is_user'] == true);
  final int turnId = (eff['turn_id'] as num?)?.toInt() ?? 0;
  final int createdMs = (eff['created_ms'] as num?)?.toInt() ??
      (eff['created_at_ms'] as num?)?.toInt() ??
      DateTime.now().millisecondsSinceEpoch;
  final String msgKind = (eff['msg_kind'] ?? '').toString().trim().toLowerCase();
  final Map<String, Object?>? cardMap =
      SessionHandoffCard.parseCardJsonMap(eff['card_json'] ?? eff['card']);
  final bool isSegment = eff['segment'] == true ||
      cardMap?['segment'] == true ||
      msgKind == 'segment' ||
      event == 'turn.segment';

  final String incomingMsgStatus = normalizeMsgStatus(eff['status'], fallback: 'done');
  final bool mismatchedLiveMsg = liveStream != null &&
      payloadMsgId > 0 &&
      ((liveStream.msgId > 0 && payloadMsgId != liveStream.msgId) ||
          liveStream.flushedMsgIds.contains(payloadMsgId));
  final bool settlesLiveStream = !isUser &&
      !isHandoff &&
      !isTurnTrace &&
      !isSegment &&
      !mismatchedLiveMsg &&
      incomingMsgStatus != 'streaming' &&
      liveStream != null &&
      sameBotForStream &&
      (turnId == 0 || liveStream.turnId == 0 || liveStream.turnId == turnId);
  final int? frozenElapsed = settlesLiveStream
      ? (liveStream.elapsedMs > 0
          ? liveStream.elapsedMs
          : (createdMs >= liveStream.startedAtMs && liveStream.startedAtMs > 0
              ? createdMs - liveStream.startedAtMs
              : null))
      : null;

  final bool hasExplicitState =
      payload.containsKey('queue_state') || payload.containsKey('status');
  ChatMessage parsedMsg = parseWireChatMessage(
    eff,
    fallbackConvId: convId,
    botDisplayName: botDisplayName,
    elapsedMs: frozenElapsed,
    thinkingSummary:
        settlesLiveStream && liveStream.thinkingText.isNotEmpty ? liveStream.thinkingText : null,
    processSteps: settlesLiveStream && liveStream.toolSteps.isNotEmpty
        ? liveStream.toolSteps.map((TurnToolStep s) => s.formattedLabel).toList()
        : const <String>[],
    fallbackBlocks: settlesLiveStream ? liveStream.blocks : const <StreamTimelineBlock>[],
    fallbackFinishedAtMs:
        settlesLiveStream && liveStream.finishedAtMs > 0 ? liveStream.finishedAtMs : 0,
  );
  if (prevMsg != null && !payload.containsKey('sender_name') && prevMsg.senderName.isNotEmpty) {
    parsedMsg = parsedMsg.copyWith(senderName: prevMsg.senderName);
  }
  ChatState next = reduceUpsertOrderedMessage(
    state,
    parsedMsg,
    explicitQueueState: hasExplicitState,
  );
  if (settlesLiveStream) {
    final Map<int, TurnStreamSnapshot> nextStreams =
        Map<int, TurnStreamSnapshot>.from(next.streamsByConv)..remove(convId);
    next = next.copyWith(streamsByConv: nextStreams);
  }
  return next;
}

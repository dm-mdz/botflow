import 'chat_models.dart';
import 'chat_stream_invariants.dart';

export 'chat_send_reducers.dart' show reduceSubmitDraftResponse;
export 'chat_stream_invariants.dart';

/// Normalizes C11 / wire `queue_state` (string or enum int 0..3) into canonical
/// `'SENT' | 'QUEUED' | 'DISPATCHED' | 'WITHDRAWN' | 'FAILED' | 'SENDING'`.
/// Explicitly decoupled from message lifecycle `msg_status` (`BF-623 S-1`).
String normalizeQueueState(Object? rawQueueState, [Object? rawStatus]) {
  String? tryStr(Object? v) {
    if (v is! String) return null;
    final String up = v.trim().toUpperCase();
    if (up == 'SENT' ||
        up == 'QUEUED' ||
        up == 'DISPATCHED' ||
        up == 'WITHDRAWN' ||
        up == 'FAILED' ||
        up == 'SENDING') {
      return up;
    }
    return null;
  }

  final String? fromQ = tryStr(rawQueueState);
  if (fromQ != null) return fromQ;

  if (rawQueueState is num) {
    final int code = rawQueueState.toInt();
    if (code == 1) return 'QUEUED';
    if (code == 2) return 'DISPATCHED';
    if (code == 3) return 'WITHDRAWN';
    return 'SENT';
  }

  final String? fromSt = tryStr(rawStatus);
  if (fromSt != null) return fromSt;

  return 'SENT';
}

/// Normalizes message lifecycle status into canonical
/// `'streaming' | 'done' | 'aborted' | 'interrupted' | 'error'` (`BF-623 S-1`).
String normalizeMsgStatus(Object? rawStatus, {String fallback = 'done'}) {
  if (rawStatus is String) {
    final String low = rawStatus.trim().toLowerCase();
    switch (low) {
      case 'streaming':
        return 'streaming';
      case 'done':
        return 'done';
      case 'aborted':
      case 'cancelled':
        return 'aborted';
      case 'interrupted':
        return 'interrupted';
      case 'error':
        return 'error';
    }
  }
  return fallback;
}

/// Returns true when [status] is a finalized lifecycle state that must never regress.
bool isTerminalMsgStatus(String status) {
  return status == 'done' ||
      status == 'aborted' ||
      status == 'interrupted' ||
      status == 'error';
}

/// Merges existing & incoming `msgStatus` with terminal anti-regression guard:
/// a finalized message (`done|aborted|interrupted|error`) never regresses back to `'streaming'`.
String mergeMsgStatus(String? existing, String? incoming) {
  final String? prev =
      (existing != null && existing.trim().isNotEmpty) ? normalizeMsgStatus(existing) : null;
  final String? next =
      (incoming != null && incoming.trim().isNotEmpty) ? normalizeMsgStatus(incoming) : null;
  if (prev != null && isTerminalMsgStatus(prev) && next == 'streaming') {
    return prev;
  }
  return next ?? prev ?? 'done';
}

/// Returns true when [message] is the authoritative single-source row backing [liveStream].
bool isMessageMatchedByLiveStream(
  ChatMessage message,
  TurnStreamSnapshot? liveStream,
) {
  if (liveStream == null || message.isUser || message.msgId <= 0) return false;
  if (liveStream.msgId > 0) {
    return message.msgId == liveStream.msgId &&
        (!liveStream.active || message.isStreamingStatus);
  }
  return message.isStreamingStatus &&
      (liveStream.turnId <= 0 ||
          message.turnId == null ||
          message.turnId == liveStream.turnId) &&
      (liveStream.botId <= 0 ||
          message.senderBotId <= 0 ||
          message.senderBotId == liveStream.botId);
}

/// Returns true when [liveStream] is already represented by a persisted
/// server-backed assistant message in [messages] (prevents duplicate live bubble).
bool isLiveStreamCoveredBySingleSource(
  List<ChatMessage> messages,
  TurnStreamSnapshot? liveStream,
) =>
    liveStream != null &&
    messages.any((ChatMessage m) => isMessageMatchedByLiveStream(m, liveStream));

/// Single-source `BF-623 S-1` stream sync: updates or creates the authoritative
/// `ChatMessage` in `messagesByConv[convId]` keyed by pre-created `msg_id > 0`.
ChatState? reduceSyncStreamSnapshotToSingleSourceMessage(
  ChatState state,
  int convId,
  TurnStreamSnapshot next, {
  int convSeq = 0,
  String botDisplayName = 'Bot',
}) {
  final List<ChatMessage> existingMsgs =
      state.messagesByConv[convId] ?? const <ChatMessage>[];
  int existingIdx = next.msgId > 0
      ? existingMsgs.indexWhere((ChatMessage m) => m.msgId == next.msgId)
      : -1;
  if (existingIdx < 0 && next.msgId <= 0) {
    existingIdx = existingMsgs.lastIndexWhere(
      (ChatMessage m) =>
          !m.isUser &&
          m.msgId > 0 &&
          m.isStreamingStatus &&
          !next.flushedMsgIds.contains(m.msgId) &&
          (next.turnId <= 0 || m.turnId == null || m.turnId == next.turnId) &&
          (next.botId <= 0 || m.senderBotId <= 0 || m.senderBotId == next.botId),
    );
  }
  final int effectiveMsgId =
      next.msgId > 0 ? next.msgId : (existingIdx >= 0 ? existingMsgs[existingIdx].msgId : 0);
  if (effectiveMsgId <= 0) {
    return null;
  }
  final TurnStreamSnapshot boundNext =
      next.msgId == effectiveMsgId ? next : next.copyWith(msgId: effectiveMsgId);
  final String incomingStatus = boundNext.active
      ? 'streaming'
      : normalizeMsgStatus(boundNext.phase, fallback: 'done');

  final ChatMessage target = existingIdx >= 0
      ? existingMsgs[existingIdx]
      : ChatMessage(
          convId: convId,
          convSeq: convSeq,
          msgId: effectiveMsgId,
          senderBotId: boundNext.botId,
          clientMsgId: 'srv_${convId}_$effectiveMsgId',
          senderName: botDisplayName,
          isUser: false,
          content: '',
          createdAtMs: boundNext.startedAtMs,
          turnId: boundNext.turnId > 0 ? boundNext.turnId : null,
          queueState: 'SENT',
          msgStatus: incomingStatus,
          status: incomingStatus,
          isStreaming: incomingStatus == 'streaming',
        );

  final String mergedStatus = mergeMsgStatus(target.msgStatus, incomingStatus);
  final bool stillStreaming = mergedStatus == 'streaming';
  final List<String> stepLabels = boundNext.toolSteps.isNotEmpty
      ? boundNext.toolSteps.map((TurnToolStep s) => s.formattedLabel).toList()
      : target.processSteps;
  final ChatMessage updated = target.copyWith(
    convSeq: convSeq > 0 ? convSeq : target.convSeq,
    senderBotId: boundNext.botId > 0 ? boundNext.botId : target.senderBotId,
    turnId: boundNext.turnId > 0 ? boundNext.turnId : target.turnId,
    content: boundNext.content.isNotEmpty ? boundNext.content : target.content,
    blocks: boundNext.blocks.isNotEmpty ? boundNext.blocks : target.blocks,
    thinkingSummary: boundNext.thinkingText.isNotEmpty
        ? boundNext.thinkingText
        : target.thinkingSummary,
    processSteps: stepLabels,
    elapsedMs: boundNext.elapsedMs > 0 ? boundNext.elapsedMs : target.elapsedMs,
    finishedAtMs: boundNext.finishedAtMs > 0 ? boundNext.finishedAtMs : target.finishedAtMs,
    msgStatus: mergedStatus,
    status: mergedStatus,
    isStreaming: stillStreaming,
  );

  List<ChatMessage> nextList = List<ChatMessage>.from(existingMsgs);
  if (existingIdx >= 0) {
    nextList[existingIdx] = updated;
  } else {
    nextList.add(updated);
  }
  if (stillStreaming) {
    nextList = finalizeSupersededStreamingMessages(nextList, keepMsgId: effectiveMsgId, keepTurnId: boundNext.turnId > 0 ? boundNext.turnId : null, nowMs: boundNext.startedAtMs);
    if (boundNext.flushedMsgIds.isNotEmpty) {
      nextList = nextList.map((ChatMessage m) {
        if (!m.isUser && m.isStreamingStatus && m.msgId != effectiveMsgId && boundNext.flushedMsgIds.contains(m.msgId)) {
          return m.copyWith(isStreaming: false, msgStatus: 'done', status: 'done');
        }
        return m;
      }).toList();
    }
  } else {
    nextList.removeWhere((ChatMessage m) => !m.isUser && m.msgId <= 0 && m.isStreamingStatus && (boundNext.turnId <= 0 || m.turnId == null || m.turnId == boundNext.turnId));
  }
  nextList.sort(compareOrderedMessages);

  final Map<int, List<ChatMessage>> nextMsgMap =
      Map<int, List<ChatMessage>>.from(state.messagesByConv)..[convId] = nextList;
  final Map<int, TurnStreamSnapshot> nextStreams =
      Map<int, TurnStreamSnapshot>.from(state.streamsByConv);
  if (stillStreaming) {
    nextStreams[convId] = boundNext;
  } else {
    nextStreams.remove(convId);
  }
  return state.copyWith(messagesByConv: nextMsgMap, streamsByConv: nextStreams);
}

/// Returns true when [cid] is a real client-assigned idempotency key (ignoring
/// parser-synthesized `'srv_*'` fallback keys so they never falsely match or
/// block 60s optimistic fallback on older cores — `BF-685 P0-3`).
bool isRealClientMsgId(String cid) {
  final String s = cid.trim();
  return s.isNotEmpty && !s.startsWith('srv_');
}

/// Pure strong-identity message equivalence (`BF-685 P0-A`):
/// checks trimmed `msgUid` and real `clientMsgId` BEFORE positive `msgId`
/// conflict so Follower (`F_id`) vs Primary (`P_id`) rows collapse to 1 bubble.
bool isSameOrderedMessage(ChatMessage a, ChatMessage b) {
  final String aUid = a.msgUid.trim();
  final String bUid = b.msgUid.trim();
  if (aUid.isNotEmpty && aUid == bUid) return true;
  if (isRealClientMsgId(a.clientMsgId) &&
      isRealClientMsgId(b.clientMsgId) &&
      a.clientMsgId.trim() == b.clientMsgId.trim()) {
    return true;
  }
  if (a.msgId > 0 && b.msgId > 0 && a.msgId != b.msgId) return false;
  return (a.msgId > 0 && a.msgId == b.msgId) ||
      (a.convSeq > 0 && a.convSeq == b.convSeq);
}

const int kOptimisticUserFallbackWindowMs = 60000;

/// Strictly 1-directional FIFO max-1 fallback (`BF-685 P0-1`):
/// matches an incoming persisted server user row (`msgId > 0`) to at most ONE
/// oldest unpersisted optimistic stub (`msgId <= 0 && convSeq <= 0`) within 60s
/// with valid timestamps and a newer-seq guard. NEVER folds incoming `msgId <= 0`
/// into an already-persisted row (so consecutive `"ok"` / `"ok"` never collapse).
int findMatchingOptimisticStubIndexForServerUser(
  List<ChatMessage> existingList,
  ChatMessage incomingServerMsg, {
  int? nowMs,
}) {
  if (incomingServerMsg.msgId <= 0 ||
      !incomingServerMsg.isUser ||
      incomingServerMsg.queueState == 'WITHDRAWN') {
    return -1;
  }
  final bool srvHasRealCid = isRealClientMsgId(incomingServerMsg.clientMsgId);
  final String srvCid = incomingServerMsg.clientMsgId.trim();
  final String srvText = incomingServerMsg.content.trim();
  final int srvAtts = incomingServerMsg.attachments.length;
  final int refMs = incomingServerMsg.createdAtMs > 0
      ? incomingServerMsg.createdAtMs
      : (nowMs ?? DateTime.now().millisecondsSinceEpoch);

  if (incomingServerMsg.convSeq > 0) {
    int maxPersistedSeq = 0;
    for (int i = 0; i < existingList.length; i += 1) {
      final ChatMessage m = existingList[i];
      if (m.convId > 0 &&
          incomingServerMsg.convId > 0 &&
          m.convId != incomingServerMsg.convId) {
        continue;
      }
      if (m.msgId > 0 &&
          m.convSeq > 0 &&
          !(!m.isUser && m.isStreamingStatus) &&
          m.convSeq > maxPersistedSeq) {
        maxPersistedSeq = m.convSeq;
      }
    }
    if (incomingServerMsg.convSeq <= maxPersistedSeq) {
      return -1;
    }
  }

  int bestIdx = -1;
  int bestCreatedMs = 0x7fffffffffffffff;
  for (int i = 0; i < existingList.length; i += 1) {
    final ChatMessage cand = existingList[i];
    if (cand.msgId > 0 ||
        cand.convSeq > 0 ||
        !cand.isUser ||
        cand.queueState == 'WITHDRAWN') {
      continue;
    }
    if (cand.convId > 0 &&
        incomingServerMsg.convId > 0 &&
        cand.convId != incomingServerMsg.convId) {
      continue;
    }
    if (srvHasRealCid &&
        isRealClientMsgId(cand.clientMsgId) &&
        cand.clientMsgId.trim() != srvCid) {
      continue;
    }
    if (cand.content.trim() != srvText) continue;
    if (srvText.isEmpty && (srvAtts == 0 || cand.attachments.length != srvAtts)) {
      continue;
    }
    if (cand.createdAtMs <= 0 ||
        (refMs - cand.createdAtMs).abs() > kOptimisticUserFallbackWindowMs) {
      continue;
    }
    if (cand.createdAtMs < bestCreatedMs) {
      bestCreatedMs = cand.createdAtMs;
      bestIdx = i;
    }
  }
  return bestIdx;
}

/// Evicts oldest unprotected cold conversations when count exceeds [maxCold] (`BF-684`).
Map<int, List<ChatMessage>> pruneColdConvHistoryMap(
  Map<int, List<ChatMessage>> map, {
  int maxCold = 20,
  required Set<int> protectedConvIds,
  required List<int> lruOrder,
}) {
  if (maxCold < 0 || map.length <= maxCold) return map;
  final List<int> coldKeys = map.keys
      .where((int id) => !protectedConvIds.contains(id))
      .toList();
  if (coldKeys.length <= maxCold) return map;
  final Map<int, int> rankById = <int, int>{
    for (int i = 0; i < lruOrder.length; i += 1) lruOrder[i]: i,
  };
  coldKeys.sort((int a, int b) {
    final int ra = rankById[a] ?? -1;
    final int rb = rankById[b] ?? -1;
    if (ra != rb) return ra.compareTo(rb);
    return a.compareTo(b);
  });
  final int evictCount = coldKeys.length - maxCold;
  final Map<int, List<ChatMessage>> next =
      Map<int, List<ChatMessage>>.from(map);
  for (int i = 0; i < evictCount; i += 1) {
    next.remove(coldKeys[i]);
  }
  return next;
}

/// Deterministic 4-bucket single-conversation ordering (`BF-266 + BF-653 + BF-685 P0-B`):
/// - Bucket 0: settled sequenced non-QUEUED/non-SENDING items & steered user bubbles.
/// - Bucket 1: unsequenced non-QUEUED optimistic user bubbles (incl. `SENDING`),
///   strictly ABOVE streaming assistant bubbles.
/// - Bucket 2: active streaming assistant bubble (`!isUser && isStreamingStatus`) &
///   sequenced in-flight `SENDING` user messages (ordered by `convSeq ASC` relative
///   to active streaming rows so newer sends stay after earlier streaming turns).
/// - Bucket 3: `QUEUED` items (checked FIRST, even when `convSeq > 0`) & other unsequenced rows.
/// Compared by a total-preorder 7-tuple `(bucket, hasSeq, convSeq, hasId, msgId, cid, msgId)`.
int _orderedMessageBucket(ChatMessage m) {
  if (m.queueState == 'QUEUED') return 3;
  if (m.isUser && m.steered && m.queueState != 'WITHDRAWN') return 0;
  if (m.isUser && m.queueState == 'SENDING' && m.convSeq > 0) return 2;
  if (m.convSeq > 0 && !(!m.isUser && m.isStreamingStatus)) return 0;
  if (m.isUser && m.convSeq <= 0 && m.queueState != 'WITHDRAWN') return 1;
  if (!m.isUser && m.isStreamingStatus) return 2;
  return 3;
}

int compareOrderedMessages(ChatMessage a, ChatMessage b) {
  final int bucketCmp = _orderedMessageBucket(a).compareTo(_orderedMessageBucket(b));
  if (bucketCmp != 0) return bucketCmp;
  final bool aSeq = a.convSeq > 0;
  final bool bSeq = b.convSeq > 0;
  if (aSeq != bSeq) return aSeq ? -1 : 1;
  if (aSeq && a.convSeq != b.convSeq) return a.convSeq.compareTo(b.convSeq);
  final bool aId = a.msgId > 0;
  final bool bId = b.msgId > 0;
  if (aId != bId) return aId ? -1 : 1;
  if (aId && a.msgId != b.msgId) return a.msgId.compareTo(b.msgId);
  final int cidCmp = a.clientMsgId.trim().compareTo(b.clientMsgId.trim());
  if (cidCmp != 0) return cidCmp;
  return a.msgId.compareTo(b.msgId);
}

/// Monotonic queue-state reconciliation preventing stale/default RPC replies from
/// clobbering authoritative `QUEUED` / `DISPATCHED` / `WITHDRAWN` transitions.
String reconcileQueueState(
  String? prev,
  String incoming, {
  bool explicit = true,
  int? incomingFedTurnId,
}) {
  if (prev == null || prev.isEmpty) return incoming;
  if (prev == 'WITHDRAWN' || incoming == 'WITHDRAWN') return 'WITHDRAWN';
  if (!explicit) {
    if (incomingFedTurnId != null && incomingFedTurnId > 0) return 'DISPATCHED';
    return prev;
  }
  if (prev == 'DISPATCHED' && incoming == 'QUEUED') return 'DISPATCHED';
  return incoming;
}

/// Deduplicates attachments across consecutively queued messages (BF-265)
/// by `sha256` -> `attachmentId` -> `path` -> `(fileName|sizeBytes|mimeType)`.
List<ChatAttachmentRef> dedupChatAttachments(
  Iterable<List<ChatAttachmentRef>> lists,
) {
  final List<ChatAttachmentRef> out = <ChatAttachmentRef>[];
  final Set<String> seenSha = <String>{};
  final Set<String> seenId = <String>{};
  final Set<String> seenPath = <String>{};
  final Set<String> seenMeta = <String>{};

  for (final List<ChatAttachmentRef> list in lists) {
    for (final ChatAttachmentRef att in list) {
      final String sha = att.sha256.trim();
      final String aid = att.attachmentId.trim();
      final String path = att.path.trim();
      final String meta = '${att.fileName}|${att.sizeBytes}|${att.mimeType}';
      if ((sha.isNotEmpty && seenSha.contains(sha)) ||
          (aid.isNotEmpty && seenId.contains(aid)) ||
          (path.isNotEmpty && seenPath.contains(path)) ||
          (sha.isEmpty && aid.isEmpty && path.isEmpty && seenMeta.contains(meta))) {
        continue;
      }
      if (sha.isNotEmpty) seenSha.add(sha);
      if (aid.isNotEmpty) seenId.add(aid);
      if (path.isNotEmpty) seenPath.add(path);
      seenMeta.add(meta);
      out.add(att);
    }
  }
  return List<ChatAttachmentRef>.unmodifiable(out);
}

/// Walks backwards from [index] skipping `turn_trace`, `session_handoff`, and
/// `WITHDRAWN` items so single-quote adjacency ignores process dividers (`BF-554`).
ChatMessage? resolvePrevSemanticMessage(List<ChatMessage> messages, int index) {
  for (int i = index - 1; i >= 0; i -= 1) {
    final ChatMessage candidate = messages[i];
    if (candidate.isTurnTrace ||
        candidate.isSessionHandoff ||
        candidate.queueState == 'WITHDRAWN') {
      continue;
    }
    return candidate;
  }
  return null;
}

/// Pure reducer: upserts one message strictly by `convSeq ASC` and projects `queuedByConv`.
ChatState reduceUpsertOrderedMessage(
  ChatState state,
  ChatMessage incoming, {
  bool explicitQueueState = true,
  bool fromHistorySnapshot = false,
  TurnStreamSnapshot? activeStream,
}) {
  final Map<int, List<ChatMessage>> map =
      Map<int, List<ChatMessage>>.from(state.messagesByConv);
  final List<ChatMessage> list = List<ChatMessage>.from(
    map[incoming.convId] ?? const <ChatMessage>[],
  );
  if (!incoming.isUser && incoming.msgId > 0) {
    list.removeWhere(
      (ChatMessage m) =>
          !m.isUser &&
          m.msgId <= 0 &&
          m.isStreamingStatus &&
          (incoming.turnId == null ||
              incoming.turnId! <= 0 ||
              m.turnId == null ||
              m.turnId == incoming.turnId),
    );
  }
  final List<ChatMessage> rest = <ChatMessage>[];
  final List<ChatMessage> matches = <ChatMessage>[];
  for (final ChatMessage m in list) {
    if (isSameOrderedMessage(m, incoming)) {
      matches.add(m);
    } else {
      rest.add(m);
    }
  }
  // Transitive closure strictly for strong-identity matches (NEVER optimistic fallback).
  if (matches.isNotEmpty) {
    bool grew = true;
    while (grew) {
      grew = false;
      for (int i = rest.length - 1; i >= 0; i -= 1) {
        if (matches.any((ChatMessage m) => isSameOrderedMessage(rest[i], m))) {
          matches.add(rest.removeAt(i));
          grew = true;
        }
      }
    }
  } else if (incoming.msgId > 0) {
    // Strictly 1-directional FIFO max-1 fallback for older cores omitting client_msg_id.
    final int optIdx = findMatchingOptimisticStubIndexForServerUser(rest, incoming);
    if (optIdx >= 0) {
      matches.add(rest.removeAt(optIdx));
    }
  }

  ChatMessage merged = incoming;
  if (matches.isNotEmpty) {
    if (matches.length > 1) {
      matches.sort((ChatMessage a, ChatMessage b) {
        final int pCmp = (a.msgId > 0 ? 1 : 0).compareTo(b.msgId > 0 ? 1 : 0);
        return pCmp != 0 ? pCmp : compareOrderedMessages(a, b);
      });
    }
    for (final ChatMessage prev in matches) {
      final int? nextFedTurn =
          (merged.fedTurnId != null && merged.fedTurnId! > 0)
              ? merged.fedTurnId
              : prev.fedTurnId;
      final String nextQState = reconcileQueueState(
        prev.queueState,
        merged.queueState,
        explicit: explicitQueueState,
        incomingFedTurnId: nextFedTurn,
      );
      final fresh = reconcileSameMessageFreshness(prev, merged, fromHistorySnapshot: fromHistorySnapshot, activeStream: activeStream);
      final String mergedUid = merged.msgUid.trim().isNotEmpty ? merged.msgUid.trim() : prev.msgUid.trim();
      final String mergedCid = isRealClientMsgId(merged.clientMsgId)
          ? merged.clientMsgId.trim()
          : (isRealClientMsgId(prev.clientMsgId)
              ? prev.clientMsgId.trim()
              : (merged.clientMsgId.trim().isNotEmpty ? merged.clientMsgId.trim() : prev.clientMsgId.trim()));
      merged = merged.copyWith(
        convSeq: merged.convSeq > 0 ? merged.convSeq : prev.convSeq,
        clientMsgId: mergedCid,
        msgUid: mergedUid,
        createdAtMs: merged.createdAtMs > 0 ? merged.createdAtMs : prev.createdAtMs,
        msgId: merged.msgId > 0 ? merged.msgId : prev.msgId,
        senderBotId: merged.senderBotId > 0 ? merged.senderBotId : prev.senderBotId,
        msgKind: merged.msgKind.isNotEmpty ? merged.msgKind : prev.msgKind,
        handoffCard: merged.handoffCard ?? prev.handoffCard,
        blocks: fresh.blocks,
        finishedAtMs: fresh.finishedAtMs,
        content: fresh.content,
        attachments: merged.attachments.isNotEmpty ? merged.attachments : prev.attachments,
        replyToSeq: merged.replyToSeq ?? prev.replyToSeq,
        replyToMsgId: merged.replyToMsgId ?? prev.replyToMsgId,
        turnId: merged.turnId ?? prev.turnId,
        fedTurnId: nextFedTurn,
        queueState: nextQState,
        msgStatus: fresh.msgStatus,
        status: fresh.msgStatus,
        isStreaming: fresh.msgStatus == 'streaming',
        thinkingSummary: fresh.thinkingSummary,
        processSteps: fresh.processSteps,
        elapsedMs: fresh.elapsedMs,
        steered: merged.steered || prev.steered,
        isSystem: merged.isSystem || prev.isSystem,
        fedMsgIds: merged.fedMsgIds.isNotEmpty ? merged.fedMsgIds : prev.fedMsgIds,
        traceStepCount: merged.traceStepCount > 0 ? merged.traceStepCount : prev.traceStepCount,
        traceThinkingMs: merged.traceThinkingMs > 0 ? merged.traceThinkingMs : prev.traceThinkingMs,
      );
    }
  }
  finalizeSupersededByIncomingInPlace(rest, merged);
  rest.add(merged);
  rest.sort(compareOrderedMessages);
  map[incoming.convId] = rest;

  final Map<int, List<QueuedMessage>> qMap =
      Map<int, List<QueuedMessage>>.from(state.queuedByConv);
  final List<QueuedMessage> unmatchedQueued =
      (qMap[incoming.convId] ?? const <QueuedMessage>[])
          .where(
            (QueuedMessage q) =>
                q.msgId <= 0 &&
                !rest.any((ChatMessage m) => m.clientMsgId == q.clientMsgId),
          )
          .toList();
  final List<QueuedMessage> serverQueued = rest
      .where((ChatMessage m) => m.queueState == 'QUEUED')
      .map(
        (ChatMessage m) => QueuedMessage(
          queueId: m.msgId > 0 ? 'msg_${m.msgId}' : m.clientMsgId,
          convId: m.convId,
          clientMsgId: m.clientMsgId,
          text: m.content,
          enqueuedAtMs: m.createdAtMs,
          msgId: m.msgId,
          convSeq: m.convSeq,
          attachments: m.attachments,
        ),
      )
      .toList();
  qMap[incoming.convId] = <QueuedMessage>[...serverQueued, ...unmatchedQueued];
  return state.copyWith(messagesByConv: map, queuedByConv: qMap);
}

/// Pure reducer: applies C11 `msg_dispatched` batch transition atomically.
ChatState reduceDispatchedBatch(
  ChatState state,
  int convId,
  Set<int> fedMsgIds,
  int fedTurnId,
) {
  final Map<int, List<ChatMessage>> nextMsgMap =
      Map<int, List<ChatMessage>>.from(state.messagesByConv);
  final List<ChatMessage> curMsgs =
      List<ChatMessage>.from(nextMsgMap[convId] ?? const <ChatMessage>[]);
  for (int i = 0; i < curMsgs.length; i += 1) {
    final ChatMessage m = curMsgs[i];
    if (fedMsgIds.contains(m.msgId) && m.queueState != 'WITHDRAWN') {
      curMsgs[i] = m.copyWith(
        queueState: 'DISPATCHED',
        fedTurnId: fedTurnId > 0 ? fedTurnId : m.fedTurnId,
      );
    }
  }
  curMsgs.sort(compareOrderedMessages);
  nextMsgMap[convId] = curMsgs;

  final Map<int, List<QueuedMessage>> nextQMap =
      Map<int, List<QueuedMessage>>.from(state.queuedByConv);
  final List<QueuedMessage> curQ =
      List<QueuedMessage>.from(nextQMap[convId] ?? const <QueuedMessage>[])
        ..removeWhere((QueuedMessage q) => q.msgId > 0 && fedMsgIds.contains(q.msgId));
  nextQMap[convId] = curQ;
  return state.copyWith(messagesByConv: nextMsgMap, queuedByConv: nextQMap);
}

/// Pure reducer: applies authoritative server `msg_requeued` rollback (`BF-661`),
/// intentionally bypassing `reconcileQueueState`'s monotonic lock to restore
/// `DISPATCHED` -> `QUEUED` and project rolled-back items into `queuedByConv`.
ChatState reduceRequeuedBatch(
  ChatState state,
  int convId,
  Set<int> requeuedMsgIds,
) {
  if (convId <= 0 || requeuedMsgIds.isEmpty) {
    return state;
  }
  final Map<int, List<ChatMessage>> nextMsgMap =
      Map<int, List<ChatMessage>>.from(state.messagesByConv);
  final List<ChatMessage> curMsgs =
      List<ChatMessage>.from(nextMsgMap[convId] ?? const <ChatMessage>[]);
  bool changed = false;
  for (int i = 0; i < curMsgs.length; i += 1) {
    final ChatMessage m = curMsgs[i];
    if (requeuedMsgIds.contains(m.msgId) && m.queueState != 'WITHDRAWN') {
      curMsgs[i] = m.copyWith(
        queueState: 'QUEUED',
        fedTurnId: 0,
        steered: false,
      );
      changed = true;
    }
  }
  if (!changed) {
    return state;
  }
  curMsgs.sort(compareOrderedMessages);
  nextMsgMap[convId] = curMsgs;

  final Map<int, List<QueuedMessage>> nextQMap =
      Map<int, List<QueuedMessage>>.from(state.queuedByConv);
  final List<QueuedMessage> unmatchedLocal =
      (nextQMap[convId] ?? const <QueuedMessage>[])
          .where(
            (QueuedMessage q) =>
                q.msgId <= 0 &&
                !curMsgs.any((ChatMessage m) => m.clientMsgId == q.clientMsgId),
          )
          .toList();
  final List<QueuedMessage> serverQueued = curMsgs
      .where((ChatMessage m) => m.queueState == 'QUEUED')
      .map(
        (ChatMessage m) => QueuedMessage(
          queueId: m.msgId > 0 ? 'msg_${m.msgId}' : m.clientMsgId,
          convId: m.convId,
          clientMsgId: m.clientMsgId,
          text: m.content,
          enqueuedAtMs: m.createdAtMs,
          msgId: m.msgId,
          convSeq: m.convSeq,
          attachments: m.attachments,
        ),
      )
      .toList();
  nextQMap[convId] = <QueuedMessage>[...serverQueued, ...unmatchedLocal];
  return state.copyWith(messagesByConv: nextMsgMap, queuedByConv: nextQMap);
}

/// Pure reducer: marks a message `WITHDRAWN` and removes it from `queuedByConv`.
ChatState reduceMarkWithdrawn(ChatState state, int convId, int msgId) {
  final Map<int, List<ChatMessage>> nextMsgMap =
      Map<int, List<ChatMessage>>.from(state.messagesByConv);
  final List<ChatMessage> curMsgs =
      List<ChatMessage>.from(nextMsgMap[convId] ?? const <ChatMessage>[]);
  for (int i = 0; i < curMsgs.length; i += 1) {
    if (curMsgs[i].msgId == msgId) {
      curMsgs[i] = curMsgs[i].copyWith(queueState: 'WITHDRAWN');
    }
  }
  nextMsgMap[convId] = curMsgs;

  final Map<int, List<QueuedMessage>> nextQMap =
      Map<int, List<QueuedMessage>>.from(state.queuedByConv);
  final List<QueuedMessage> curQ =
      List<QueuedMessage>.from(nextQMap[convId] ?? const <QueuedMessage>[])
        ..removeWhere((QueuedMessage q) => q.msgId == msgId || q.queueId == '$msgId');
  nextQMap[convId] = curQ;
  return state.copyWith(messagesByConv: nextMsgMap, queuedByConv: nextQMap);
}

/// Pure reducer: restores withdrawn text + attachments back into composer draft.
ChatState reduceRestoreWithdrawnToDraft(
  ChatState state,
  int convId,
  String restoreText,
  List<ChatAttachmentRef> attachments, {
  Map<int, List<QueuedMessage>>? queuedByConv,
}) {
  final Map<int, String> nextDrafts = Map<int, String>.from(state.draftsByConv);
  final String existingDraft = (nextDrafts[convId] ?? '').trim();
  final String clean = restoreText.trim();
  if (clean.isNotEmpty) {
    nextDrafts[convId] = existingDraft.isEmpty ? clean : '$clean\n$existingDraft';
  }
  final Map<int, List<ChatAttachmentRef>> nextAtts =
      Map<int, List<ChatAttachmentRef>>.from(state.pendingAttachmentsByConv);
  if (attachments.isNotEmpty) {
    nextAtts[convId] = dedupChatAttachments(<List<ChatAttachmentRef>>[
      attachments,
      nextAtts[convId] ?? const <ChatAttachmentRef>[],
    ]);
  }
  return state.copyWith(
    queuedByConv: queuedByConv ?? state.queuedByConv,
    draftsByConv: nextDrafts,
    pendingAttachmentsByConv: nextAtts,
    lastWithdrawNotice: '已撤回排队消息并回填到输入框',
  );
}

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/primary_connector.dart';
import 'bot_perspective_helper.dart';
import 'chat_models.dart';
import 'chat_ordered_pipe.dart';
import 'chat_push_helpers.dart';
import 'chat_queue_helpers.dart';
import 'chat_rpc_ops.dart';
import 'chat_stream_batcher.dart';
import 'chat_telemetry_helpers.dart';
import 'chat_visibility_gate.dart';

export 'bot_perspective_helper.dart';
export 'chat_models.dart';
export 'chat_ordered_pipe.dart';
export 'chat_queue_helpers.dart';
export 'chat_stream_batcher.dart';
export 'chat_visibility_gate.dart';

class ChatNotifier extends StateNotifier<ChatState> {
  ChatNotifier(
    super.initial, {
    PortableRpcClient? rpc,
    this.onPrimaryUnreachable,
  }) : _rpc = rpc {
    _streamBatcher = ChatStreamFrameBatcher(
      onFlushBatch: _applyTurnStreamPushNow,
    );
  }

  static const int maxAttachmentsPerMessage = 10;
  static const int maxColdConvs = 20;

  final PortableRpcClient? _rpc;
  final void Function()? onPrimaryUnreachable;
  late final ChatStreamFrameBatcher _streamBatcher;
  final Map<int, int> _lastHeartbeatMsByConv = <int, int>{};
  final Map<int, int> _pushEpochByConv = <int, int>{};
  final Set<int> _promotingMsgIds = <int>{};
  final List<int> _convLruOrder = <int>[];
  int _localMsgCounter = 1;

  int pushEpochForConv(int convId) => _pushEpochByConv[convId] ?? 0;
  Map<int, int> snapshotPushEpochs() => Map<int, int>.of(_pushEpochByConv);
  TurnStreamSnapshot? liveStreamForConv(int convId) => state.streamsByConv[convId];

  void _bumpPushEpoch(int convId) {
    if (convId > 0) _pushEpochByConv[convId] = (_pushEpochByConv[convId] ?? 0) + 1;
  }

  void _touchConvLru(int convId) {
    if (convId <= 0) return;
    _convLruOrder.remove(convId);
    _convLruOrder.add(convId);
  }

  ChatState _pruneColdConvs(ChatState next) {
    if (next.messagesByConv.length <= maxColdConvs) return next;
    final Set<int> protected = <int>{};
    if (next.activeConvId > 0) protected.add(next.activeConvId);
    next.streamsByConv.forEach((int id, TurnStreamSnapshot s) {
      if (s.active) protected.add(id);
    });
    next.queuedByConv.forEach((int id, List<QueuedMessage> q) {
      if (q.isNotEmpty) protected.add(id);
    });
    next.messagesByConv.forEach((int id, List<ChatMessage> list) {
      if (list.any((ChatMessage m) =>
          m.queueState == 'QUEUED' || m.queueState == 'SENDING')) {
        protected.add(id);
      }
    });
    next.draftsByConv.forEach((int id, String draft) {
      if (draft.trim().isNotEmpty) protected.add(id);
    });
    next.pendingAttachmentsByConv.forEach((int id, List<ChatAttachmentRef> atts) {
      if (atts.isNotEmpty) protected.add(id);
    });
    final Map<int, List<ChatMessage>> pruned = pruneColdConvHistoryMap(
      next.messagesByConv,
      maxCold: maxColdConvs,
      protectedConvIds: protected,
      lruOrder: _convLruOrder,
    );
    if (identical(pruned, next.messagesByConv)) return next;
    _convLruOrder.removeWhere((int id) => !pruned.containsKey(id));
    // The message reducer projects an empty queue even for ordinary messages.
    // Do not retain a map entry per evicted conversation on long sessions.
    final Map<int, List<QueuedMessage>> queues =
        Map<int, List<QueuedMessage>>.from(next.queuedByConv)
          ..removeWhere((int id, List<QueuedMessage> queue) =>
              queue.isEmpty && !pruned.containsKey(id));
    return next.copyWith(messagesByConv: pruned, queuedByConv: queues);
  }

  bool isPromotingMsg(int msgId) => _promotingMsgIds.contains(msgId);

  int? lastHeartbeatMsFor(int convId) => _lastHeartbeatMsByConv[convId];

  /// Refreshes liveness timestamp for an active stream without mutating content/blocks.
  bool touchActiveStreamHeartbeat(int convId, {int turnId = 0, int? nowMs}) {
    final TurnStreamSnapshot? cur = state.streamsByConv[convId];
    if (cur == null || !cur.active) return false;
    if (turnId > 0 && cur.turnId > 0 && cur.turnId != turnId) return false;
    _lastHeartbeatMsByConv[convId] = nowMs ?? DateTime.now().millisecondsSinceEpoch;
    return true;
  }

  /// Refreshes active stream heartbeats matched by `botId` (+ optional `activeConvId`/`activeTurnId`).
  int touchActiveStreamHeartbeatForBot({
    required int botId,
    int? activeConvId,
    int? activeTurnId,
    int? nowMs,
  }) {
    final List<int> matched = findActiveConvIdsForBotHeartbeat(
      state.streamsByConv,
      botId: botId,
      activeConvId: activeConvId,
      activeTurnId: activeTurnId,
    );
    if (matched.isEmpty) return 0;
    final int ts = nowMs ?? DateTime.now().millisecondsSinceEpoch;
    for (final int convId in matched) {
      _lastHeartbeatMsByConv[convId] = ts;
    }
    return matched.length;
  }

  /// Flushes any frame-batched stream deltas synchronously (`BF-497`).
  void flushPendingStreamDeltas([int? convId]) {
    if (convId != null && convId > 0) {
      _streamBatcher.flushConv(convId);
    } else {
      _streamBatcher.flushAll();
    }
  }

  @override
  void dispose() {
    _streamBatcher.dispose();
    super.dispose();
  }

  int get activeConvId => state.activeConvId;

  bool hasMessagesFor(int convId) => state.messagesFor(convId).isNotEmpty;

  bool hasActiveStreamFor(int convId) =>
      state.streamsByConv[convId]?.active == true;

  void selectConversation(int convId) {
    state = state.copyWith(activeConvId: convId, clearWithdrawNotice: true, clearSendError: true);
  }

  void clearStreamingPlaceholder(int convId) {
    final ChatState next = reduceClearStreamingPlaceholder(state, convId);
    if (!identical(next, state)) {
      state = next;
    }
  }

  /// Drops ephemeral live stream state for non-visible background conversations (#23309).
  void clearBackgroundStreamIfAny(int convId) {
    if (convId <= 0) return;
    _streamBatcher.flushConv(convId);
    _lastHeartbeatMsByConv.remove(convId);
    if (!state.streamsByConv.containsKey(convId)) return;
    state = state.copyWith(
      streamsByConv: Map<int, TurnStreamSnapshot>.from(state.streamsByConv)..remove(convId),
    );
  }

  void clearBackgroundStreamsExcept(int visibleConvId) =>
      clearBackgroundStreamsExceptSet(visibleConvId > 0 ? <int>{visibleConvId} : const <int>{});

  void clearBackgroundStreamsExceptSet(Set<int> visibleConvIds) {
    final List<int> stale = state.streamsByConv.keys
        .where((int id) => !visibleConvIds.contains(id))
        .toList(growable: false);
    if (stale.isEmpty) return;
    final Map<int, TurnStreamSnapshot> next = Map<int, TurnStreamSnapshot>.from(state.streamsByConv);
    for (final int id in stale) {
      _streamBatcher.flushConv(id);
      _lastHeartbeatMsByConv.remove(id);
      next.remove(id);
    }
    state = state.copyWith(streamsByConv: next);
  }

  void setDraft(int convId, String text) {
    final Map<int, String> next = Map<int, String>.from(state.draftsByConv)..[convId] = text;
    state = state.copyWith(draftsByConv: next, clearSendError: true);
  }

  void setReplyTarget(int convId, ChatMessage? target) {
    final Map<int, ChatMessage> next = Map<int, ChatMessage>.from(state.replyTargetByConv);
    if (target == null) {
      next.remove(convId);
    } else {
      next[convId] = target;
    }
    state = state.copyWith(replyTargetByConv: next);
  }

  void clearSendError() => state = state.copyWith(clearSendError: true);

  bool addDraftAttachment(int convId, ChatAttachmentRef attachment) {
    final List<ChatAttachmentRef> current = state.pendingAttachmentsFor(convId);
    if (current.length >= maxAttachmentsPerMessage) {
      state = state.copyWith(lastSendError: '单条消息最多附加 $maxAttachmentsPerMessage 个附件，已保留当前草稿');
      return false;
    }
    final Map<int, List<ChatAttachmentRef>> next = Map<int, List<ChatAttachmentRef>>.from(state.pendingAttachmentsByConv)
      ..[convId] = <ChatAttachmentRef>[...current, attachment];
    state = state.copyWith(pendingAttachmentsByConv: next, clearSendError: true);
    return true;
  }

  void removeDraftAttachment(int convId, String attachmentId) {
    final Map<int, List<ChatAttachmentRef>> next = Map<int, List<ChatAttachmentRef>>.from(state.pendingAttachmentsByConv);
    next[convId] = (next[convId] ?? const <ChatAttachmentRef>[])
        .where((ChatAttachmentRef a) => a.attachmentId != attachmentId)
        .toList();
    state = state.copyWith(pendingAttachmentsByConv: next);
  }

  /// Consumes C11 `BF_TOPIC_TURN_STREAM` (topic=5) phase, delta, thinking, tool_step,
  /// compaction, and terminal (`done` / `error` / `cancelled`) events. Freezes
  /// `elapsedMs` immediately upon any terminal event so UI timers stop on the exact frame.
  void applyTurnStreamPush(Map<String, Object?> payload, {int? nowMs}) {
    final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
    if (convId <= 0) return;
    final int ts = nowMs ?? DateTime.now().millisecondsSinceEpoch;
    if (isTurnStreamHeartbeatPayload(payload)) {
      final int turnId = (payload['turn_id'] as num?)?.toInt() ?? (payload['turnId'] as num?)?.toInt() ?? 0;
      touchActiveStreamHeartbeat(convId, turnId: turnId, nowMs: ts);
      return;
    }
    _bumpPushEpoch(convId);
    final String kind = (payload['kind'] ?? '').toString().trim().toLowerCase();
    if ((kind == 'delta' || kind == 'text' || kind == 'thinking') &&
        _streamBatcher.enqueueOrFlush(convId: convId, kind: kind, payload: payload, nowMs: ts)) {
      return;
    }
    _streamBatcher.flushConv(convId);
    _applyTurnStreamPushNow(payload, ts);
  }

  ChatState _applyFallbackStreamSnapshot(
    ChatState base,
    int convId,
    TurnStreamSnapshot snap,
    int ts,
  ) {
    ChatState nextState = base;
    if (snap.active && (snap.turnId > 0 || snap.flushedMsgIds.isNotEmpty)) {
      final List<ChatMessage> curMsgs =
          base.messagesByConv[convId] ?? const <ChatMessage>[];
      List<ChatMessage> settled = snap.turnId > 0
          ? finalizeSupersededStreamingMessages(
              curMsgs,
              keepMsgId: snap.msgId > 0 ? snap.msgId : null,
              keepTurnId: snap.turnId,
              nowMs: ts,
            )
          : curMsgs;
      if (snap.flushedMsgIds.isNotEmpty) {
        bool flushedAny = false;
        final List<ChatMessage> finalized = settled.map((ChatMessage m) {
          if (!m.isUser &&
              m.isStreamingStatus &&
              snap.flushedMsgIds.contains(m.msgId)) {
            flushedAny = true;
            return m.copyWith(isStreaming: false, msgStatus: 'done', status: 'done');
          }
          return m;
        }).toList(growable: false);
        if (flushedAny) settled = finalized;
      }
      if (!identical(settled, curMsgs)) {
        final List<ChatMessage> sorted = List<ChatMessage>.from(settled)
          ..sort(compareOrderedMessages);
        nextState = base.copyWith(
          messagesByConv: Map<int, List<ChatMessage>>.from(base.messagesByConv)
            ..[convId] = sorted,
        );
      }
    }
    return nextState.copyWith(
      streamsByConv: Map<int, TurnStreamSnapshot>.from(nextState.streamsByConv)
        ..[convId] = snap,
    );
  }

  void _applyTurnStreamPushNow(Map<String, Object?> payload, int ts) {
    final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
    if (convId <= 0) return;
    final String kind = (payload['kind'] ?? '').toString().trim().toLowerCase();
    if (kind == 'compaction') {
      state = reduceCompactionStreamPush(state, convId, payload);
      return;
    }
    final TurnStreamSnapshot? next = reduceTurnStreamPush(existing: state.streamsByConv[convId], payload: payload, nowMs: ts);
    if (next == null) return;
    if (next.active) {
      _lastHeartbeatMsByConv[convId] = ts;
    } else {
      _lastHeartbeatMsByConv.remove(convId);
    }
    final int convSeq = (payload['conv_seq'] as num?)?.toInt() ?? 0;
    state = reduceSyncStreamSnapshotToSingleSourceMessage(state, convId, next, convSeq: convSeq) ??
        reduceAttachTerminalStreamToMessage(state, convId, next) ??
        _applyFallbackStreamSnapshot(state, convId, next, ts);
    final String? termStatus = terminalKindToLastTurnStatus(kind);
    if (termStatus != null) state = reduceLastTurnStatus(state, convId, termStatus);
    if ((kind == 'done' || kind == 'error' || kind == 'cancelled') && hasInlineTelemetryPayload(payload)) {
      applyTurnMetricPush(payload);
    }
  }

  /// Atomically applies a batch of `BF_TOPIC_TURN_STREAM` payloads (e.g. from
  /// `5929 chat.stream.resume`) with a SINGLE `state =` assignment (`BF-648`).
  int applyTurnStreamBatch(List<Map<String, Object?>> payloads, {int? nowMs}) {
    if (payloads.isEmpty) return 0;
    final int ts = nowMs ?? DateTime.now().millisecondsSinceEpoch;
    final Set<int> flushedConvs = <int>{};
    for (final Map<String, Object?> p in payloads) {
      final int cid = (p['conv_id'] as num?)?.toInt() ?? 0;
      if (cid > 0 && flushedConvs.add(cid)) _streamBatcher.flushConv(cid);
    }
    ChatState nextState = state;
    int applied = 0;
    for (final Map<String, Object?> payload in payloads) {
      final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
      if (convId <= 0) continue;
      _bumpPushEpoch(convId);
      final TurnStreamSnapshot? snap = reduceTurnStreamPush(existing: nextState.streamsByConv[convId], payload: payload, nowMs: ts);
      if (snap == null) continue;
      if (snap.active) {
        _lastHeartbeatMsByConv[convId] = ts;
      } else {
        _lastHeartbeatMsByConv.remove(convId);
      }
      final int convSeq = (payload['conv_seq'] as num?)?.toInt() ?? 0;
      nextState = reduceSyncStreamSnapshotToSingleSourceMessage(nextState, convId, snap, convSeq: convSeq) ??
          reduceAttachTerminalStreamToMessage(nextState, convId, snap) ??
          _applyFallbackStreamSnapshot(nextState, convId, snap, ts);
      applied += 1;
    }
    if (!identical(nextState, state)) state = nextState;
    return applied;
  }

  /// Consumes C11 `BF_TOPIC_TURN_METRIC` (topic=6) push payloads (R9/R1/R4/R8).
  void applyTurnMetricPush(Map<String, Object?> payload) {
    state = reduceTurnMetricIntoState(state, payload);
  }

  /// Resets conversation context occupancy after `/compact` or `/clear` (R4).
  void applyCompactionReset(int convId, {int afterTokens = 0, int? windowSize}) {
    state = reduceCompactionResetIntoState(state, convId, afterTokens: afterTokens, windowSize: windowSize);
  }

  /// Consumes C11 `BF_CHAT_TOPIC_MSG` (`msg_created` / `msg_dispatched` / `msg_withdrawn` / `msg_updated`)
  /// push events, keeping messages, queued dock, and live stream strictly synchronized (BF-266 / BF-475).
  void applyMessagePush(Map<String, Object?> payload, {String botDisplayName = 'Bot'}) {
    final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
    if (convId > 0) {
      _bumpPushEpoch(convId);
      _streamBatcher.flushConv(convId);
    }
    final ChatState next =
        reduceApplyMessagePush(state, payload, botDisplayName: botDisplayName);
    if (!identical(next.messagesByConv[convId], state.messagesByConv[convId])) {
      _touchConvLru(convId);
    }
    state = _pruneColdConvs(next);
  }

  void applySnapshot(Map<String, Object?> snapshot, {String botDisplayName = 'Bot'}) {
    _streamBatcher.flushAll();
    final ChatState nextState = reduceApplySnapshotToChatState(
      state,
      snapshot,
      botDisplayName: botDisplayName,
    );
    // Snapshot reducers copy only changed lists. Keep the recency of untouched
    // conversations instead of replacing it with map insertion order.
    nextState.messagesByConv.forEach((int cid, List<ChatMessage> rows) {
      if (!identical(rows, state.messagesByConv[cid])) _touchConvLru(cid);
    });
    final ChatState pruned = _pruneColdConvs(nextState);
    if (!identical(pruned, state)) {
      state = pruned;
    }
    _lastHeartbeatMsByConv.removeWhere(
      (int id, int _) => !(state.streamsByConv[id]?.active ?? false),
    );
  }

  void setSearchQuery(String query) => state = state.copyWith(searchQuery: query);

  /// Inserts or updates a message strictly ordered by `convSeq ASC`,
  /// deduplicating by `msgUid` / `clientMsgId` / `msgId` / `convSeq` and syncing `queuedByConv`.
  void upsertMessage(ChatMessage incoming, {bool explicitQueueState = true}) {
    _touchConvLru(incoming.convId);
    state = _pruneColdConvs(
      reduceUpsertOrderedMessage(state, incoming, explicitQueueState: explicitQueueState),
    );
  }

  /// Fetches three-layer slash commands via `chat.slash.list(5923)`.
  Future<void> loadSlashCommands({required int botId}) async {
    final List<SlashCommandItem>? items =
        await fetchChatSlashCommands(_rpc, botId: botId);
    if (items != null) {
      state = state.copyWith(slashCommands: items);
    }
  }

  bool hasMoreHistory(int convId) => state.hasMoreHistory(convId);
  bool isLoadingOlderHistory(int convId) => state.isLoadingOlderHistory(convId);

  /// Loads paginated message history from C11 `chat.msg.history(5911)`
  /// merging into post-`await` latest state (`BF-706 P1-2`) with single-flight
  /// older-page (`beforeSeq > 0`) guard and `finally` error recovery (`S1223-151609 #4`).
  Future<bool> loadHistory({
    required int convId,
    int beforeSeq = 0,
    int limit = 50,
    String botDisplayName = 'Bot',
  }) async {
    final bool isOlderPage = beforeSeq > 0;
    if (isOlderPage && state.loadingOlderByConv[convId] == true) {
      return false;
    }
    if (isOlderPage) {
      state = state.copyWith(
        loadingOlderByConv: Map<int, bool>.from(state.loadingOlderByConv)
          ..[convId] = true,
      );
    }
    try {
      final ({ChatState state, bool hasMore})? merged =
          await fetchAndMergeChatHistory(
        _rpc,
        state,
        getLatestState: () => state,
        convId: convId,
        beforeSeq: beforeSeq,
        limit: limit,
        botDisplayName: botDisplayName,
      );
      if (!mounted || merged == null) return false;
      ChatState next = merged.state.copyWith(
        hasMoreHistoryByConv: Map<int, bool>.from(merged.state.hasMoreHistoryByConv)
          ..[convId] = merged.hasMore,
      );
      final List<ChatMessage>? curList = next.messagesByConv[convId];
      if (curList != null && curList.isNotEmpty) {
        final List<ChatMessage> enforced = enforceSingleActiveStreamingInList(
          curList,
          activeStream: next.streamsByConv[convId],
        );
        if (!identical(enforced, curList)) {
          next = next.copyWith(
            messagesByConv: Map<int, List<ChatMessage>>.from(next.messagesByConv)
              ..[convId] = (List<ChatMessage>.from(enforced)..sort(compareOrderedMessages)),
          );
        }
      }
      if (next.messagesByConv.containsKey(convId)) _touchConvLru(convId);
      final ChatState pruned = _pruneColdConvs(next);
      if (!identical(pruned, state)) {
        state = pruned;
      }
      return merged.hasMore;
    } on Object {
      return false;
    } finally {
      if (isOlderPage && mounted && state.loadingOlderByConv[convId] == true) {
        state = state.copyWith(
          loadingOlderByConv: Map<int, bool>.from(state.loadingOlderByConv)
            ..[convId] = false,
        );
      }
    }
  }

  /// Searches historical messages via C11 `chat.msg.search(5912)`
  /// normalizing `{total, items: [{msg_id, conv_id, conv_seq, snippet}]}`.
  Future<List<ChatSearchHit>> searchMessages({
    required int projId,
    required int convId,
    required String query,
    int limit = 20,
    int offset = 0,
  }) async {
    final String trimmed = query.trim();
    state = state.copyWith(searchQuery: trimmed);
    if (trimmed.isEmpty) {
      state = state.copyWith(searchHits: const <ChatSearchHit>[]);
      return const <ChatSearchHit>[];
    }
    final List<ChatSearchHit> hits = await fetchChatSearchHits(
      _rpc,
      projId: projId,
      convId: convId,
      query: trimmed,
      limit: limit,
      offset: offset,
    );
    state = state.copyWith(searchHits: hits);
    return hits;
  }

  /// Executes a three-layer slash command via C11 `chat.slash.exec(5926)` (`{proj_id, conv_id, bot_id, cmd, args}`).
  Future<String?> executeSlashCommand({
    int projId = 0,
    required int convId,
    required int botId,
    required String rawCommand,
  }) async {
    final ({ChatState nextState, String message})? res =
        await executeChatSlashCommandRpc(
      _rpc,
      state,
      projId: projId,
      convId: convId,
      botId: botId,
      rawCommand: rawCommand,
    );
    if (res == null) return null;
    state = res.nextState;
    setDraft(convId, '');
    return res.message;
  }

  /// Sends a message (optionally overwriting draft first) with BF-475 `deliveryMode`
  /// (`'auto' | 'steer' | 'queue'`). Busy native-steer engines default to `'steer'`;
  /// non-native engines (`gemini`/`deepseek`) default to `'queue'`.
  Future<String?> sendMessage({
    required int convId,
    String? text,
    String senderName = '我',
    String? deliveryMode,
    bool? allowInterrupt,
    String? vendorId,
    bool isBusy = false,
    String? senderType,
    int? senderBotId,
  }) {
    if (text != null) {
      setDraft(convId, text);
    }
    return submitDraft(
      convId: convId,
      senderName: senderName,
      deliveryMode: deliveryMode,
      allowInterrupt: allowInterrupt,
      vendorId: vendorId,
      isBusy: isBusy,
      senderType: senderType,
      senderBotId: senderBotId,
    );
  }

  /// Sends current draft via real `chat.msg.send(5910)` RPC with idempotent `client_msg_id`,
  /// unified `attachments_json`, `reply_to_msg_id`, BF-475 `delivery_mode`, and BF-571 sender override.
  Future<String?> submitDraft({
    required int convId,
    String senderName = '我',
    String? deliveryMode,
    bool? allowInterrupt,
    String? vendorId,
    bool isBusy = false,
    String? senderType,
    int? senderBotId,
  }) async {
    final String text = state.draftFor(convId).trim();
    final List<ChatAttachmentRef> pendingAtts =
        state.pendingAttachmentsFor(convId);
    if (text.isEmpty && pendingAtts.isEmpty) {
      return null;
    }
    if (pendingAtts.length > maxAttachmentsPerMessage) {
      state = state.copyWith(
        lastSendError: '单条消息最多附加 $maxAttachmentsPerMessage 个附件，已保留当前草稿',
      );
      return null;
    }
    final PortableRpcClient? rpc = _rpc;
    if (rpc == null) {
      state = state.copyWith(lastSendError: '未连接主设备，消息未发送（草稿已保留）');
      return null;
    }

    final ChatMessage? replyTarget = state.replyTargetFor(convId);
    final int? replyToMsgId = replyTarget == null
        ? null
        : (replyTarget.msgId > 0 ? replyTarget.msgId : replyTarget.convSeq);

    final String effectiveDeliveryMode = resolveDeliveryMode(
      requestedMode: deliveryMode,
      isBusy: isBusy,
      vendorId: vendorId,
    );
    final int nowMs = DateTime.now().millisecondsSinceEpoch;
    final String clientMsgId = 'cmsg_${convId}_${nowMs}_${_localMsgCounter++}';
    final Map<String, Object?> params = buildChatMsgSendParams(
      convId: convId, text: text, clientMsgId: clientMsgId,
      deliveryMode: effectiveDeliveryMode, allowInterrupt: allowInterrupt,
      replyToMsgId: replyToMsgId, pendingAtts: pendingAtts,
      senderType: senderType, senderBotId: senderBotId,
    );

    // BF-394 / BF-475: Immediate optimistic user message; skip fake 'sending' bubble when queuing/busy.
    state = reduceOptimisticDraftSend(
      state, convId: convId, clientMsgId: clientMsgId, senderName: senderName,
      text: text, pendingAtts: pendingAtts, replyTarget: replyTarget,
      replyToMsgId: replyToMsgId, nowMs: nowMs,
      skipSendingStream: isBusy || effectiveDeliveryMode == 'queue',
    );
    final ({ChatState nextState, bool accepted}) outcome =
        await executeChatSubmitDraftRpc(
      rpc: rpc, optimisticState: state, params: params, convId: convId,
      clientMsgId: clientMsgId, senderName: senderName, text: text,
      pendingAtts: pendingAtts, replyTarget: replyTarget, replyToMsgId: replyToMsgId,
      nowMs: nowMs, onPrimaryUnreachable: onPrimaryUnreachable,
    );
    state = outcome.nextState;
    if (outcome.accepted) {
      setDraft(convId, '');
      return clientMsgId;
    }
    return null;
  }

  /// Retries the user turn preceding [assistantMessage] (`BF-394`).
  Future<String?> retryTurnForMessage({
    required int convId,
    required ChatMessage assistantMessage,
    String senderName = '我',
  }) async {
    final String? prompt = findRetryPromptForAssistant(state.messagesFor(convId), assistantMessage);
    if (prompt == null) return null;
    setDraft(convId, prompt);
    return submitDraft(convId: convId, senderName: senderName);
  }

  /// Continues an aborted/crashed assistant turn via `5913 chat.msg.continue`
  /// (`BF-639-D`, wire UID hookup finalized in Phase-2; gracefully ignores `DM_BUSY`).
  Future<bool> continueInterruptedTurn({
    required int convId,
    String convUid = '',
    required int botId,
    String botUid = '',
    required String targetTurnUid,
  }) =>
      continueChatInterruptedTurnRpc(
        _rpc,
        convId: convId,
        convUid: convUid,
        botId: botId,
        botUid: botUid,
        targetTurnUid: targetTurnUid,
      );

  /// Calls real `agent.turn.cancel(5380)` RPC; NEVER fabricates local M2 IDLE presence.
  Future<bool> cancelActiveTurn({required int botId, required int convId}) =>
      cancelChatActiveTurnRpc(_rpc, botId: botId, convId: convId);

  /// Atomically promotes a queued message via `5937 chat.msg.promote` (`BF-675`)
  /// with per-`msgId` in-flight lock and silent sync on `-207011` (`already_dispatched`).
  Future<({bool ok, bool alreadyDispatched, String action, String message})>
      promoteQueuedMessage({
    required int convId,
    required int msgId,
    String convUid = '',
    String msgUid = '',
  }) async {
    if (convId <= 0 || msgId <= 0 || _promotingMsgIds.contains(msgId)) {
      return (ok: false, alreadyDispatched: false, action: '', message: '');
    }
    _promotingMsgIds.add(msgId);
    try {
      final ({
        ChatState nextState,
        bool ok,
        bool alreadyDispatched,
        String action,
        String message,
      }) res = await promoteChatQueuedMessageRpc(
        _rpc,
        state,
        convId: convId,
        msgId: msgId,
        convUid: convUid,
        msgUid: msgUid,
      );
      if (mounted && !identical(res.nextState, state)) {
        state = res.nextState;
      }
      if (mounted && res.alreadyDispatched) {
        await loadHistory(convId: convId);
      }
      return (
        ok: res.ok,
        alreadyDispatched: res.alreadyDispatched,
        action: res.action,
        message: res.message,
      );
    } finally {
      _promotingMsgIds.remove(msgId);
    }
  }

  /// Withdraws a server-queued message via `chat.msg.withdraw(5921)`, restoring both text & attachments to draft.
  Future<bool> withdrawQueuedMessage({
    required int convId,
    required String queueId,
  }) async {
    final ({ChatState nextState, bool ok})? res =
        await withdrawChatQueuedMessageRpc(
      _rpc,
      state,
      convId: convId,
      queueId: queueId,
    );
    if (res == null) return false;
    state = res.nextState;
    return res.ok;
  }

  /// Withdraws all offline-queued items for [convId] in FIFO order (`5921`).
  Future<int> withdrawAllQueued({required int convId}) async {
    final List<QueuedMessage> snapshot =
        List<QueuedMessage>.from(state.queuedFor(convId));
    int count = 0;
    for (final QueuedMessage item in snapshot.reversed) {
      final bool ok = await withdrawQueuedMessage(
        convId: convId,
        queueId: item.queueId,
      );
      if (ok) count += 1;
    }
    return count;
  }

  /// Migrates draft & pending attachments across a cross-host switch (`BF-662`).
  void migrateDraftOnHostSwitch({
    required int fromConvId,
    required int toConvId,
    bool clearOldHostMessages = true,
  }) {
    state = reduceMigrateDraftOnHostSwitch(
      state,
      fromConvId: fromConvId,
      toConvId: toConvId,
      clearOldHostMessages: clearOldHostMessages,
    );
  }

  void updateUsage(int convId, ContextUsage usage) {
    final Map<int, ContextUsage> next =
        Map<int, ContextUsage>.from(state.usageByConv);
    next[convId] = usage;
    state = state.copyWith(usageByConv: next);
  }
}

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../diag/client_diag_ring.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'chat_push_helpers.dart';
import 'chat_state.dart';
import 'presence_state.dart';
import 'server_clock.dart';
import 'stream_handoff_reducers.dart';
import 'stream_timeline_models.dart';

export 'stream_timeline_models.dart';

/// Manages `BF-497` interleaved `blocks`/`block_seq`/`finished_at_ms` & `BF-490` handoff cards.
/// Coalesces high-frequency `delta`/`text`/`thinking` chunks via [ChatStreamFrameBatcher]
/// (16ms leading-edge frame batching, 0 idle timers) to eliminate per-token rebuild stutter.
class StreamTimelineNotifier extends StateNotifier<StreamTimelineState> {
  StreamTimelineNotifier(super.initial) {
    _streamBatcher = ChatStreamFrameBatcher(
      onFlushBatch: _applyTurnStreamPushNow,
    );
  }

  static const int maxBlocksByMsgId = 200;
  static const int maxFlushedMsgIds = 200;
  static const int maxFinishedAtMsByMsgId = 200;
  static const int maxHandoffByMsgId = 200;
  static const int maxHandoffsByConv = 50;
  static const int maxHandoffsPerConv = 32;

  late final ChatStreamFrameBatcher _streamBatcher;
  final Map<int, int> _pushEpochByConv = <int, int>{};

  StreamTimelineState get snapshotState => state;
  int pushEpochForConv(int convId) => _pushEpochByConv[convId] ?? 0;
  Map<int, int> snapshotPushEpochs() => Map<int, int>.of(_pushEpochByConv);

  void _bumpPushEpoch(int convId) {
    if (convId > 0) _pushEpochByConv[convId] = (_pushEpochByConv[convId] ?? 0) + 1;
  }

  /// Flushes any frame-batched timeline deltas synchronously.
  void flushPendingDeltas([int? convId]) {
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

  static List<StreamTimelineBlock> appendBlockEvent(
    List<StreamTimelineBlock> current, {
    required String kind,
    int blockSeq = 0,
    String textDelta = '',
    String toolId = '',
    String toolName = '',
    String toolStatus = '',
    String toolSummary = '',
  }) =>
      appendStreamTimelineBlockEvent(
        current,
        kind: kind,
        blockSeq: blockSeq,
        textDelta: textDelta,
        toolId: toolId,
        toolName: toolName,
        toolStatus: toolStatus,
        toolSummary: toolSummary,
      );

  /// Tracks `block_seq`, ordered `blocks`, and terminal `finished_at_ms` from `TOPIC_TURN_STREAM`.
  void applyTurnStreamPush(Map<String, Object?> payload, {int? nowMs}) {
    if (SessionHandoffCard.isSessionHandoffPayload(payload)) {
      applyMessagePayload(payload);
      return;
    }
    if (isTurnStreamHeartbeatPayload(payload)) {
      return;
    }
    final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
    if (convId <= 0) {
      return;
    }
    final String kind = (payload['kind'] ?? '').toString().trim().toLowerCase();
    if (kind.isEmpty || kind == 'compaction') {
      return;
    }
    _bumpPushEpoch(convId);
    final int ts = nowMs ?? DateTime.now().millisecondsSinceEpoch;
    if (kind == 'delta' || kind == 'text' || kind == 'thinking') {
      if (_streamBatcher.enqueueOrFlush(
        convId: convId,
        kind: kind,
        payload: payload,
        nowMs: ts,
      )) {
        return;
      }
    }
    _streamBatcher.flushConv(convId);
    _applyTurnStreamPushNow(payload, ts);
  }

  void _applyTurnStreamPushNow(Map<String, Object?> payload, int ts) {
    final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
    if (convId <= 0) {
      return;
    }
    final String kind = (payload['kind'] ?? '').toString().trim().toLowerCase();
    if (kind.isEmpty || kind == 'compaction') {
      return;
    }
    _bumpPushEpoch(convId);
    final int botId = (payload['bot_id'] as num?)?.toInt() ?? 0;
    final int turnId = (payload['turn_id'] as num?)?.toInt() ?? 0;
    final String turnUid =
        (payload['turn_uid'] ?? payload['turnUid'] ?? '').toString().trim();
    final int payloadMsgId = (payload['msg_id'] as num?)?.toInt() ?? 0;
    final int payloadConvSeq = (payload['conv_seq'] as num?)?.toInt() ?? 0;
    final int blockSeq = (payload['block_seq'] as num?)?.toInt() ?? 0;
    final ResumedStreamRecord? existing = state.liveByConv[convId];

    if (existing != null &&
        existing.active &&
        existing.turnId > 0 &&
        turnId > 0 &&
        turnId < existing.turnId) {
      return;
    }
    final bool sameTurn = existing != null &&
        ((turnUid.isNotEmpty && existing.turnUid.isNotEmpty)
            ? turnUid == existing.turnUid
            : (turnId == 0 || existing.turnId == 0 || existing.turnId == turnId));
    final ({int anchorStartMs, bool authoritative}) resolvedClock =
        ServerClock.instance.resolvePayloadLocalAnchorStartMs(
      payload,
      existingAnchorMs: sameTurn ? existing.startedAtMs : 0,
      existingAuthoritative: sameTurn && existing.hasAuthoritativeStart,
      sameTurn: sameTurn,
      localNowMs: ts,
    );
    final ResumedStreamRecord base = sameTurn
        ? existing.copyWith(
            startedAtMs: resolvedClock.anchorStartMs,
            hasAuthoritativeStart: resolvedClock.authoritative,
          )
        : ResumedStreamRecord(
            convId: convId, botId: botId, turnId: turnId, turnUid: turnUid,
            active: true, phase: 'connecting',
            startedAtMs: resolvedClock.anchorStartMs,
            hasAuthoritativeStart: resolvedClock.authoritative,
            msgId: payloadMsgId, convSeq: payloadConvSeq,
          );
    final String resolvedTurnUid =
        turnUid.isNotEmpty ? turnUid : base.turnUid;

    ResumedStreamRecord updated = base;
    if (kind == 'turn_segment_reset' ||
        kind == 'stream_segment_reset' ||
        kind == 'turn_segment') {
      final int flushedMsgId = (payload['flushed_msg_id'] as num?)?.toInt() ?? 0;
      final int nextMsgId = (payload['next_msg_id'] as num?)?.toInt() ??
          (payload['new_msg_id'] as num?)?.toInt() ??
          0;
      Map<int, List<StreamTimelineBlock>>? nextBlocksByMsg;
      Set<int>? nextFlushed;
      if (flushedMsgId > 0) {
        nextFlushed = addStreamLruSet(
          state.flushedMsgIds,
          flushedMsgId,
          maxFlushedMsgIds,
        );
        if (base.blocks.isNotEmpty &&
            !state.blocksByMsgId.containsKey(flushedMsgId)) {
          nextBlocksByMsg = putStreamLruMap(
            state.blocksByMsgId,
            flushedMsgId,
            base.blocks,
            maxBlocksByMsgId,
          );
        }
      }
      updated = base.copyWith(
        botId: botId > 0 ? botId : base.botId,
        turnId: turnId > 0 ? turnId : base.turnId,
        turnUid: resolvedTurnUid,
        msgId: nextMsgId > 0 ? nextMsgId : 0,
        active: true,
        phase: 'thinking',
        startedAtMs: base.startedAtMs > 0 ? base.startedAtMs : ts,
        hasAuthoritativeStart:
            base.hasAuthoritativeStart || resolvedClock.authoritative,
        blockSeq: 0,
        text: '',
        thinking: '',
        blocks: const <StreamTimelineBlock>[],
      );
      final Map<int, ResumedStreamRecord> nextLive =
          Map<int, ResumedStreamRecord>.from(state.liveByConv)..[convId] = updated;
      state = state.copyWith(
        liveByConv: nextLive,
        blocksByMsgId: nextBlocksByMsg,
        flushedMsgIds: nextFlushed,
      );
      return;
    } else if (kind == 'delta' || kind == 'text') {
      final String chunk = (payload['delta'] ?? payload['text'] ?? '').toString();
      final List<StreamTimelineBlock> nextBlocks = appendBlockEvent(
        base.blocks,
        kind: 'text',
        blockSeq: blockSeq,
        textDelta: chunk,
      );
      updated = base.copyWith(
        botId: botId > 0 ? botId : base.botId,
        turnId: turnId > 0 ? turnId : base.turnId,
        turnUid: resolvedTurnUid,
        active: true,
        phase: 'streaming',
        blockSeq: blockSeq > base.blockSeq
            ? blockSeq
            : (nextBlocks.isNotEmpty ? nextBlocks.last.seq : base.blockSeq),
        text: '${base.text}$chunk',
        blocks: nextBlocks,
      );
    } else if (kind == 'thinking') {
      final String chunk = (payload['delta'] ??
              payload['text'] ??
              payload['thinking'] ??
              payload['thinking_text'] ??
              '')
          .toString();
      final List<StreamTimelineBlock> nextBlocks = appendBlockEvent(
        base.blocks,
        kind: 'thinking',
        blockSeq: blockSeq,
        textDelta: chunk,
      );
      updated = base.copyWith(
        botId: botId > 0 ? botId : base.botId,
        turnId: turnId > 0 ? turnId : base.turnId,
        turnUid: resolvedTurnUid,
        active: true,
        phase: base.text.isEmpty ? 'thinking' : base.phase,
        blockSeq: blockSeq > base.blockSeq
            ? blockSeq
            : (nextBlocks.isNotEmpty ? nextBlocks.last.seq : base.blockSeq),
        thinking: '${base.thinking}$chunk',
        blocks: nextBlocks,
      );
    } else if (kind == 'tool_step' || kind == 'tool') {
      final String toolId = (payload['tool_id'] ?? payload['id'] ?? '').toString().trim();
      final String toolName = (payload['name'] ?? 'tool').toString().trim();
      final String toolStatus = (payload['status'] ?? 'running').toString().trim().toLowerCase();
      final String toolSummary = (payload['summary'] ?? payload['detail'] ?? '').toString().trim();
      final List<StreamTimelineBlock> nextBlocks = appendBlockEvent(
        base.blocks,
        kind: 'tool',
        blockSeq: blockSeq,
        toolId: toolId,
        toolName: toolName,
        toolStatus: toolStatus,
        toolSummary: toolSummary,
      );
      updated = base.copyWith(
        botId: botId > 0 ? botId : base.botId,
        turnId: turnId > 0 ? turnId : base.turnId,
        turnUid: resolvedTurnUid,
        active: true,
        blockSeq: blockSeq > base.blockSeq
            ? blockSeq
            : (nextBlocks.isNotEmpty ? nextBlocks.last.seq : base.blockSeq),
        blocks: nextBlocks,
      );
    } else if (kind == 'phase') {
      final String phase = (payload['phase'] ?? 'connecting').toString().trim().toLowerCase();
      updated = base.copyWith(
        botId: botId > 0 ? botId : base.botId,
        turnId: turnId > 0 ? turnId : base.turnId,
        turnUid: resolvedTurnUid,
        active: true,
        phase: phase.isEmpty ? 'connecting' : phase,
      );
    } else if (kind == 'done' || kind == 'error' || kind == 'cancelled') {
      final int finishedAtMs =
          (payload['finished_at_ms'] as num?)?.toInt() ?? (kind == 'done' ? ts : 0);
      final int msgId = (payload['msg_id'] as num?)?.toInt() ?? 0;
      updated = base.copyWith(
        botId: botId > 0 ? botId : base.botId,
        turnId: turnId > 0 ? turnId : base.turnId,
        turnUid: resolvedTurnUid,
        active: false,
        phase: kind,
        finishedAtMs: finishedAtMs,
      );
      Map<int, List<StreamTimelineBlock>> nextBlocksByMsg = state.blocksByMsgId;
      Map<int, int> nextFinishedByMsg = state.finishedAtMsByMsgId;
      final Map<int, int> nextLastFinished =
          Map<int, int>.from(state.lastFinishedAtMsByConv);
      if (msgId > 0) {
        if (updated.blocks.isNotEmpty && !nextBlocksByMsg.containsKey(msgId)) {
          nextBlocksByMsg = putStreamLruMap(
            nextBlocksByMsg,
            msgId,
            updated.blocks,
            maxBlocksByMsgId,
          );
        }
        if (finishedAtMs > 0) {
          nextFinishedByMsg = putStreamLruMap(
            nextFinishedByMsg,
            msgId,
            finishedAtMs,
            maxFinishedAtMsByMsgId,
          );
        }
      }
      if (kind == 'done' && finishedAtMs > 0) {
        nextLastFinished[convId] = finishedAtMs;
      }
      final Map<int, ResumedStreamRecord> nextLive =
          Map<int, ResumedStreamRecord>.from(state.liveByConv)..[convId] = updated;
      state = state.copyWith(
        liveByConv: nextLive,
        blocksByMsgId: nextBlocksByMsg,
        finishedAtMsByMsgId: nextFinishedByMsg,
        lastFinishedAtMsByConv: nextLastFinished,
      );
      return;
    }

    final Map<int, ResumedStreamRecord> nextLive =
        Map<int, ResumedStreamRecord>.from(state.liveByConv)..[convId] = updated;
    state = state.copyWith(liveByConv: nextLive);
  }

  /// Extracts `blocks_json`, `finished_at_ms`, and `BF-490` `session_handoff` / `card_json`
  /// from `TOPIC_MSG`, `chat.snapshot`, or `chat.msg.history` payloads.
  void applyMessagePayload(Map<Object?, Object?> payload) {
    final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
    if (convId > 0) {
      _bumpPushEpoch(convId);
      _streamBatcher.flushConv(convId);
    }
    final StreamTimelineState next = _reduceMessagePayload(state, payload);
    if (!identical(next, state)) {
      state = next;
    }
  }

  StreamTimelineState _reduceMessagePayload(
    StreamTimelineState base,
    Map<Object?, Object?> payload,
  ) =>
      reduceStreamMessagePayload(
        base,
        payload,
        maxBlocksByMsgId: maxBlocksByMsgId,
        maxFinishedAtMsByMsgId: maxFinishedAtMsByMsgId,
        maxHandoffByMsgId: maxHandoffByMsgId,
        maxHandoffsByConv: maxHandoffsByConv,
        maxHandoffsPerConv: maxHandoffsPerConv,
      );

  /// Drops ephemeral live streaming blocks for a single background conversation.
  void clearLiveConv(int convId) {
    if (convId <= 0) {
      return;
    }
    _streamBatcher.flushConv(convId);
    if (!state.liveByConv.containsKey(convId)) {
      return;
    }
    final Map<int, ResumedStreamRecord> nextLive =
        Map<int, ResumedStreamRecord>.from(state.liveByConv)..remove(convId);
    state = state.copyWith(liveByConv: nextLive);
  }

  /// Drops ephemeral live streaming blocks for all conversations except [visibleConvId].
  void clearLiveConvsExcept(int visibleConvId) =>
      clearLiveConvsExceptSet(visibleConvId > 0 ? <int>{visibleConvId} : const <int>{});

  /// Drops ephemeral live streaming blocks for all conversations outside [visibleConvIds].
  void clearLiveConvsExceptSet(Set<int> visibleConvIds) {
    if (state.liveByConv.isEmpty) {
      return;
    }
    final List<int> staleIds = state.liveByConv.keys
        .where((int id) => !visibleConvIds.contains(id))
        .toList(growable: false);
    if (staleIds.isEmpty) {
      return;
    }
    final Map<int, ResumedStreamRecord> nextLive =
        Map<int, ResumedStreamRecord>.from(state.liveByConv);
    for (final int id in staleIds) {
      _streamBatcher.flushConv(id);
      nextLive.remove(id);
    }
    state = state.copyWith(liveByConv: nextLive);
  }

  /// Hydrates `blocks_json`, `finished_at_ms`, and `session_handoff` messages from a `chat.snapshot`
  /// in a single atomic state update.
  void applySnapshotMessages(Map<String, Object?> snapshot) {
    _streamBatcher.flushAll();
    ServerClock.instance.observeHostServerClock(
      snapshot['server_now_ms'] ?? snapshot['serverNowMs'],
    );
    StreamTimelineState next = state;
    final Object? rawMsgs = snapshot['messages'] ?? snapshot['items'];
    if (rawMsgs is List<Object?>) {
      for (final Object? entry in rawMsgs) {
        if (entry is Map<Object?, Object?>) {
          next = _reduceMessagePayload(next, entry);
        }
      }
    }
    if (!identical(next, state)) {
      state = next;
    }
    if (snapshot['active_streams'] is List<Object?> ||
        snapshot['active_stream'] is Map<Object?, Object?>) {
      applyResumeResponse(snapshot);
    }
  }

  /// Idempotently merges a `5929 chat.stream.resume` response (`{active_streams}` or `{active_stream}`).
  List<ResumedStreamRecord> applyResumeResponse(
    Map<String, Object?> resp, {
    int? localNowMs,
    ServerClock? clock,
    Set<int> liveMutatedConvs = const <int>{},
  }) {
    _streamBatcher.flushAll();
    final ServerClock resolvedClock = clock ?? ServerClock.instance;
    resolvedClock.observeHostServerClock(
      resp['server_now_ms'] ?? resp['serverNowMs'],
      localNowMs: localNowMs,
    );
    final List<ResumedStreamRecord> parsed = parseResumedStreamRecords(
      resp,
      localNowMs: localNowMs,
      clock: resolvedClock,
    );

    if (parsed.isEmpty) {
      return const <ResumedStreamRecord>[];
    }

    final Map<int, ResumedStreamRecord> nextLive =
        Map<int, ResumedStreamRecord>.from(state.liveByConv);
    final List<ResumedStreamRecord> applied = <ResumedStreamRecord>[];
    for (final ResumedStreamRecord rec in parsed) {
      final ResumedStreamRecord? existing = nextLive[rec.convId];
      if (existing != null &&
          existing.turnId > 0 &&
          rec.turnId > 0 &&
          rec.turnId < existing.turnId) {
        continue;
      }
      final bool sameTurn = existing != null &&
          isSameTurnIdentity(
            existing.turnId,
            existing.turnUid,
            rec.turnId,
            rec.turnUid,
          );
      final bool liveMutated = liveMutatedConvs.contains(rec.convId);
      final bool staleBackwardSeg = sameTurn &&
          ((rec.msgId > 0 && existing.msgId > 0 && rec.msgId < existing.msgId) ||
              (rec.convSeq > 0 &&
                  existing.convSeq > 0 &&
                  rec.convSeq < existing.convSeq) ||
              (rec.msgId > 0 && state.flushedMsgIds.contains(rec.msgId)));
      if (staleBackwardSeg) {
        continue;
      }
      final bool segmentRolledOver = _isSameTurnSegmentRollover(
        sameTurn: sameTurn,
        rec: rec,
        prevMsgId: existing?.msgId ?? 0,
        prevConvSeq: existing?.convSeq ?? 0,
        prevBlockSeq: existing?.blockSeq ?? 0,
        prevText: existing?.text ?? '',
        liveMutatedDuringRpc: liveMutated,
        existingFlushedMsgIds: state.flushedMsgIds,
      );
      if (sameTurn && liveMutated && !segmentRolledOver) {
        continue;
      }
      if (sameTurn &&
          !segmentRolledOver &&
          existing.blockSeq > rec.blockSeq &&
          existing.text.length >= rec.text.length &&
          existing.blocks.length >= rec.blocks.length) {
        continue;
      }
      final ResumedStreamRecord mergedRec = (segmentRolledOver &&
              existing != null &&
              existing.startedAtMs > 0 &&
              (!rec.hasAuthoritativeStart ||
                  rec.startedAtMs <= 0 ||
                  existing.startedAtMs < rec.startedAtMs))
          ? rec.copyWith(
              startedAtMs: existing.startedAtMs,
              hasAuthoritativeStart:
                  existing.hasAuthoritativeStart || rec.hasAuthoritativeStart,
            )
          : rec;
      nextLive[rec.convId] = mergedRec;
      applied.add(mergedRec);
    }
    if (applied.isNotEmpty) {
      state = state.copyWith(liveByConv: nextLive);
    }
    return List<ResumedStreamRecord>.unmodifiable(applied);
  }
}

final Expando<Map<int, int>> _resumeReqGenByNotifier =
    Expando<Map<int, int>>('bf_resume_req_gen');

bool _isSameTurnSegmentRollover({
  required bool sameTurn,
  required ResumedStreamRecord rec,
  required int prevMsgId,
  required int prevConvSeq,
  required int prevBlockSeq,
  required String prevText,
  required bool liveMutatedDuringRpc,
  Set<int> existingFlushedMsgIds = const <int>{},
}) {
  if (!sameTurn || liveMutatedDuringRpc) return false;
  if (rec.msgId > 0 && existingFlushedMsgIds.contains(rec.msgId)) {
    return false;
  }
  final bool positiveIdRollover =
      (rec.msgId > 0 && prevMsgId > 0 && rec.msgId > prevMsgId) ||
          (rec.convSeq > 0 && prevConvSeq > 0 && rec.convSeq > prevConvSeq);
  if (positiveIdRollover) return true;
  final bool hadAllocatedSegment = prevMsgId > 0 || prevConvSeq > 0;
  final bool clearedToZero = rec.msgId == 0 && rec.convSeq == 0;
  if (!hadAllocatedSegment || !clearedToZero) return false;
  final bool emptyAtZero = rec.text.isEmpty &&
      rec.thinking.isEmpty &&
      rec.blocks.isEmpty &&
      rec.blockSeq == 0;
  final bool seqRegressed = rec.blockSeq < prevBlockSeq;
  final bool disjointText = rec.text.isNotEmpty &&
      prevText.isNotEmpty &&
      !rec.text.startsWith(prevText) &&
      !prevText.startsWith(rec.text);
  return emptyAtZero || seqRegressed || disjointText;
}

/// Calls `5929 chat.stream.resume` (`{}` or `{conv_id}`) after cold start or WS reconnect,
/// idempotently hydrating [StreamTimelineNotifier], [ChatNotifier], and [PresenceNotifier]
/// without duplicating already-buffered chunks (`BF-497`).
Future<List<ResumedStreamRecord>> resumeActiveStreamsFromCore({
  required PortableRpcClient rpc,
  required ChatNotifier chatNotifier,
  required PresenceNotifier presenceNotifier,
  StreamTimelineNotifier? timelineNotifier,
  ChatState? currentChatState,
  int? convId,
}) async {
  final int scopeKey = (convId != null && convId > 0) ? convId : 0;
  final Map<int, int> reqGens =
      _resumeReqGenByNotifier[chatNotifier] ??= <int, int>{};
  final int reqGen = (reqGens[scopeKey] ?? 0) + 1;
  reqGens[scopeKey] = reqGen;
  final int globalGenBefore = reqGens[0] ?? 0;
  final Map<int, int> scopedGensBefore =
      scopeKey == 0 ? Map<int, int>.of(reqGens) : const <int, int>{};
  final Map<int, int> preChatEpochs = chatNotifier.snapshotPushEpochs();
  final Map<int, int> preTimelineEpochs =
      timelineNotifier?.snapshotPushEpochs() ?? const <int, int>{};

  final Map<String, Object?> params = scopeKey > 0
      ? <String, Object?>{'conv_id': scopeKey}
      : const <String, Object?>{};
  final Stopwatch sw = Stopwatch()..start();
  final Map<String, Object?> resp;
  try {
    resp = await rpc.call(
      'chat.stream.resume',
      params,
      linkId: BfRpcIds.chatStreamResume,
    );
  } on Object {
    diagRecordStreamResume(convId: scopeKey, count: 0, ms: sw.elapsedMilliseconds, rc: -1, errName: 'RPC_ERR');
    return const <ResumedStreamRecord>[];
  }
  if (reqGens[scopeKey] != reqGen ||
      (scopeKey > 0 && (reqGens[0] ?? 0) > globalGenBefore)) {
    return const <ResumedStreamRecord>[];
  }
  if (resp['ok'] == false || resp.containsKey('error_code')) {
    final int rc = (resp['error_code'] as num?)?.toInt() ?? -1;
    diagRecordStreamResume(convId: scopeKey, count: 0, ms: sw.elapsedMilliseconds, rc: rc, errName: 'RESUME_ERR');
    return const <ResumedStreamRecord>[];
  }

  final Map<int, int> postChatEpochs = chatNotifier.snapshotPushEpochs();
  final Map<int, int> postTimelineEpochs =
      timelineNotifier?.snapshotPushEpochs() ?? const <int, int>{};
  final Set<int> liveMutatedConvs = <int>{};
  for (final MapEntry<int, int> e in postChatEpochs.entries) {
    if (e.value != (preChatEpochs[e.key] ?? 0)) liveMutatedConvs.add(e.key);
  }
  for (final MapEntry<int, int> e in postTimelineEpochs.entries) {
    if (e.value != (preTimelineEpochs[e.key] ?? 0)) liveMutatedConvs.add(e.key);
  }
  if (scopeKey == 0) {
    for (final MapEntry<int, int> e in reqGens.entries) {
      if (e.key > 0 && e.value > (scopedGensBefore[e.key] ?? 0)) {
        liveMutatedConvs.add(e.key);
      }
    }
  }

  final Map<int, ResumedStreamRecord> prevLiveByConv = timelineNotifier != null
      ? Map<int, ResumedStreamRecord>.from(timelineNotifier.snapshotState.liveByConv)
      : const <int, ResumedStreamRecord>{};

  final List<ResumedStreamRecord> records;
  if (timelineNotifier != null) {
    records = timelineNotifier.applyResumeResponse(
      resp,
      liveMutatedConvs: liveMutatedConvs,
    );
  } else {
    final StreamTimelineNotifier tmp =
        StreamTimelineNotifier(const StreamTimelineState.empty());
    records = tmp.applyResumeResponse(resp, liveMutatedConvs: liveMutatedConvs);
  }

  final List<ResumedStreamRecord> appliedRecords = <ResumedStreamRecord>[];
  if (records.isNotEmpty) {
    final List<Map<String, Object?>> batchPayloads = <Map<String, Object?>>[];
    for (final ResumedStreamRecord rec in records) {
      final TurnStreamSnapshot? existingStream =
          chatNotifier.liveStreamForConv(rec.convId) ??
              currentChatState?.streamsByConv[rec.convId];
      if (existingStream != null &&
          existingStream.active &&
          existingStream.turnId > 0 &&
          rec.turnId > 0 &&
          rec.turnId < existingStream.turnId) {
        continue;
      }
      final ResumedStreamRecord? prevLive = prevLiveByConv[rec.convId];
      final int prevTurnId = existingStream?.turnId ?? prevLive?.turnId ?? 0;
      final String prevTurnUid =
          (existingStream != null && existingStream.turnUid.isNotEmpty)
              ? existingStream.turnUid
              : (prevLive?.turnUid ?? '');
      final bool sameTurn = (existingStream != null || prevLive != null) &&
          isSameTurnIdentity(prevTurnId, prevTurnUid, rec.turnId, rec.turnUid);
      final int prevMsgId = (existingStream != null && existingStream.msgId > 0)
          ? existingStream.msgId
          : (prevLive?.msgId ?? 0);
      final int prevConvSeq = prevLive?.convSeq ?? 0;
      final int prevBlockSeq =
          (existingStream != null && existingStream.blockSeq > 0)
              ? existingStream.blockSeq
              : (prevLive?.blockSeq ?? 0);
      final String existingText = existingStream?.content ?? prevLive?.text ?? '';
      final bool liveMutated = liveMutatedConvs.contains(rec.convId);
      final Set<int> existingFlushed =
          existingStream?.flushedMsgIds ?? const <int>{};
      final bool staleBackwardSeg = sameTurn &&
          ((rec.msgId > 0 && prevMsgId > 0 && rec.msgId < prevMsgId) ||
              (rec.convSeq > 0 &&
                  prevConvSeq > 0 &&
                  rec.convSeq < prevConvSeq) ||
              (rec.msgId > 0 && existingFlushed.contains(rec.msgId)));
      if (staleBackwardSeg) {
        continue;
      }
      final bool segmentRolledOver = _isSameTurnSegmentRollover(
        sameTurn: sameTurn,
        rec: rec,
        prevMsgId: prevMsgId,
        prevConvSeq: prevConvSeq,
        prevBlockSeq: prevBlockSeq,
        prevText: existingText,
        liveMutatedDuringRpc: liveMutated,
        existingFlushedMsgIds: existingFlushed,
      );
      if (sameTurn && liveMutated && !segmentRolledOver) {
        continue;
      }
      if (segmentRolledOver) {
        final int prevStart =
            (existingStream != null && existingStream.startedAtMs > 0)
                ? existingStream.startedAtMs
                : (prevLive?.startedAtMs ?? 0);
        final int preservedStart = (prevStart > 0 &&
                (!rec.hasAuthoritativeStart ||
                    rec.startedAtMs <= 0 ||
                    prevStart < rec.startedAtMs))
            ? prevStart
            : rec.startedAtMs;
        batchPayloads.add(<String, Object?>{
          'conv_id': rec.convId,
          'bot_id': rec.botId,
          'turn_id': rec.turnId,
          if (rec.turnUid.isNotEmpty) 'turn_uid': rec.turnUid,
          'kind': 'turn_segment_reset',
          if (prevMsgId > 0) 'flushed_msg_id': prevMsgId,
          'next_msg_id': rec.msgId,
          if (rec.convSeq > 0) 'conv_seq': rec.convSeq,
          if (preservedStart > 0) 'started_at_ms': preservedStart,
          if (preservedStart > 0) 'local_anchor_start': true,
          if (rec.hasAuthoritativeStart ||
              (existingStream?.hasAuthoritativeStart ?? false))
            'has_authoritative_start': true,
        });
      }
      final String prevText = (sameTurn && !segmentRolledOver)
          ? existingText
          : '';
      final String prevThink = (sameTurn && !segmentRolledOver)
          ? (existingStream?.thinkingText ?? prevLive?.thinking ?? '')
          : '';
      batchPayloads.addAll(
        buildResumeTurnStreamPayloads(
          rec: rec,
          prevText: prevText,
          prevThink: prevThink,
        ),
      );
      appliedRecords.add(rec);
    }
    if (batchPayloads.isNotEmpty) {
      chatNotifier.applyTurnStreamBatch(batchPayloads);
    }
    for (final ResumedStreamRecord rec in appliedRecords) {
      if (rec.botId > 0 && rec.active) {
        final BotPresenceCode code =
            (rec.phase == 'streaming' || rec.text.isNotEmpty)
                ? BotPresenceCode.streaming
                : (tryParseBotPresenceCode(rec.phase) ??
                    (rec.thinking.isNotEmpty
                        ? BotPresenceCode.thinking
                        : BotPresenceCode.starting));
        presenceNotifier.syncFromTurnStream(
          botId: rec.botId,
          code: code,
          convId: rec.convId,
          turnId: rec.turnId,
        );
      }
    }
  }
  diagRecordStreamResume(convId: scopeKey, count: appliedRecords.length, ms: sw.elapsedMilliseconds);
  return appliedRecords;
}

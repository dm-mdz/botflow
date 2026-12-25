import 'server_clock.dart';
import 'stream_timeline_models.dart';

/// Pure bounded LRU map insertion helper for stream timeline caches.
Map<K, V> putStreamLruMap<K, V>(
  Map<K, V> current,
  K key,
  V value,
  int maxEntries,
) {
  final Map<K, V> next = Map<K, V>.from(current);
  next.remove(key);
  next[key] = value;
  while (next.length > maxEntries) {
    next.remove(next.keys.first);
  }
  return Map<K, V>.unmodifiable(next);
}

/// Pure bounded LRU integer set insertion helper for flushed segment IDs.
Set<int> addStreamLruSet(Set<int> current, int value, int maxEntries) {
  final Set<int> next = Set<int>.from(current);
  next.remove(value);
  next.add(value);
  while (next.length > maxEntries) {
    next.remove(next.first);
  }
  return Set<int>.unmodifiable(next);
}

/// Pure ordered block reducer for interleaved text/thinking/tool stream events.
List<StreamTimelineBlock> appendStreamTimelineBlockEvent(
  List<StreamTimelineBlock> current, {
  required String kind,
  int blockSeq = 0,
  String textDelta = '',
  String toolId = '',
  String toolName = '',
  String toolStatus = '',
  String toolSummary = '',
}) {
  final List<StreamTimelineBlock> next = List<StreamTimelineBlock>.from(current);
  if (blockSeq > 0) {
    final int idx = next.indexWhere((StreamTimelineBlock b) => b.seq == blockSeq);
    if (idx >= 0) {
      final StreamTimelineBlock prev = next[idx];
      next[idx] = kind == 'tool'
          ? prev.copyWith(
              toolId: toolId.isNotEmpty ? toolId : prev.toolId,
              name: toolName.isNotEmpty ? toolName : prev.name,
              status: toolStatus.isNotEmpty ? toolStatus : prev.status,
              summary: toolSummary.isNotEmpty ? toolSummary : prev.summary,
              detail: toolSummary.isNotEmpty ? toolSummary : prev.detail,
            )
          : prev.copyWith(text: '${prev.text}$textDelta');
      return List<StreamTimelineBlock>.unmodifiable(next);
    }
    next.add(StreamTimelineBlock(
      seq: blockSeq, kind: kind, text: textDelta, toolId: toolId,
      name: toolName, status: toolStatus, summary: toolSummary, detail: toolSummary,
    ));
    next.sort((StreamTimelineBlock a, StreamTimelineBlock b) => a.seq.compareTo(b.seq));
    return List<StreamTimelineBlock>.unmodifiable(next);
  }
  if (kind == 'tool' && toolId.isNotEmpty) {
    final int idx = next.lastIndexWhere((StreamTimelineBlock b) => b.kind == 'tool' && b.toolId == toolId);
    if (idx >= 0) {
      final StreamTimelineBlock prev = next[idx];
      next[idx] = prev.copyWith(
        name: toolName.isNotEmpty ? toolName : prev.name,
        status: toolStatus.isNotEmpty ? toolStatus : prev.status,
        summary: toolSummary.isNotEmpty ? toolSummary : prev.summary,
        detail: toolSummary.isNotEmpty ? toolSummary : prev.detail,
      );
      return List<StreamTimelineBlock>.unmodifiable(next);
    }
  } else if (kind != 'tool' && next.isNotEmpty && next.last.kind == kind) {
    final StreamTimelineBlock tail = next.last;
    next[next.length - 1] = tail.copyWith(text: '${tail.text}$textDelta');
    return List<StreamTimelineBlock>.unmodifiable(next);
  }
  final int nextSeq = next.isEmpty ? 1 : (next.last.seq + 1);
  next.add(StreamTimelineBlock(
    seq: nextSeq, kind: kind, text: textDelta, toolId: toolId,
    name: toolName, status: toolStatus, summary: toolSummary, detail: toolSummary,
  ));
  return List<StreamTimelineBlock>.unmodifiable(next);
}

/// Pure reducer extracting `blocks_json`, `finished_at_ms`, and `session_handoff`
/// metadata from `TOPIC_MSG`, `chat.snapshot`, or `chat.msg.history` payloads.
StreamTimelineState reduceStreamMessagePayload(
  StreamTimelineState base,
  Map<Object?, Object?> payload, {
  required int maxBlocksByMsgId,
  required int maxFinishedAtMsByMsgId,
  required int maxHandoffByMsgId,
  required int maxHandoffsByConv,
  required int maxHandoffsPerConv,
}) {
  final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
  final int msgId = (payload['msg_id'] as num?)?.toInt() ??
      (payload['id'] as num?)?.toInt() ??
      0;
  final String senderType =
      (payload['sender_type'] ?? '').toString().trim().toLowerCase();
  final bool isUser =
      senderType == 'human' || senderType == 'user' || payload['is_user'] == true;

  Map<int, List<StreamTimelineBlock>>? nextBlocksByMsg;
  Map<int, int>? nextFinishedByMsg;
  Map<int, int>? nextLastFinished;
  Map<int, SessionHandoffCard>? nextHandoffByMsg;
  Map<int, List<SessionHandoffCard>>? nextHandoffsByConv;

  final bool isTurnTrace = isTurnTracePayload(payload);
  final List<StreamTimelineBlock> parsedBlocks =
      StreamTimelineBlock.parseList(payload['blocks'] ?? payload['blocks_json']);
  if (msgId > 0) {
    if (parsedBlocks.isNotEmpty) {
      nextBlocksByMsg = putStreamLruMap(base.blocksByMsgId, msgId, parsedBlocks, maxBlocksByMsgId);
    } else if (!isUser &&
        !isTurnTrace &&
        !base.flushedMsgIds.contains(msgId) &&
        convId > 0 &&
        !base.blocksByMsgId.containsKey(msgId)) {
      final ResumedStreamRecord? live = base.liveByConv[convId];
      if (live != null && live.blocks.isNotEmpty) {
        nextBlocksByMsg = putStreamLruMap(base.blocksByMsgId, msgId, live.blocks, maxBlocksByMsgId);
      }
    }
  }

  final int finishedAtMs = (payload['finished_at_ms'] as num?)?.toInt() ?? 0;
  if (finishedAtMs > 0) {
    if (msgId > 0) {
      nextFinishedByMsg = putStreamLruMap(base.finishedAtMsByMsgId, msgId, finishedAtMs, maxFinishedAtMsByMsgId);
    }
    if (!isUser && !isTurnTrace && convId > 0 && !SessionHandoffCard.isSessionHandoffPayload(payload)) {
      final int prev = base.lastFinishedAtMsByConv[convId] ?? 0;
      if (finishedAtMs >= prev) {
        nextLastFinished = Map<int, int>.from(base.lastFinishedAtMsByConv)..[convId] = finishedAtMs;
      }
    }
  }

  final SessionHandoffCard? handoff = SessionHandoffCard.tryParse(payload);
  if (handoff != null) {
    if (handoff.msgId > 0) {
      nextHandoffByMsg = putStreamLruMap(base.handoffByMsgId, handoff.msgId, handoff, maxHandoffByMsgId);
    }
    if (handoff.convId > 0) {
      final List<SessionHandoffCard> existing = List<SessionHandoffCard>.from(
        base.handoffsByConv[handoff.convId] ?? const <SessionHandoffCard>[],
      );
      final int idx = existing.indexWhere(
        (SessionHandoffCard c) =>
            (handoff.msgId > 0 && c.msgId == handoff.msgId) ||
            (handoff.convSeq > 0 && c.convSeq == handoff.convSeq),
      );
      if (idx >= 0) {
        existing[idx] = handoff;
      } else {
        existing.add(handoff);
        existing.sort((SessionHandoffCard a, SessionHandoffCard b) => a.convSeq.compareTo(b.convSeq));
      }
      final List<SessionHandoffCard> bounded = existing.length > maxHandoffsPerConv
          ? existing.sublist(existing.length - maxHandoffsPerConv)
          : existing;
      nextHandoffsByConv = putStreamLruMap(
        base.handoffsByConv, handoff.convId, List<SessionHandoffCard>.unmodifiable(bounded), maxHandoffsByConv,
      );
    }
  }

  if (nextBlocksByMsg != null ||
      nextFinishedByMsg != null ||
      nextLastFinished != null ||
      nextHandoffByMsg != null ||
      nextHandoffsByConv != null) {
    return base.copyWith(
      blocksByMsgId: nextBlocksByMsg,
      finishedAtMsByMsgId: nextFinishedByMsg,
      lastFinishedAtMsByConv: nextLastFinished,
      handoffByMsgId: nextHandoffByMsg,
      handoffsByConv: nextHandoffsByConv,
    );
  }
  return base;
}

/// Parses active stream records from a `5929 chat.stream.resume` response payload.
List<ResumedStreamRecord> parseResumedStreamRecords(
  Map<String, Object?> resp, {
  int? localNowMs,
  required ServerClock clock,
}) {
  final List<ResumedStreamRecord> parsed = <ResumedStreamRecord>[];
  final Object? rawList = resp['active_streams'];
  if (rawList is List<Object?>) {
    for (final Object? item in rawList) {
      if (item is Map<Object?, Object?>) {
        final ResumedStreamRecord? rec = ResumedStreamRecord.tryFromJson(
          item, localNowMs: localNowMs, clock: clock,
        );
        if (rec != null) parsed.add(rec);
      }
    }
  } else if (resp['active'] == true && resp['active_stream'] is Map<Object?, Object?>) {
    final ResumedStreamRecord? rec = ResumedStreamRecord.tryFromJson(
      resp['active_stream']! as Map<Object?, Object?>, localNowMs: localNowMs, clock: clock,
    );
    if (rec != null) parsed.add(rec);
  }
  return parsed;
}

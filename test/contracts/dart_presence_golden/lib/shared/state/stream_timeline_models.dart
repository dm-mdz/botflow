import 'dart:convert';

import 'server_clock.dart';

/// Unified interleaved timeline block aligned with C11 `chat_msg.blocks_json` and
/// `5929 chat.stream.resume` (`{seq, kind, text?, ms?, tool_id?, name?, status?, summary?, detail?}`).
class StreamTimelineBlock {
  const StreamTimelineBlock({
    required this.seq,
    required this.kind,
    this.text = '',
    this.ms = 0,
    this.toolId = '',
    this.name = '',
    this.status = '',
    this.summary = '',
    this.detail = '',
  });

  final int seq;

  /// `'thinking'` | `'tool'` | `'text'`
  final String kind;
  final String text;
  final int ms;
  final String toolId;
  final String name;

  /// `'running'` | `'done'` | `'error'` (for `kind == 'tool'`)
  final String status;
  final String summary;
  final String detail;

  String get effectiveSummary => summary.isNotEmpty ? summary : detail;

  StreamTimelineBlock copyWith({
    int? seq,
    String? kind,
    String? text,
    int? ms,
    String? toolId,
    String? name,
    String? status,
    String? summary,
    String? detail,
  }) {
    return StreamTimelineBlock(
      seq: seq ?? this.seq,
      kind: kind ?? this.kind,
      text: text ?? this.text,
      ms: ms ?? this.ms,
      toolId: toolId ?? this.toolId,
      name: name ?? this.name,
      status: status ?? this.status,
      summary: summary ?? this.summary,
      detail: detail ?? this.detail,
    );
  }

  static StreamTimelineBlock? tryFromJson(
    Map<Object?, Object?> json, {
    int fallbackSeq = 1,
  }) {
    final String rawKind = (json['kind'] ?? '').toString().trim().toLowerCase();
    final String kind = switch (rawKind) {
      'thinking' || 'thought' => 'thinking',
      'tool' || 'tool_step' => 'tool',
      'text' || 'delta' => 'text',
      _ => '',
    };
    if (kind.isEmpty) {
      return null;
    }
    final int seq = (json['seq'] as num?)?.toInt() ??
        (json['block_seq'] as num?)?.toInt() ??
        fallbackSeq;
    final String rawSummary = (json['summary'] ?? '').toString();
    final String rawDetail = (json['detail'] ?? '').toString();
    return StreamTimelineBlock(
      seq: seq > 0 ? seq : fallbackSeq,
      kind: kind,
      text: (json['text'] ?? json['content'] ?? '').toString(),
      ms: (json['ms'] as num?)?.toInt() ?? (json['duration_ms'] as num?)?.toInt() ?? 0,
      toolId: (json['tool_id'] ?? json['id'] ?? '').toString().trim(),
      name: (json['name'] ?? '').toString().trim(),
      status: (json['status'] ?? '').toString().trim().toLowerCase(),
      summary: rawSummary.isNotEmpty ? rawSummary : rawDetail,
      detail: rawDetail.isNotEmpty ? rawDetail : rawSummary,
    );
  }

  /// Parses `blocks` (list) or `blocks_json` (JSON string or list) into ordered blocks.
  static List<StreamTimelineBlock> parseList(Object? raw) {
    List<Object?>? list;
    if (raw is List<Object?>) {
      list = raw;
    } else if (raw is String && raw.trim().isNotEmpty) {
      try {
        final Object? decoded = jsonDecode(raw);
        if (decoded is List<Object?>) {
          list = decoded;
        }
      } on Object {
        list = null;
      }
    }
    if (list == null || list.isEmpty) {
      return const <StreamTimelineBlock>[];
    }
    final List<StreamTimelineBlock> out = <StreamTimelineBlock>[];
    for (int i = 0; i < list.length; i += 1) {
      final Object? item = list[i];
      if (item is Map<Object?, Object?>) {
        final StreamTimelineBlock? blk = tryFromJson(item, fallbackSeq: i + 1);
        if (blk != null) {
          out.add(blk);
        }
      }
    }
    out.sort((StreamTimelineBlock a, StreamTimelineBlock b) => a.seq.compareTo(b.seq));
    return List<StreamTimelineBlock>.unmodifiable(out);
  }
}

/// Resumed or live turn stream metadata carrying `blocks`, `block_seq`, and `finished_at_ms` (`BF-497`).
class ResumedStreamRecord {
  const ResumedStreamRecord({
    required this.convId,
    required this.botId,
    required this.turnId,
    this.turnUid = '',
    required this.active,
    required this.phase,
    required this.startedAtMs,
    this.elapsedMs = 0,
    this.thinkingMs = 0,
    this.blockSeq = 0,
    this.finishedAtMs = 0,
    this.msgId = 0,
    this.convSeq = 0,
    this.text = '',
    this.thinking = '',
    this.blocks = const <StreamTimelineBlock>[],
    this.hasAuthoritativeStart = false,
  });

  final int convId;
  final int botId;
  final int turnId;
  final String turnUid;
  final bool active;
  final String phase;
  final int startedAtMs;
  final int elapsedMs;
  final int thinkingMs;
  final int blockSeq;
  final int finishedAtMs;
  final int msgId;
  final int convSeq;
  final String text;
  final String thinking;
  final List<StreamTimelineBlock> blocks;
  final bool hasAuthoritativeStart;

  ResumedStreamRecord copyWith({
    int? botId,
    int? turnId,
    String? turnUid,
    bool? active,
    String? phase,
    int? startedAtMs,
    int? elapsedMs,
    int? thinkingMs,
    int? blockSeq,
    int? finishedAtMs,
    int? msgId,
    int? convSeq,
    String? text,
    String? thinking,
    List<StreamTimelineBlock>? blocks,
    bool? hasAuthoritativeStart,
  }) {
    return ResumedStreamRecord(
      convId: convId,
      botId: botId ?? this.botId,
      turnId: turnId ?? this.turnId,
      turnUid: turnUid ?? this.turnUid,
      active: active ?? this.active,
      phase: phase ?? this.phase,
      startedAtMs: startedAtMs ?? this.startedAtMs,
      elapsedMs: elapsedMs ?? this.elapsedMs,
      thinkingMs: thinkingMs ?? this.thinkingMs,
      blockSeq: blockSeq ?? this.blockSeq,
      finishedAtMs: finishedAtMs ?? this.finishedAtMs,
      msgId: msgId ?? this.msgId,
      convSeq: convSeq ?? this.convSeq,
      text: text ?? this.text,
      thinking: thinking ?? this.thinking,
      blocks: blocks ?? this.blocks,
      hasAuthoritativeStart:
          hasAuthoritativeStart ?? this.hasAuthoritativeStart,
    );
  }

  static ResumedStreamRecord? tryFromJson(
    Map<Object?, Object?> json, {
    int? localNowMs,
    ServerClock? clock,
  }) {
    final int convId = (json['conv_id'] as num?)?.toInt() ?? 0;
    if (convId <= 0) {
      return null;
    }
    final int botId = (json['bot_id'] as num?)?.toInt() ?? 0;
    final int turnId = (json['turn_id'] as num?)?.toInt() ?? 0;
    final String turnUid =
        (json['turn_uid'] ?? json['turnUid'] ?? '').toString().trim();
    final String phase = (json['phase'] ?? 'streaming').toString().trim().toLowerCase();
    final bool active = json['active'] is bool
        ? json['active']! as bool
        : (phase != 'done' && phase != 'error' && phase != 'cancelled');
    final List<StreamTimelineBlock> blocks =
        StreamTimelineBlock.parseList(json['blocks'] ?? json['blocks_json']);
    int maxSeq = (json['block_seq'] as num?)?.toInt() ?? 0;
    for (final StreamTimelineBlock b in blocks) {
      if (b.seq > maxSeq) {
        maxSeq = b.seq;
      }
    }
    final String text =
        (json['reply_text'] ?? json['text'] ?? json['content'] ?? '').toString();
    final String thinking =
        (json['thinking'] ?? json['thinking_text'] ?? '').toString();
    final int rawTurnStarted = (json['turn_started_ms'] as num?)?.toInt() ??
        (json['started_at_ms'] as num?)?.toInt() ??
        0;
    final int itemServerNowMs = (json['server_now_ms'] as num?)?.toInt() ??
        (json['serverNowMs'] as num?)?.toInt() ??
        0;
    final int rawElapsedMs = (json['elapsed_ms'] as num?)?.toInt() ?? 0;
    final ({int anchorStartMs, bool authoritative}) resolvedStart =
        (rawTurnStarted > 0 || itemServerNowMs >= kMinValidEpochMs || rawElapsedMs > 0)
            ? (clock ?? ServerClock.instance).resolveStreamLocalAnchorStartMs(
                turnStartedMs: rawTurnStarted,
                itemServerNowMs: itemServerNowMs,
                elapsedMs: rawElapsedMs,
                localNowMs: localNowMs,
              )
            : (anchorStartMs: 0, authoritative: false);
    return ResumedStreamRecord(
      convId: convId,
      botId: botId,
      turnId: turnId,
      turnUid: turnUid,
      active: active,
      phase: phase.isEmpty ? 'streaming' : phase,
      startedAtMs: resolvedStart.anchorStartMs,
      hasAuthoritativeStart: resolvedStart.authoritative,
      elapsedMs: rawElapsedMs,
      thinkingMs: (json['thinking_ms'] as num?)?.toInt() ?? 0,
      blockSeq: maxSeq,
      finishedAtMs: (json['finished_at_ms'] as num?)?.toInt() ?? 0,
      msgId: (json['msg_id'] as num?)?.toInt() ?? 0,
      convSeq: (json['conv_seq'] as num?)?.toInt() ?? 0,
      text: text,
      thinking: thinking,
      blocks: blocks,
    );
  }
}

/// Normalized `BF-490` seamless handoff anchor metadata (`msg_kind == 'session_handoff'` + `card_json`).
class SessionHandoffCard {
  const SessionHandoffCard({
    required this.kind,
    required this.summary,
    required this.oldSess,
    required this.newSess,
    required this.reason,
    this.handoffSeq = 0,
    this.msgId = 0,
    this.convId = 0,
    this.convSeq = 0,
    this.createdAtMs = 0,
  });

  final String kind;
  final String summary;
  final String oldSess;
  final String newSess;
  final String reason;
  final int handoffSeq;
  final int msgId;
  final int convId;
  final int convSeq;
  final int createdAtMs;

  String get reasonLabel => switch (reason.trim().toLowerCase()) {
        'context_high' || 'context_watermark' || 'watermark' => '上下文水位高',
        'manual' => '手动换班',
        'blocker_loop' || 'blocker' => '卡点自愈',
        'compact_limit' || 'compact_exhausted' => '压缩达上限',
        '' => '会话交接',
        _ => reason.trim(),
      };

  static Map<String, Object?>? parseCardJsonMap(Object? raw) {
    if (raw is Map<Object?, Object?>) {
      final Map<String, Object?> out = <String, Object?>{};
      raw.forEach((Object? k, Object? v) {
        if (k != null) {
          out[k.toString()] = v;
        }
      });
      return out;
    }
    if (raw is String && raw.trim().isNotEmpty) {
      try {
        final Object? decoded = jsonDecode(raw);
        if (decoded is Map<Object?, Object?>) {
          final Map<String, Object?> out = <String, Object?>{};
          decoded.forEach((Object? k, Object? v) {
            if (k != null) {
              out[k.toString()] = v;
            }
          });
          return out;
        }
      } on Object {
        return null;
      }
    }
    return null;
  }

  /// Returns true when a wire message payload represents a `BF-490` session handoff divider.
  static bool isSessionHandoffPayload(Map<Object?, Object?> payload) {
    final String msgKind = (payload['msg_kind'] ?? '').toString().trim().toLowerCase();
    final String kind = (payload['kind'] ?? '').toString().trim().toLowerCase();
    if (msgKind == 'session_handoff' || kind == 'session_handoff') {
      return true;
    }
    final Map<String, Object?>? card = parseCardJsonMap(payload['card_json'] ?? payload['card']);
    if (card != null && (card['kind'] ?? '').toString().trim().toLowerCase() == 'handoff') {
      return true;
    }
    return false;
  }

  /// Parses `msg_kind == 'session_handoff'` & `card_json` (`kind/summary/old_sess/new_sess/reason`).
  static SessionHandoffCard? tryParse(Map<Object?, Object?> payload) {
    if (!isSessionHandoffPayload(payload)) {
      return null;
    }
    final Map<String, Object?> card =
        parseCardJsonMap(payload['card_json'] ?? payload['card']) ??
            const <String, Object?>{};
    final String rawKind = (card['kind'] ?? 'handoff').toString().trim();
    final String summary = (card['summary'] ??
            payload['body_text'] ??
            payload['content'] ??
            payload['text'] ??
            '')
        .toString()
        .trim();
    final String oldSess = (card['old_sess'] ?? payload['old_sess'] ?? '').toString().trim();
    final String newSess = (card['new_sess'] ?? payload['new_sess'] ?? '').toString().trim();
    final String reason = (card['reason'] ?? payload['reason'] ?? '').toString().trim();
    final int msgId = (payload['msg_id'] as num?)?.toInt() ??
        (payload['id'] as num?)?.toInt() ??
        0;
    final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
    final int convSeq = (payload['conv_seq'] as num?)?.toInt() ?? 0;
    final int handoffSeq = (payload['handoff_seq'] as num?)?.toInt() ??
        (card['handoff_seq'] as num?)?.toInt() ??
        0;
    final int createdAtMs = (payload['created_ms'] as num?)?.toInt() ??
        (payload['created_at_ms'] as num?)?.toInt() ??
        0;
    return SessionHandoffCard(
      kind: rawKind.isEmpty ? 'handoff' : rawKind,
      summary: summary,
      oldSess: oldSess,
      newSess: newSess,
      reason: reason,
      handoffSeq: handoffSeq,
      msgId: msgId,
      convId: convId,
      convSeq: convSeq,
      createdAtMs: createdAtMs,
    );
  }
}

/// Parsed `BF-554` / `BF-721` `card_json` metadata for `turn_trace`, `fed_msg_ids`, `kind`, and `reason`.
({
  bool isTurnTrace,
  int traceStepCount,
  int traceThinkingMs,
  List<int> fedMsgIds,
  String cardKind,
  String cardReason,
}) parseMessageCardMeta(Map<Object?, Object?> payload) {
  final String msgKind =
      (payload['msg_kind'] ?? '').toString().trim().toLowerCase();
  final Map<String, Object?>? card =
      SessionHandoffCard.parseCardJsonMap(payload['card_json'] ?? payload['card']);
  final bool isTrace = msgKind == 'turn_trace' || (card?['trace'] == true);
  final int stepCount = (card?['step_count'] as num?)?.toInt() ?? 0;
  final int thinkingMs = (card?['thinking_ms'] as num?)?.toInt() ??
      (payload['thinking_ms'] as num?)?.toInt() ??
      0;
  final String cardKind = (card?['kind'] ?? '').toString().trim().toLowerCase();
  final String cardReason = (card?['reason'] ?? '').toString().trim();
  final List<int> fedIds = <int>[];
  final Set<int> seen = <int>{};
  final Object? rawFed = card?['fed_msg_ids'] ?? payload['fed_msg_ids'];
  if (rawFed is List<Object?>) {
    for (final Object? item in rawFed) {
      final int id = (item as num?)?.toInt() ?? 0;
      if (id > 0 && seen.add(id)) {
        fedIds.add(id);
      }
    }
  }
  return (
    isTurnTrace: isTrace,
    traceStepCount: stepCount > 0 ? stepCount : 0,
    traceThinkingMs: thinkingMs > 0 ? thinkingMs : 0,
    fedMsgIds: List<int>.unmodifiable(fedIds),
    cardKind: cardKind,
    cardReason: cardReason,
  );
}

bool isTurnTracePayload(Map<Object?, Object?> payload) =>
    parseMessageCardMeta(payload).isTurnTrace;

/// Downstream shared state for `BF-497` (`blocks` / `block_seq` / `finished_at_ms`),
/// `BF-490` (`session_handoff` / `card_json`), and `BF-554` (`flushedMsgIds`).
class StreamTimelineState {
  const StreamTimelineState({
    this.liveByConv = const <int, ResumedStreamRecord>{},
    this.blocksByMsgId = const <int, List<StreamTimelineBlock>>{},
    this.finishedAtMsByMsgId = const <int, int>{},
    this.lastFinishedAtMsByConv = const <int, int>{},
    this.handoffByMsgId = const <int, SessionHandoffCard>{},
    this.handoffsByConv = const <int, List<SessionHandoffCard>>{},
    this.flushedMsgIds = const <int>{},
  });

  const StreamTimelineState.empty() : this();

  final Map<int, ResumedStreamRecord> liveByConv;
  final Map<int, List<StreamTimelineBlock>> blocksByMsgId;
  final Map<int, int> finishedAtMsByMsgId;
  final Map<int, int> lastFinishedAtMsByConv;
  final Map<int, SessionHandoffCard> handoffByMsgId;
  final Map<int, List<SessionHandoffCard>> handoffsByConv;
  final Set<int> flushedMsgIds;

  ResumedStreamRecord? liveForConv(int convId) => liveByConv[convId];

  List<StreamTimelineBlock> blocksForConv(int convId) =>
      liveByConv[convId]?.blocks ?? const <StreamTimelineBlock>[];

  List<StreamTimelineBlock> blocksForMessage(int msgId) =>
      blocksByMsgId[msgId] ?? const <StreamTimelineBlock>[];

  int finishedAtMsForMessage(int msgId) => finishedAtMsByMsgId[msgId] ?? 0;

  int lastFinishedAtMsForConv(int convId) => lastFinishedAtMsByConv[convId] ?? 0;

  SessionHandoffCard? handoffForMessage(int msgId) => handoffByMsgId[msgId];

  List<SessionHandoffCard> handoffsForConv(int convId) =>
      handoffsByConv[convId] ?? const <SessionHandoffCard>[];

  StreamTimelineState copyWith({
    Map<int, ResumedStreamRecord>? liveByConv,
    Map<int, List<StreamTimelineBlock>>? blocksByMsgId,
    Map<int, int>? finishedAtMsByMsgId,
    Map<int, int>? lastFinishedAtMsByConv,
    Map<int, SessionHandoffCard>? handoffByMsgId,
    Map<int, List<SessionHandoffCard>>? handoffsByConv,
    Set<int>? flushedMsgIds,
  }) {
    return StreamTimelineState(
      liveByConv: liveByConv ?? this.liveByConv,
      blocksByMsgId: blocksByMsgId ?? this.blocksByMsgId,
      finishedAtMsByMsgId: finishedAtMsByMsgId ?? this.finishedAtMsByMsgId,
      lastFinishedAtMsByConv: lastFinishedAtMsByConv ?? this.lastFinishedAtMsByConv,
      handoffByMsgId: handoffByMsgId ?? this.handoffByMsgId,
      handoffsByConv: handoffsByConv ?? this.handoffsByConv,
      flushedMsgIds: flushedMsgIds ?? this.flushedMsgIds,
    );
  }
}

/// Builds deduplicated synthetic `TOPIC_TURN_STREAM` batch payloads from a
/// `5929 chat.stream.resume` [ResumedStreamRecord] (`BF-497` / `BF-630`).
List<Map<String, Object?>> buildResumeTurnStreamPayloads({
  required ResumedStreamRecord rec,
  required String prevText,
  required String prevThink,
}) {
  final List<Map<String, Object?>> out = <Map<String, Object?>>[];
  final Map<String, Object?> common = <String, Object?>{
    'conv_id': rec.convId,
    'bot_id': rec.botId,
    'turn_id': rec.turnId,
    if (rec.turnUid.isNotEmpty) 'turn_uid': rec.turnUid,
    if (rec.msgId > 0) 'msg_id': rec.msgId,
    if (rec.convSeq > 0) 'conv_seq': rec.convSeq,
  };
  out.add(<String, Object?>{
    ...common,
    'kind': 'phase',
    'phase': rec.phase,
    if (rec.startedAtMs > 0) 'started_at_ms': rec.startedAtMs,
    if (rec.startedAtMs > 0) 'local_anchor_start': true,
    if (rec.hasAuthoritativeStart) 'has_authoritative_start': true,
    if (rec.blockSeq > 0) 'block_seq': rec.blockSeq,
  });
  if (rec.thinking.isNotEmpty) {
    final String delta = rec.thinking.startsWith(prevThink)
        ? rec.thinking.substring(prevThink.length)
        : (prevThink.isEmpty ? rec.thinking : '');
    if (delta.isNotEmpty) {
      out.add(<String, Object?>{
        ...common,
        'kind': 'thinking',
        'delta': delta,
        if (rec.startedAtMs > 0) 'started_at_ms': rec.startedAtMs,
        if (rec.startedAtMs > 0) 'local_anchor_start': true,
        if (rec.hasAuthoritativeStart) 'has_authoritative_start': true,
      });
    }
  }
  for (final StreamTimelineBlock blk in rec.blocks) {
    if (blk.kind == 'tool') {
      out.add(<String, Object?>{
        ...common,
        'kind': 'tool_step',
        'block_seq': blk.seq,
        'tool_id': blk.toolId,
        'name': blk.name.isNotEmpty ? blk.name : 'tool',
        'status': blk.status.isNotEmpty ? blk.status : 'running',
        'detail': blk.effectiveSummary,
        'summary': blk.effectiveSummary,
        if (rec.startedAtMs > 0) 'started_at_ms': rec.startedAtMs,
        if (rec.startedAtMs > 0) 'local_anchor_start': true,
        if (rec.hasAuthoritativeStart) 'has_authoritative_start': true,
      });
    }
  }
  if (rec.text.isNotEmpty) {
    final String delta = rec.text.startsWith(prevText)
        ? rec.text.substring(prevText.length)
        : (prevText.isEmpty ? rec.text : '');
    if (delta.isNotEmpty) {
      out.add(<String, Object?>{
        ...common,
        'kind': 'delta',
        'delta': delta,
        if (rec.startedAtMs > 0) 'started_at_ms': rec.startedAtMs,
        if (rec.startedAtMs > 0) 'local_anchor_start': true,
        if (rec.hasAuthoritativeStart) 'has_authoritative_start': true,
        if (rec.blockSeq > 0) 'block_seq': rec.blockSeq,
      });
    }
  }
  return out;
}

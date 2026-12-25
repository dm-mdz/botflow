import 'chat_models.dart';
import 'chat_ordered_pipe.dart';
import 'chat_queue_helpers.dart';
import 'stream_handoff_state.dart';

/// Normalizes a C11 message wire object (from `chat.msg.history`, `TOPIC_MSG`,
/// or `chat.snapshot`) into a [ChatMessage] without dropping attachments or `reply_to_msg_id`.
ChatMessage parseWireChatMessage(
  Map<Object?, Object?> entry, {
  required int fallbackConvId,
  String botDisplayName = 'Bot',
  int? elapsedMs,
  String? thinkingSummary,
  List<String> processSteps = const <String>[],
  List<StreamTimelineBlock> fallbackBlocks = const <StreamTimelineBlock>[],
  int fallbackFinishedAtMs = 0,
}) {
  final int convId = (entry['conv_id'] as num?)?.toInt() ?? fallbackConvId;
  final int seq = (entry['conv_seq'] as num?)?.toInt() ?? 0;
  final int msgId = (entry['msg_id'] as num?)?.toInt() ??
      (entry['id'] as num?)?.toInt() ??
      seq;
  final String senderType =
      (entry['sender_type'] ?? entry['sender_role'] ?? '').toString().trim().toLowerCase();
  final int senderBotId = (entry['sender_bot_id'] as num?)?.toInt() ??
      (entry['bot_id'] as num?)?.toInt() ??
      0;
  final String rawMsgKind =
      (entry['msg_kind'] ?? '').toString().trim().toLowerCase();
  final SessionHandoffCard? handoffCard = SessionHandoffCard.tryParse(entry);
  final ({
    bool isTurnTrace,
    int traceStepCount,
    int traceThinkingMs,
    List<int> fedMsgIds,
    String cardKind,
    String cardReason,
  }) cardMeta = parseMessageCardMeta(entry);
  final String msgKind = rawMsgKind.isNotEmpty
      ? rawMsgKind
      : (handoffCard != null
          ? 'session_handoff'
          : (cardMeta.isTurnTrace ? 'turn_trace' : ''));
  final bool isUser = !SessionHandoffCard.isSessionHandoffPayload(entry) &&
      !cardMeta.isTurnTrace &&
      (senderType == 'human' ||
          senderType == 'user' ||
          entry['is_user'] == true);
  final List<ChatAttachmentRef> atts = ChatAttachmentRef.parseList(
    entry['attachments'],
    entry['attachments_json'],
  );
  final bool isBotSender = senderBotId > 0 ||
      senderType == 'bot' ||
      senderType == 'assistant';
  final bool isSystem = !isUser &&
      !isBotSender &&
      handoffCard == null &&
      !cardMeta.isTurnTrace &&
      (senderType == 'system' || msgKind == 'system');
  final String bodyText =
      (entry['body_text'] ?? entry['content'] ?? entry['text'] ?? '').toString();
  final String msgUid =
      (entry['msg_uid'] ?? entry['msgUid'] ?? '').toString().trim();
  final String clientMsgId = (entry['client_msg_id']?.toString().isNotEmpty == true)
      ? entry['client_msg_id'].toString().trim()
      : 'srv_${convId}_${msgId > 0 ? msgId : seq}';
  final int replyToMsgId = (entry['reply_to_msg_id'] as num?)?.toInt() ??
      (entry['reply_to'] as num?)?.toInt() ??
      0;
  final int turnId = (entry['turn_id'] as num?)?.toInt() ?? 0;
  final int fedTurnId = (entry['fed_turn_id'] as num?)?.toInt() ?? 0;
  final int createdMs = (entry['created_ms'] as num?)?.toInt() ??
      (entry['created_at_ms'] as num?)?.toInt() ??
      0;
  final int wireFinishedAtMs =
      (entry['finished_at_ms'] as num?)?.toInt() ?? 0;
  final int resolvedFinishedAtMs =
      wireFinishedAtMs > 0 ? wireFinishedAtMs : fallbackFinishedAtMs;
  final List<StreamTimelineBlock> parsedBlocks =
      StreamTimelineBlock.parseList(entry['blocks'] ?? entry['blocks_json']);
  final List<StreamTimelineBlock> resolvedBlocks =
      parsedBlocks.isNotEmpty ? parsedBlocks : fallbackBlocks;
  final String status = (entry['status'] ?? '').toString().trim();
  final String msgStatus = normalizeMsgStatus(entry['status'], fallback: 'done');
  final String queueState = normalizeQueueState(
    entry['queue_state'],
    entry['status'],
  );
  // BF-385: preserve persisted thinking / thinking_text / thinking_ms from wire.
  final String wireThinking = (entry['thinking_text'] ??
          entry['thinking'] ??
          entry['thinking_summary'] ??
          '')
      .toString()
      .trim();
  final String? resolvedThinking =
      (thinkingSummary != null && thinkingSummary.trim().isNotEmpty)
          ? thinkingSummary
          : (wireThinking.isNotEmpty ? wireThinking : null);
  final int wireElapsed = (entry['elapsed_ms'] as num?)?.toInt() ??
      (entry['thinking_ms'] as num?)?.toInt() ??
      0;
  final int? resolvedElapsed =
      (elapsedMs != null && elapsedMs > 0)
          ? elapsedMs
          : (wireElapsed > 0 ? wireElapsed : null);

  return ChatMessage(
    convId: convId,
    convSeq: seq,
    msgId: msgId,
    msgUid: msgUid,
    senderBotId: senderBotId > 0 ? senderBotId : 0,
    msgKind: msgKind,
    handoffCard: handoffCard,
    blocks: resolvedBlocks,
    finishedAtMs: resolvedFinishedAtMs > 0 ? resolvedFinishedAtMs : 0,
    clientMsgId: clientMsgId,
    senderName: isUser
        ? '我'
        : ((entry['sender_name']?.toString().isNotEmpty == true)
            ? entry['sender_name'].toString()
            : (isSystem ? 'BotFlow 系统' : botDisplayName)),
    isUser: isUser,
    content: bodyText,
    createdAtMs: createdMs,
    replyToMsgId: replyToMsgId > 0 ? replyToMsgId : null,
    turnId: turnId > 0 ? turnId : null,
    fedTurnId: fedTurnId > 0 ? fedTurnId : null,
    queueState: queueState,
    msgStatus: msgStatus,
    status: status.isNotEmpty ? status : null,
    elapsedMs: resolvedElapsed,
    isStreaming: msgStatus == 'streaming',
    thinkingSummary: resolvedThinking,
    processSteps: processSteps,
    attachments: atts,
    steered: parseSteeredFlag(entry),
    isSystem: isSystem,
    cardKind: cardMeta.cardKind,
    cardReason: cardMeta.cardReason,
    fedMsgIds: cardMeta.fedMsgIds,
    traceStepCount: cardMeta.traceStepCount,
    traceThinkingMs: cardMeta.traceThinkingMs,
  );
}

/// Parses `chat.slash.list(5923)` response payload into [SlashCommandItem]s.
List<SlashCommandItem> parseSlashCommandsResponse(Map<String, Object?> resp) {
  final Object? raw = resp['items'] ?? resp['commands'];
  if (raw is! List<Object?> || raw.isEmpty) {
    return const <SlashCommandItem>[];
  }
  final List<SlashCommandItem> items = <SlashCommandItem>[];
  for (final Object? entry in raw) {
    if (entry is Map<Object?, Object?>) {
      final String name = (entry['name'] ?? '').toString().trim();
      if (name.isEmpty) continue;
      items.add(
        SlashCommandItem(
          name: name.startsWith('/') ? name : '/$name',
          layer: (entry['layer'] ?? 'builtin').toString(),
          description: (entry['description'] ?? '').toString(),
          argHint: (entry['arg_hint'] ?? '').toString(),
        ),
      );
    }
  }
  return items;
}

/// Returns `true` when a wire push payload is an M3 `sync` control signal.
bool isWireSyncPayload(Map<String, Object?> payload) {
  final String event = (payload['event'] ?? '').toString().trim().toLowerCase();
  final String action = (payload['action'] ?? '').toString().trim().toLowerCase();
  final String kind = (payload['kind'] ?? '').toString().trim().toLowerCase();
  return event == 'sync' || action == 'sync' || kind == 'sync';
}

/// Returns `true` when a `TOPIC_MSG` wire payload carries inline renderable body,
/// streaming/thinking/blocks progress, structured card, attachments, or a handoff anchor.
bool wirePayloadHasMsgBody(Map<String, Object?> payload) {
  if (SessionHandoffCard.isSessionHandoffPayload(payload) ||
      normalizeMsgStatus(payload['status'], fallback: '') == 'streaming') {
    return true;
  }
  const List<String> textKeys = <String>[
    'body_text', 'content', 'text', 'thinking_text', 'thinking',
  ];
  for (final String k in textKeys) {
    final Object? v = payload[k];
    if (v is String && v.isNotEmpty) return true;
  }
  final Object? blocks = payload['blocks_json'] ?? payload['blocks'];
  if ((blocks is List<Object?> && blocks.isNotEmpty) ||
      (blocks is String && blocks.trim().length > 2)) {
    return true;
  }
  final Object? card = payload['card_json'] ?? payload['card'];
  if ((card is String && card.trim().length > 2) ||
      (card is Map<Object?, Object?> && card.isNotEmpty)) {
    return true;
  }
  final Object? att = payload['attachments'] ?? payload['attachments_json'];
  if (att is List<Object?> && att.isNotEmpty) {
    return true;
  }
  if (att is String) {
    final String trimmed = att.trim();
    return trimmed.length > 2 && trimmed != '[]' && trimmed != 'null';
  }
  return false;
}

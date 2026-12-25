import 'chat_attachment_model.dart';
import 'chat_stream_models.dart';
import 'chat_telemetry_models.dart';
import 'stream_timeline_models.dart';

export 'chat_attachment_model.dart';
export 'chat_stream_models.dart';
export 'chat_telemetry_models.dart';
export 'tool_path_format.dart' show formatToolStepDisplayName;

/// Three-layer slash command descriptor returned by `chat.slash.list(5923)`.
class SlashCommandItem {
  const SlashCommandItem({
    required this.name,
    required this.layer,
    required this.description,
    this.argHint = '',
  });

  final String name;

  /// `builtin` | `acp` | `skill`
  final String layer;
  final String description;
  final String argHint;
}

/// A chat message ordered strictly by primary-assigned `convSeq ASC`
/// and deduplicated by `clientMsgId`.
class ChatMessage {
  const ChatMessage({
    required this.convId,
    required this.convSeq,
    required this.clientMsgId,
    required this.senderName,
    required this.isUser,
    required this.content,
    required this.createdAtMs,
    this.msgId = 0,
    this.msgUid = '',
    this.turnUid = '',
    this.abortReason = '',
    this.senderBotId = 0,
    this.msgKind = '',
    this.handoffCard,
    this.blocks = const <StreamTimelineBlock>[],
    this.finishedAtMs = 0,
    this.replyToSeq,
    this.replyToMsgId,
    this.turnId,
    this.fedTurnId,
    this.queueState = 'SENT',
    this.msgStatus = 'done',
    this.status,
    this.elapsedMs,
    this.isStreaming = false,
    this.thinkingSummary,
    this.processSteps = const <String>[],
    this.appStreamCard,
    this.attachments = const <ChatAttachmentRef>[],
    this.steered = false,
    this.isSystem = false,
    this.cardKind = '',
    this.cardReason = '',
    this.fedMsgIds = const <int>[],
    this.traceStepCount = 0,
    this.traceThinkingMs = 0,
  });

  final int convId;
  final int convSeq;
  final String clientMsgId;
  final String senderName;
  final bool isUser;
  final String content;
  final int createdAtMs;
  final int msgId;
  final String msgUid;
  final String turnUid;
  final String abortReason;
  final int senderBotId;
  final String msgKind;
  final SessionHandoffCard? handoffCard;
  final List<StreamTimelineBlock> blocks;
  final int finishedAtMs;
  final int? replyToSeq;
  final int? replyToMsgId;
  final int? turnId;
  final int? fedTurnId;
  final String queueState;
  final String msgStatus;
  final String? status;
  final int? elapsedMs;
  final bool isStreaming;
  final String? thinkingSummary;
  final List<String> processSteps;
  final ChatAppStreamData? appStreamCard;
  final List<ChatAttachmentRef> attachments;
  final bool steered;
  final bool isSystem;
  final String cardKind;
  final String cardReason;
  final List<int> fedMsgIds;
  final int traceStepCount;
  final int traceThinkingMs;

  bool get isSessionHandoff =>
      msgKind == 'session_handoff' || handoffCard != null;

  bool get isTurnTrace => msgKind == 'turn_trace';

  bool get isStreamingStatus => msgStatus == 'streaming' || isStreaming;

  bool get isAbortedOrInterrupted =>
      msgStatus == 'aborted' || msgStatus == 'interrupted';

  /// True ONLY when an aborted/interrupted turn ended due to crash/timeout
  /// (NEVER user-requested stop or human preemption — `BF-639-D`).
  bool get isCrashOrTimeoutAbort {
    if (!isAbortedOrInterrupted) {
      return false;
    }
    final String reason = abortReason.trim().toLowerCase();
    return reason != 'user_stop' &&
        reason != 'preempt_human' &&
        reason != 'superseded';
  }

  bool get isErrorStatus => msgStatus == 'error';

  bool get isSystemMessage =>
      !isUser &&
      !isSessionHandoff &&
      !isTurnTrace &&
      senderBotId <= 0 &&
      (isSystem || msgKind == 'system');

  ChatMessage copyWith({
    int? convSeq,
    String? clientMsgId,
    String? senderName,
    bool? isUser,
    int? createdAtMs,
    int? msgId,
    String? msgUid,
    String? turnUid,
    String? abortReason,
    int? senderBotId,
    String? msgKind,
    SessionHandoffCard? handoffCard,
    List<StreamTimelineBlock>? blocks,
    int? finishedAtMs,
    int? replyToSeq,
    int? replyToMsgId,
    int? turnId,
    int? fedTurnId,
    String? queueState,
    String? msgStatus,
    String? status,
    int? elapsedMs,
    String? content,
    bool? isStreaming,
    String? thinkingSummary,
    List<String>? processSteps,
    ChatAppStreamData? appStreamCard,
    List<ChatAttachmentRef>? attachments,
    bool? steered,
    bool? isSystem,
    String? cardKind,
    String? cardReason,
    List<int>? fedMsgIds,
    int? traceStepCount,
    int? traceThinkingMs,
  }) {
    return ChatMessage(
      convId: convId,
      convSeq: convSeq ?? this.convSeq,
      clientMsgId: clientMsgId ?? this.clientMsgId,
      senderName: senderName ?? this.senderName,
      isUser: isUser ?? this.isUser,
      content: content ?? this.content,
      createdAtMs: createdAtMs ?? this.createdAtMs,
      msgId: msgId ?? this.msgId,
      msgUid: msgUid ?? this.msgUid,
      turnUid: turnUid ?? this.turnUid,
      abortReason: abortReason ?? this.abortReason,
      senderBotId: senderBotId ?? this.senderBotId,
      msgKind: msgKind ?? this.msgKind,
      handoffCard: handoffCard ?? this.handoffCard,
      blocks: blocks ?? this.blocks,
      finishedAtMs: finishedAtMs ?? this.finishedAtMs,
      replyToSeq: replyToSeq ?? this.replyToSeq,
      replyToMsgId: replyToMsgId ?? this.replyToMsgId,
      turnId: turnId ?? this.turnId,
      fedTurnId: fedTurnId ?? this.fedTurnId,
      queueState: queueState ?? this.queueState,
      msgStatus: msgStatus ?? this.msgStatus,
      status: status ?? this.status,
      elapsedMs: elapsedMs ?? this.elapsedMs,
      isStreaming: isStreaming ?? this.isStreaming,
      thinkingSummary: thinkingSummary ?? this.thinkingSummary,
      processSteps: processSteps ?? this.processSteps,
      appStreamCard: appStreamCard ?? this.appStreamCard,
      attachments: attachments ?? this.attachments,
      steered: steered ?? this.steered,
      isSystem: isSystem ?? this.isSystem,
      cardKind: cardKind ?? this.cardKind,
      cardReason: cardReason ?? this.cardReason,
      fedMsgIds: fedMsgIds ?? this.fedMsgIds,
      traceStepCount: traceStepCount ?? this.traceStepCount,
      traceThinkingMs: traceThinkingMs ?? this.traceThinkingMs,
    );
  }
}

/// Authoritative server-queued message that can be withdrawn via `chat.msg.withdraw(5921)`.
class QueuedMessage {
  const QueuedMessage({
    required this.queueId,
    required this.convId,
    required this.clientMsgId,
    required this.text,
    required this.enqueuedAtMs,
    this.msgId = 0,
    this.convSeq = 0,
    this.attachments = const <ChatAttachmentRef>[],
  });

  final String queueId;
  final int convId;
  final String clientMsgId;
  final String text;
  final int enqueuedAtMs;
  final int msgId;
  final int convSeq;
  final List<ChatAttachmentRef> attachments;

  QueuedMessage copyWith({
    String? text,
    int? msgId,
    int? convSeq,
    List<ChatAttachmentRef>? attachments,
  }) {
    return QueuedMessage(
      queueId: queueId,
      convId: convId,
      clientMsgId: clientMsgId,
      text: text ?? this.text,
      enqueuedAtMs: enqueuedAtMs,
      msgId: msgId ?? this.msgId,
      convSeq: convSeq ?? this.convSeq,
      attachments: attachments ?? this.attachments,
    );
  }
}

/// Search hit normalized from C11 `chat.msg.search(5912)` (`{msg_id, conv_id, conv_seq, snippet}`).
class ChatSearchHit {
  const ChatSearchHit({
    required this.msgId,
    required this.convId,
    required this.convSeq,
    required this.snippet,
  });

  final int msgId;
  final int convId;
  final int convSeq;
  final String snippet;
}

/// Unified chat state keyed by `convId`. Drafts live here in Riverpod so
/// layout changes preserve unsent text without data loss.
class ChatState {
  const ChatState({
    required this.activeConvId,
    required this.messagesByConv,
    required this.queuedByConv,
    required this.draftsByConv,
    required this.usageByConv,
    required this.compactionsByConv,
    this.pendingAttachmentsByConv = const <int, List<ChatAttachmentRef>>{},
    this.streamsByConv = const <int, TurnStreamSnapshot>{},
    this.replyTargetByConv = const <int, ChatMessage>{},
    this.lastTurnStatusByConv = const <int, String>{},
    this.hasMoreHistoryByConv = const <int, bool>{},
    this.loadingOlderByConv = const <int, bool>{},
    this.slashCommands = defaultSlashCommands,
    this.searchQuery = '',
    this.searchHits = const <ChatSearchHit>[],
    this.vendorNotice,
    this.lastWithdrawNotice,
    this.lastSendError,
  });

  const ChatState.empty()
      : this(
          activeConvId: 0,
          messagesByConv: const <int, List<ChatMessage>>{},
          queuedByConv: const <int, List<QueuedMessage>>{},
          draftsByConv: const <int, String>{},
          usageByConv: const <int, ContextUsage>{},
          compactionsByConv: const <int, List<CompactionMarker>>{},
        );

  static const List<SlashCommandItem> defaultSlashCommands = <SlashCommandItem>[
    SlashCommandItem(
      name: '/compact',
      layer: 'builtin',
      description: '压缩当前对话上下文（自动平滑降级）',
    ),
    SlashCommandItem(
      name: '/clear',
      layer: 'builtin',
      description: '开启新上下文会话并保留历史记录',
    ),
    SlashCommandItem(
      name: '/status',
      layer: '引擎',
      description: '查看当前 Bot 运行电脑、模型与额度状态',
    ),
    SlashCommandItem(
      name: '/review',
      layer: 'skill',
      description: '按团队评审清单审查当前变更',
      argHint: '[target]',
    ),
  ];

  final int activeConvId;
  final Map<int, List<ChatMessage>> messagesByConv;
  final Map<int, List<QueuedMessage>> queuedByConv;
  final Map<int, String> draftsByConv;
  final Map<int, ContextUsage> usageByConv;
  final Map<int, List<CompactionMarker>> compactionsByConv;
  final Map<int, List<ChatAttachmentRef>> pendingAttachmentsByConv;
  final Map<int, TurnStreamSnapshot> streamsByConv;
  final Map<int, ChatMessage> replyTargetByConv;
  final Map<int, String> lastTurnStatusByConv;
  final Map<int, bool> hasMoreHistoryByConv;
  final Map<int, bool> loadingOlderByConv;
  final List<SlashCommandItem> slashCommands;
  final String searchQuery;
  final List<ChatSearchHit> searchHits;
  final String? vendorNotice;
  final String? lastWithdrawNotice;
  final String? lastSendError;

  TurnStreamSnapshot? streamFor(int convId) => streamsByConv[convId];

  ChatMessage? replyTargetFor(int convId) => replyTargetByConv[convId];

  String lastTurnStatusFor(int convId) => lastTurnStatusByConv[convId] ?? '';

  bool hasMoreHistory(int convId) => hasMoreHistoryByConv[convId] ?? true;

  bool isLoadingOlderHistory(int convId) => loadingOlderByConv[convId] == true;

  List<ChatMessage> messagesFor(int convId) {
    final List<ChatMessage> list = (messagesByConv[convId] ?? const <ChatMessage>[])
        .where(
          (ChatMessage m) =>
              m.queueState != 'WITHDRAWN' && m.queueState != 'QUEUED',
        )
        .toList();
    if (searchQuery.trim().isEmpty) {
      return list;
    }
    final String needle = searchQuery.trim().toLowerCase();
    return list
        .where((ChatMessage m) => m.content.toLowerCase().contains(needle))
        .toList();
  }

  List<QueuedMessage> queuedFor(int convId) {
    return queuedByConv[convId] ?? const <QueuedMessage>[];
  }

  String draftFor(int convId) {
    return draftsByConv[convId] ?? '';
  }

  List<ChatAttachmentRef> pendingAttachmentsFor(int convId) {
    return pendingAttachmentsByConv[convId] ?? const <ChatAttachmentRef>[];
  }

  ContextUsage usageFor(int convId) {
    return usageByConv[convId] ??
        const ContextUsage(usedTokens: 0, windowSize: 0);
  }

  List<CompactionMarker> compactionsFor(int convId) {
    return compactionsByConv[convId] ?? const <CompactionMarker>[];
  }

  ChatState copyWith({
    int? activeConvId,
    Map<int, List<ChatMessage>>? messagesByConv,
    Map<int, List<QueuedMessage>>? queuedByConv,
    Map<int, String>? draftsByConv,
    Map<int, ContextUsage>? usageByConv,
    Map<int, List<CompactionMarker>>? compactionsByConv,
    Map<int, List<ChatAttachmentRef>>? pendingAttachmentsByConv,
    Map<int, TurnStreamSnapshot>? streamsByConv,
    Map<int, ChatMessage>? replyTargetByConv,
    Map<int, String>? lastTurnStatusByConv,
    Map<int, bool>? hasMoreHistoryByConv,
    Map<int, bool>? loadingOlderByConv,
    List<SlashCommandItem>? slashCommands,
    String? searchQuery,
    List<ChatSearchHit>? searchHits,
    String? vendorNotice,
    bool clearVendorNotice = false,
    String? lastWithdrawNotice,
    bool clearWithdrawNotice = false,
    String? lastSendError,
    bool clearSendError = false,
  }) {
    return ChatState(
      activeConvId: activeConvId ?? this.activeConvId,
      messagesByConv: messagesByConv ?? this.messagesByConv,
      queuedByConv: queuedByConv ?? this.queuedByConv,
      draftsByConv: draftsByConv ?? this.draftsByConv,
      usageByConv: usageByConv ?? this.usageByConv,
      compactionsByConv: compactionsByConv ?? this.compactionsByConv,
      pendingAttachmentsByConv:
          pendingAttachmentsByConv ?? this.pendingAttachmentsByConv,
      streamsByConv: streamsByConv ?? this.streamsByConv,
      replyTargetByConv: replyTargetByConv ?? this.replyTargetByConv,
      lastTurnStatusByConv: lastTurnStatusByConv ?? this.lastTurnStatusByConv,
      hasMoreHistoryByConv: hasMoreHistoryByConv ?? this.hasMoreHistoryByConv,
      loadingOlderByConv: loadingOlderByConv ?? this.loadingOlderByConv,
      slashCommands: slashCommands ?? this.slashCommands,
      searchQuery: searchQuery ?? this.searchQuery,
      searchHits: searchHits ?? this.searchHits,
      vendorNotice:
          clearVendorNotice ? null : (vendorNotice ?? this.vendorNotice),
      lastWithdrawNotice: clearWithdrawNotice
          ? null
          : (lastWithdrawNotice ?? this.lastWithdrawNotice),
      lastSendError:
          clearSendError ? null : (lastSendError ?? this.lastSendError),
    );
  }
}

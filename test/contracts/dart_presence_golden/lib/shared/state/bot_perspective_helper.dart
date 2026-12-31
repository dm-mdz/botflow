import 'dart:convert';

import 'chat_models.dart';
import 'workspace_state.dart';

export 'workspace_models.dart' show dedupeConversationsById;

/// Safe integer ceiling across both Dart VM and JS for strict weak-order sorting (`BF-666` M3).
const int _kMaxSafeSortInt = 9007199254740991;

/// Returns true when [conv] is a Bot-to-Bot direct conversation (`dm_bot`).
bool isBotToBotConv(ConversationItem? conv) =>
    conv != null &&
    !conv.isGroup &&
    (conv.kind.trim().toLowerCase() == 'dm_bot' ||
        conv.memberBotIds.length >= 2 ||
        conv.members.length >= 2);

/// Returns true when [conv] is a Human-to-Bot direct conversation (`dm_human`).
bool isHumanToBotConv(ConversationItem? conv) =>
    conv != null && !conv.isGroup && !isBotToBotConv(conv);

/// Resolves the anchor Bot for perspective alignment and impersonation.
BotItem? resolveAnchorBotForConv(WorkspaceState ws, int convId) {
  final ConversationItem? conv = ws.conversationById(convId);
  final BotItem? selected = ws.activeBot;
  if (conv != null && conv.memberBotIds.isNotEmpty) {
    if (selected != null && conv.memberBotIds.contains(selected.id)) {
      return selected;
    }
    final BotItem? firstMember = ws.botById(conv.memberBotIds.first);
    if (firstMember != null) {
      return firstMember;
    }
  }
  return ws.botById(convId) ?? selected;
}

/// Lists conversations owned by [anchorBotId] across ALL projects (including
/// cross-project `dm_bot` per `BF-666` M2), deduplicated by `conv.id` and
/// ordered by `dm_human -> dm_bot -> named_group`, then `lastMsgMs DESC`.
List<ConversationItem> listBotOwnedConvs(
  WorkspaceState ws,
  int projId,
  int? anchorBotId, {
  bool includeDissolvedWithHistory = false,
  ChatState? chatState,
}) {
  final List<ConversationItem> deduped =
      dedupeConversationsById(ws.conversations);
  final BotItem? anchorBot =
      (anchorBotId != null && anchorBotId > 0) ? ws.botById(anchorBotId) : null;
  final int anchorDmConvId = anchorBot?.dmConvId ?? 0;

  final List<ConversationItem> base = deduped.where((ConversationItem c) {
    if (anchorBotId != null && anchorBotId > 0) {
      final bool belongs = c.memberBotIds.contains(anchorBotId) ||
          c.members.any((ConvMemberInfo m) => m.botId == anchorBotId) ||
          (!c.isGroup && c.id == anchorBotId) ||
          (anchorDmConvId > 0 && c.id == anchorDmConvId);
      if (!belongs) {
        return false;
      }
    } else if (projId > 0 && c.projId != projId) {
      return false;
    }
    if (!c.dissolved) {
      return true;
    }
    if (!includeDissolvedWithHistory) {
      return false;
    }
    return c.lastSeq > 0 ||
        (chatState != null && chatState.messagesFor(c.id).isNotEmpty);
  }).toList();

  int rank(ConversationItem c) =>
      isHumanToBotConv(c) ? 0 : (isBotToBotConv(c) ? 1 : 2);
  base.sort((ConversationItem a, ConversationItem b) {
    final int byRank = rank(a).compareTo(rank(b));
    if (byRank != 0) return byRank;
    final int byTime = b.lastMsgMs.compareTo(a.lastMsgMs);
    if (byTime != 0) return byTime;
    return a.id.compareTo(b.id);
  });
  return base;
}

/// Lists same-project peer Bots eligible for starting a `dm_bot` conversation with [anchorBotId].
List<BotItem> listPeerBotsForDm(
  WorkspaceState ws,
  int projId,
  int anchorBotId,
) =>
    ws.bots
        .where((BotItem b) =>
            !b.hidden &&
            b.id != anchorBotId &&
            (projId <= 0 || b.projId == projId))
        .toList();

String _findProjectName(WorkspaceState ws, int projId) {
  if (projId <= 0) return '';
  for (final ProjectItem p in ws.projects) {
    if (p.id == projId) return p.name;
  }
  return '';
}

/// Resolves peer member info in a `dm_bot` conversation (supports cross-project members).
({String name, String projName, bool isCrossProject})? _resolveDmBotPeerInfo(
  ConversationItem conv,
  WorkspaceState ws,
  BotItem? anchorBot,
) {
  if (!isBotToBotConv(conv) || anchorBot == null) {
    return null;
  }
  for (final ConvMemberInfo m in conv.members) {
    if (m.botId != anchorBot.id) {
      final BotItem? local = ws.botById(m.botId);
      final String name =
          m.name.isNotEmpty ? m.name : (local?.name ?? 'Bot #${m.botId}');
      final bool isCross = m.crossProject ||
          conv.crossProject ||
          (m.projId > 0 && anchorBot.projId > 0 && m.projId != anchorBot.projId);
      final String projName =
          m.projName.isNotEmpty ? m.projName : _findProjectName(ws, m.projId);
      return (name: name, projName: projName, isCrossProject: isCross);
    }
  }
  for (final int memberId in conv.memberBotIds) {
    if (memberId != anchorBot.id) {
      final BotItem? peer = ws.botById(memberId);
      if (peer != null) {
        final bool isCross = conv.crossProject ||
            (peer.projId > 0 &&
                anchorBot.projId > 0 &&
                peer.projId != anchorBot.projId);
        final String projName =
            isCross ? _findProjectName(ws, peer.projId) : '';
        return (name: peer.name, projName: projName, isCrossProject: isCross);
      }
    }
  }
  return null;
}

/// Resolves a Bot display name with fallback to cross-project `conv.members[]`.
String? resolveBotNameWithConvFallback(
  int botId,
  WorkspaceState ws,
  ConversationItem? conv,
) {
  if (botId <= 0) {
    return null;
  }
  final BotItem? local = ws.botById(botId);
  if (local != null && local.name.trim().isNotEmpty) {
    return local.name.trim();
  }
  if (conv != null) {
    for (final ConvMemberInfo m in conv.members) {
      if (m.botId == botId && m.name.trim().isNotEmpty) {
        return m.name.trim();
      }
    }
  }
  return null;
}

/// Resolves message sender label using `msg.senderName -> workspace -> conv.members`.
String resolveMessageSenderName(
  ChatMessage msg, {
  required WorkspaceState ws,
  ConversationItem? conv,
  BotItem? senderBot,
  String userLabel = '我',
}) {
  if (msg.isUser) {
    return userLabel.trim().isNotEmpty ? userLabel.trim() : '我';
  }
  final String raw = msg.senderName.trim();
  if (raw.isNotEmpty && raw != 'Bot' && raw != '助手') {
    return raw;
  }
  final String? fallback =
      resolveBotNameWithConvFallback(msg.senderBotId, ws, conv) ??
          senderBot?.name;
  if (fallback != null && fallback.trim().isNotEmpty) {
    return fallback.trim();
  }
  return raw.isNotEmpty ? raw : 'Bot';
}

/// Formats conversation display name aligned with Desktop `formatConvDisplayName`.
String formatConvDisplayName(
  ConversationItem conv,
  WorkspaceState ws,
  BotItem? anchorBot,
) {
  if (conv.isGroup) return conv.title;
  final ({String name, String projName, bool isCrossProject})? peer =
      _resolveDmBotPeerInfo(conv, ws, anchorBot);
  if (peer != null) {
    if (peer.isCrossProject && peer.projName.isNotEmpty) {
      return '${peer.name} · ${peer.projName}';
    }
    return peer.name;
  }
  if (isHumanToBotConv(conv)) {
    final String botName = anchorBot?.name ??
        (conv.memberBotIds.isNotEmpty
            ? ws.botById(conv.memberBotIds.first)?.name
            : null) ??
        conv.title;
    return '我与$botName';
  }
  return conv.title;
}

/// Formats Bot-perspective directional pill (`回复 给 <target>` vs `来自 <source>`).
String formatPerspectiveBadgeLabel({
  required ConversationItem conv,
  required WorkspaceState ws,
  required BotItem? anchorBot,
  required bool alignRight,
  String humanLabel = '我',
}) {
  final String peerOrTarget;
  if (conv.isGroup) {
    peerOrTarget = conv.title.trim().isNotEmpty ? conv.title.trim() : '群聊';
  } else if (isHumanToBotConv(conv)) {
    peerOrTarget = humanLabel.trim().isNotEmpty ? humanLabel.trim() : '我';
  } else {
    final ({String name, String projName, bool isCrossProject})? peer =
        _resolveDmBotPeerInfo(conv, ws, anchorBot);
    if (peer != null) {
      peerOrTarget = (peer.isCrossProject && peer.projName.isNotEmpty)
          ? '${peer.name} · ${peer.projName}'
          : peer.name;
    } else {
      peerOrTarget = conv.title.trim().isNotEmpty ? conv.title.trim() : '会话';
    }
  }
  return alignRight ? '回复 给 $peerOrTarget' : '来自 $peerOrTarget';
}

/// Formats a concise Chinese subtitle describing the conversation kind.
String formatConvKindSubtitle(ConversationItem conv, List<BotItem> members) {
  if (conv.isGroup) {
    return '群聊 · ${members.length} 位 Bot';
  }
  if (isBotToBotConv(conv)) {
    return conv.crossProject ? '跨项目 Bot 单聊' : 'Bot 单聊';
  }
  return '私聊会话';
}

/// Formats top header right-aligned indicator aligned with Desktop `formatPerspectiveIndicator`.
String formatPerspectiveIndicator(
  ChatPerspective perspective,
  BotItem? anchorBot,
  ConversationItem? conv,
  WorkspaceState ws,
) {
  if (perspective == ChatPerspective.bot) return '按时间汇总';
  if (perspective == ChatPerspective.session && conv != null) {
    return formatConvDisplayName(conv, ws, anchorBot);
  }
  if (conv != null && conv.isGroup) return conv.title;
  return anchorBot != null ? '我与${anchorBot.name}' : (conv?.title ?? '');
}

/// Builds a deterministic list key that resets scroll pinning across perspective/anchor/conv changes.
String buildChatListKey({
  required ChatPerspective perspective,
  required int anchorBotId,
  required int convId,
}) =>
    '${perspective.wireValue}:$anchorBotId:$convId';

/// Collision-free per-row key id across multi-conv perspectives (`ChatPerspective.bot`).
String buildChatRowKeyId(ChatMessage msg, int index) =>
    msg.clientMsgId.isNotEmpty
        ? '${msg.convId}_${msg.msgId}_${msg.clientMsgId}'
        : 'row_${msg.convId}_${msg.msgId}_${msg.convSeq}_$index';

class _SortableBotMsg {
  const _SortableBotMsg({
    required this.msg,
    required this.anchorMs,
    required this.idBucket,
    required this.sortId,
    required this.convId,
    required this.intraIdx,
  });

  final ChatMessage msg;
  final int anchorMs;
  final int idBucket;
  final int sortId;
  final int convId;
  final int intraIdx;
}

/// Pure strict weak-order monotonic-prefix merger across multiple conversations (`BF-666` M3).
/// 1. Within each `convId`, computes monotonic non-decreasing `anchorMs[i]` preserving
///    existing intra-conv order (incl. BF-653 mid-turn steer re-anchoring).
/// 2. Globally sorts by scalar 5-tuple `(anchorMs ASC, msgId>0 ? 0 : 1, msgId>0 ? msgId : MAX, convId ASC, intraIdx ASC)`.
List<ChatMessage> buildUnifiedBotTimelineFromMap(
  Map<int, List<ChatMessage>> convMessages,
) {
  final List<_SortableBotMsg> entries = <_SortableBotMsg>[];
  final List<int> sortedConvIds = convMessages.keys.toList()..sort();
  for (final int cid in sortedConvIds) {
    final List<ChatMessage> rows = convMessages[cid] ?? const <ChatMessage>[];
    int prevAnchor = 0;
    for (int i = 0; i < rows.length; i++) {
      final ChatMessage m = rows[i];
      if (m.queueState == 'WITHDRAWN' || m.queueState == 'QUEUED') {
        continue;
      }
      final int rawMs = m.createdAtMs > 0
          ? m.createdAtMs
          : (i > 0 ? prevAnchor + 1 : _kMaxSafeSortInt);
      final int anchorMs =
          i == 0 ? rawMs : (rawMs >= prevAnchor ? rawMs : prevAnchor);
      prevAnchor = anchorMs;
      entries.add(
        _SortableBotMsg(
          msg: m,
          anchorMs: anchorMs,
          idBucket: m.msgId > 0 ? 0 : 1,
          sortId: m.msgId > 0 ? m.msgId : _kMaxSafeSortInt,
          convId: cid,
          intraIdx: i,
        ),
      );
    }
  }
  entries.sort((_SortableBotMsg a, _SortableBotMsg b) {
    final int byMs = a.anchorMs.compareTo(b.anchorMs);
    if (byMs != 0) return byMs;
    final int byBucket = a.idBucket.compareTo(b.idBucket);
    if (byBucket != 0) return byBucket;
    final int byId = a.sortId.compareTo(b.sortId);
    if (byId != 0) return byId;
    final int byConv = a.convId.compareTo(b.convId);
    if (byConv != 0) return byConv;
    return a.intraIdx.compareTo(b.intraIdx);
  });
  return <ChatMessage>[for (final _SortableBotMsg e in entries) e.msg];
}

/// Returns ordered owned conversation IDs for narrow-granularity `ChatPerspective.bot` selection.
List<int> resolveBotPerspectiveConvIds(
  WorkspaceState ws, {
  required int activeConvId,
  required BotItem? anchorBot,
}) {
  if (ws.perspective != ChatPerspective.bot || anchorBot == null) {
    return const <int>[];
  }
  final int projId = ws.conversationById(activeConvId)?.projId ?? anchorBot.projId;
  return <int>{
    for (final ConversationItem c in listBotOwnedConvs(
      ws,
      projId,
      anchorBot.id,
      includeDissolvedWithHistory: true,
    ))
      c.id,
    if (activeConvId > 0) activeConvId,
  }.toList();
}

/// Narrow-granularity selector slice for `ChatPerspective.bot` (`BF-667` F4).
/// Compares ONLY message list references and live stream snapshots of owned `convIds`
/// so unrelated conversation pushes cause 0 widget rebuilds.
class BotPerspectiveChatSlice {
  const BotPerspectiveChatSlice._(
    this.convIds,
    this.messagesByConv,
    this.streamsByConv,
  );

  factory BotPerspectiveChatSlice.capture(ChatState s, List<int> convIds) {
    final Map<int, List<ChatMessage>> msgs = <int, List<ChatMessage>>{};
    final Map<int, TurnStreamSnapshot?> streams = <int, TurnStreamSnapshot?>{};
    for (final int cid in convIds) {
      msgs[cid] = s.messagesByConv[cid] ?? const <ChatMessage>[];
      streams[cid] = s.streamsByConv[cid];
    }
    return BotPerspectiveChatSlice._(convIds, msgs, streams);
  }

  final List<int> convIds;
  final Map<int, List<ChatMessage>> messagesByConv;
  final Map<int, TurnStreamSnapshot?> streamsByConv;

  TurnStreamSnapshot? activeStreamFor(int preferredConvId, int anchorBotId) {
    final TurnStreamSnapshot? direct = streamsByConv[preferredConvId];
    if (direct != null && direct.active) {
      return direct;
    }
    for (final int cid in convIds) {
      final TurnStreamSnapshot? cand = streamsByConv[cid];
      if (cand != null && cand.active) {
        return cand;
      }
    }
    return direct;
  }

  @override
  bool operator ==(Object other) {
    if (identical(this, other)) return true;
    if (other is! BotPerspectiveChatSlice) return false;
    if (convIds.length != other.convIds.length) return false;
    for (int i = 0; i < convIds.length; i++) {
      final int cid = convIds[i];
      if (cid != other.convIds[i]) return false;
      if (!identical(messagesByConv[cid], other.messagesByConv[cid])) {
        return false;
      }
      if (streamsByConv[cid] != other.streamsByConv[cid]) {
        return false;
      }
    }
    return true;
  }

  @override
  int get hashCode {
    int h = convIds.length;
    for (final int cid in convIds) {
      h = Object.hash(
        h,
        cid,
        identityHashCode(messagesByConv[cid]),
        streamsByConv[cid],
      );
    }
    return h;
  }
}

/// Builds message list for the active perspective (`dialog` / `bot` / `session`).
List<ChatMessage> buildPerspectiveMessages({
  required ChatState chatState,
  required WorkspaceState ws,
  required int convId,
  required ChatPerspective perspective,
  BotItem? anchorBot,
  BotPerspectiveChatSlice? botSlice,
}) {
  final ConversationItem? activeConv = ws.conversationById(convId);
  if (perspective == ChatPerspective.bot && anchorBot != null) {
    if (botSlice != null) {
      return buildUnifiedBotTimelineFromMap(botSlice.messagesByConv);
    }
    final int projId = activeConv?.projId ?? anchorBot.projId;
    final List<ConversationItem> owned = listBotOwnedConvs(
      ws,
      projId,
      anchorBot.id,
      includeDissolvedWithHistory: true,
      chatState: chatState,
    );
    final Map<int, List<ChatMessage>> byConv = <int, List<ChatMessage>>{
      for (final ConversationItem c in owned) c.id: chatState.messagesFor(c.id),
      if (convId > 0) convId: chatState.messagesFor(convId),
    };
    return buildUnifiedBotTimelineFromMap(byConv);
  }
  final List<ChatMessage> direct = chatState.messagesFor(convId);
  if (perspective == ChatPerspective.dialog &&
      isHumanToBotConv(activeConv) &&
      anchorBot != null) {
    return direct.where((ChatMessage m) {
      if (m.isUser || m.isSystemMessage || m.isSessionHandoff || m.isTurnTrace) {
        return true;
      }
      return m.senderBotId <= 0 || m.senderBotId == anchorBot.id;
    }).toList();
  }
  return direct;
}

/// Determines whether [msg] aligns on the right side (1:1 aligned with Desktop `shouldAlignMessageRight`).
/// P2-1 guard: missing `senderBotId` right-aligns ONLY in `isHumanToBotConv(conv)`, NEVER in `dm_bot`/`named_group`.
bool shouldAlignMessageRight(
  ChatMessage msg, {
  required ChatPerspective perspective,
  required int? anchorBotId,
  ConversationItem? conv,
}) {
  if (msg.isSystemMessage || msg.isSessionHandoff || msg.isTurnTrace) {
    return false;
  }
  if (perspective == ChatPerspective.bot &&
      anchorBotId != null &&
      anchorBotId > 0) {
    if (msg.isUser) return false;
    return msg.senderBotId == anchorBotId ||
        (msg.senderBotId <= 0 && isHumanToBotConv(conv));
  }
  if (perspective == ChatPerspective.session &&
      anchorBotId != null &&
      anchorBotId > 0) {
    return isHumanToBotConv(conv)
        ? msg.isUser
        : (!msg.isUser && msg.senderBotId == anchorBotId);
  }
  if (isBotToBotConv(conv) && anchorBotId != null && anchorBotId > 0) {
    return !msg.isUser && msg.senderBotId == anchorBotId;
  }
  return msg.isUser;
}

/// Resolves impersonation sender overrides when human speaks as [anchorBot] in `dm_bot`/`named_group`.
({String? senderType, int? senderBotId}) resolveImpersonationSender({
  required ChatPerspective perspective,
  required ConversationItem? conv,
  required BotItem? anchorBot,
}) {
  if (anchorBot == null || conv == null || isHumanToBotConv(conv)) {
    return (senderType: null, senderBotId: null);
  }
  final bool impersonate = isBotToBotConv(conv) ||
      ((perspective == ChatPerspective.session ||
              perspective == ChatPerspective.bot) &&
          conv.isGroup);
  if (!impersonate || !conv.memberBotIds.contains(anchorBot.id)) {
    return (senderType: null, senderBotId: null);
  }
  return (senderType: 'bot', senderBotId: anchorBot.id);
}

/// Builds the `chat.msg.send(5910)` RPC payload with optional validated `sender_type`/`sender_bot_id`.
Map<String, Object?> buildChatMsgSendParams({
  required int convId,
  required String text,
  required String clientMsgId,
  required String deliveryMode,
  bool? allowInterrupt,
  int? replyToMsgId,
  List<ChatAttachmentRef> pendingAtts = const <ChatAttachmentRef>[],
  String? senderType,
  int? senderBotId,
}) {
  final String normType = (senderType ?? '').trim().toLowerCase();
  final bool asBot =
      normType == 'bot' && senderBotId != null && senderBotId > 0;
  return <String, Object?>{
    'conv_id': convId,
    'text': text,
    'client_msg_id': clientMsgId,
    'delivery_mode': deliveryMode,
    if (asBot)
      ...<String, Object?>{'sender_type': 'bot', 'sender_bot_id': senderBotId}
    else if (normType == 'human')
      'sender_type': 'human',
    if (allowInterrupt == true) 'allow_interrupt': true,
    if (replyToMsgId != null && replyToMsgId > 0) 'reply_to_msg_id': replyToMsgId,
    if (pendingAtts.isNotEmpty) ...<String, Object?>{
      'attachment_ids':
          pendingAtts.map((ChatAttachmentRef a) => a.attachmentId).toList(),
      'attachments_json': jsonEncode(
        pendingAtts.map((ChatAttachmentRef a) => a.toWireJson()).toList(),
      ),
    },
  };
}

/// Finds an existing `dm_bot` between [anchorBot] and [peerBot] or creates one idempotently.
Future<ConversationItem?> openOrCreatePeerBotDm(
  WorkspaceNotifier notifier, {
  required int projId,
  required BotItem anchorBot,
  required BotItem peerBot,
}) async {
  for (final ConversationItem c in notifier.snapshotState.conversations) {
    if (!c.dissolved &&
        c.projId == projId &&
        isBotToBotConv(c) &&
        c.memberBotIds.length == 2 &&
        c.memberBotIds.contains(anchorBot.id) &&
        c.memberBotIds.contains(peerBot.id)) {
      return c;
    }
  }
  return notifier.createConversation(
    projId: projId,
    title: '${anchorBot.name} ↔ ${peerBot.name}',
    isGroup: false,
    memberBotIds: <int>[anchorBot.id, peerBot.id],
  );
}

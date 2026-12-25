import 'bot_perspective_helper.dart';
import 'chat_models.dart';
import 'chat_ordered_pipe.dart';
import 'chat_push_helpers.dart';
import 'chat_queue_helpers.dart';
import 'chat_telemetry_helpers.dart';
import 'workspace_state.dart';

/// Resolves foreground visible conversation IDs and anchor botId for the active
/// perspective (`Dialog` -> single `activeConvId`, `Session` -> `selectedSessionConvId`,
/// `Bot视角` -> active foregrounded `botId` + all non-dissolved convs of that bot,
/// including `dm_bot` and `named_group`).
({int botId, Set<int> convIds}) resolveVisibleTargetsForPerspective({
  required WorkspaceState ws,
  required int activeConvId,
  required ChatPerspective perspective,
}) {
  if (perspective == ChatPerspective.bot) {
    final BotItem? anchorBot = resolveAnchorBotForConv(ws, activeConvId);
    final ConversationItem? activeConv = ws.conversationById(activeConvId);
    final int projId = activeConv?.projId ??
        anchorBot?.projId ??
        ws.selectedProjectId;
    final List<ConversationItem> owned = anchorBot != null
        ? listBotOwnedConvs(ws, projId, anchorBot.id)
        : const <ConversationItem>[];
    final Set<int> ids = <int>{
      for (final ConversationItem c in owned)
        if (c.id > 0 && !c.dissolved) c.id,
      if (activeConvId > 0) activeConvId,
    };
    return (botId: anchorBot?.id ?? 0, convIds: ids);
  }
  return (
    botId: 0,
    convIds: activeConvId > 0 ? <int>{activeConvId} : <int>{},
  );
}

/// Resolves the live streaming snapshot for [activeConvId] in the active [perspective]:
/// prioritizes [direct] ahead of owned `dm_bot`/`group` streams ONLY when `direct.active == true`;
/// falls back to [direct] (e.g. terminal `cancelled`/`error`) only when no owned stream is active.
TurnStreamSnapshot? resolveEffectiveLiveStreamForPerspective({
  required ChatState chatState,
  required WorkspaceState ws,
  required int activeConvId,
  required ChatPerspective perspective,
  required BotItem? anchorBot,
}) {
  final TurnStreamSnapshot? direct = chatState.streamFor(activeConvId);
  if (direct != null && direct.active) {
    return direct;
  }
  if (perspective == ChatPerspective.bot && anchorBot != null) {
    final Set<int> ownedIds = resolveVisibleTargetsForPerspective(
      ws: ws,
      activeConvId: activeConvId,
      perspective: ChatPerspective.bot,
    ).convIds;
    for (final TurnStreamSnapshot s in chatState.streamsByConv.values) {
      if (s.active &&
          (ownedIds.contains(s.convId) || s.botId == anchorBot.id)) {
        return s;
      }
    }
  }
  return direct;
}

/// Resolves target conversation when switching segmented perspective tabs:
/// - `Session` from `dm_human`: selects the anchor Bot's active `dm_bot`/group session
///   (preferring `presenceActiveConvId`, then active `streamsByConv`, else first non-dissolved
///   `dm_bot`/group in [ownedConvs]).
/// - `Dialog` from `dm_bot`/group: restores the anchor Bot's non-dissolved `dm_human` conv.
ConversationItem? resolveConversationForPerspectiveSwitch({
  required ChatPerspective next,
  required WorkspaceState ws,
  required int activeConvId,
  required BotItem? anchorBot,
  required List<ConversationItem> ownedConvs,
  required int? presenceActiveConvId,
  required ChatState chatState,
}) {
  final ConversationItem? current = ws.conversationById(activeConvId);
  if (next == ChatPerspective.session && isHumanToBotConv(current)) {
    final List<ConversationItem> candidates = ownedConvs
        .where((ConversationItem c) =>
            !c.dissolved && (isBotToBotConv(c) || c.isGroup))
        .toList(growable: false);
    if (candidates.isEmpty) {
      return null;
    }
    if (presenceActiveConvId != null && presenceActiveConvId > 0) {
      for (final ConversationItem c in candidates) {
        if (c.id == presenceActiveConvId) {
          return c;
        }
      }
    }
    for (final ConversationItem c in candidates) {
      final TurnStreamSnapshot? snap = chatState.streamFor(c.id);
      if (snap != null && snap.active) {
        return c;
      }
    }
    return candidates.first;
  }
  if (next == ChatPerspective.dialog &&
      anchorBot != null &&
      current != null &&
      (isBotToBotConv(current) || current.isGroup)) {
    for (final ConversationItem c in ownedConvs) {
      if (!c.dissolved && isHumanToBotConv(c)) {
        return c;
      }
    }
  }
  return null;
}

/// Single source of truth for Portable foreground chat visibility & background
/// hydration gating (`BF-630` Rev3 §2.3 B.1 + `BF-ARCH-05` split from `chat_state.dart`):
///
/// - `isChatForegroundVisible` is `true` ONLY when a fullscreen chat conversation
///   is open (`_visibleConvId > 0`) AND the app lifecycle is resumed (`_appResumed`).
/// - Leaving fullscreen chat (`phone_shell.dart` `_closeFullScreenChat` / `_switchTab`)
///   immediately clears visibility so `PhoneMasterStage` / Bots tab never accumulates
///   background stream text, `TOPIC_MSG` `loadHistory` fanouts, or `5929` bursts.
/// - Background updates mark `convId` in `_needsHydrateConvIds`; opening that chat
///   hydrates on demand via single-flight `5929 chat.stream.resume` + `loadHistory`.
class ChatVisibilityGate {
  ChatVisibilityGate({
    bool appResumed = true,
    int initialVisibleConvId = 0,
    ChatPerspective initialPerspective = ChatPerspective.dialog,
    int initialVisibleBotId = 0,
    Iterable<int> initialVisibleConvIds = const <int>[],
  })  : _appResumed = appResumed,
        _perspective = initialPerspective,
        _visibleConvId = initialVisibleConvId > 0 ? initialVisibleConvId : 0,
        _visibleBotId = initialVisibleBotId > 0 ? initialVisibleBotId : 0 {
    for (final int id in initialVisibleConvIds) {
      if (id > 0) {
        _visibleConvIds.add(id);
      }
    }
    if (_visibleConvId > 0) {
      _visibleConvIds.add(_visibleConvId);
    }
    _foregroundVisible = _visibleConvIds.isNotEmpty ||
        (_perspective == ChatPerspective.bot && _visibleBotId > 0);
  }

  bool _appResumed;
  bool _botSpaceOpen = false;
  bool _foregroundVisible = false;
  ChatPerspective _perspective;
  int _visibleConvId;
  int _visibleBotId;
  final Set<int> _visibleConvIds = <int>{};
  final Set<int> _needsHydrateConvIds = <int>{};
  final Set<int> _inFlightResumeConvIds = <int>{};

  bool get appResumed => _appResumed;

  bool get botSpaceOpen => _botSpaceOpen;

  ChatPerspective get perspective => _perspective;

  bool get isChatForegroundVisible =>
      _foregroundVisible &&
      _appResumed &&
      !_botSpaceOpen &&
      (_visibleConvId > 0 ||
          _visibleConvIds.isNotEmpty ||
          (_perspective == ChatPerspective.bot && _visibleBotId > 0));

  int get visibleConvId => isChatForegroundVisible ? _visibleConvId : 0;

  int get visibleBotId => isChatForegroundVisible ? _visibleBotId : 0;

  Set<int> get visibleConvIds => isChatForegroundVisible
      ? Set<int>.unmodifiable(_visibleConvIds)
      : const <int>{};

  Set<int> get needsHydrateConvIds =>
      Set<int>.unmodifiable(_needsHydrateConvIds);

  /// Authoritative predicate gating `timelineNotifier`, `chatNotifier`,
  /// `TOPIC_MSG` history refresh, and `reconnect`/`replay_gap` `5929` resume.
  /// Accepts stream frames matching ANY visible perspective target:
  /// - `Dialog`: active fullscreen convId
  /// - `Session`: active selectedSessionConvId
  /// - `Bot视角`: active foregrounded `botId` and all non-dissolved convs of that bot
  ///   (including `dm_bot` and `named_group`).
  /// Background non-visible convs remain 0-fanout.
  bool isForegroundChatConv(int convId, {int botId = 0}) {
    if (!isChatForegroundVisible) {
      return false;
    }
    if (convId > 0 &&
        (_visibleConvIds.contains(convId) || convId == _visibleConvId)) {
      return true;
    }
    if (_perspective == ChatPerspective.bot &&
        _visibleBotId > 0 &&
        botId > 0 &&
        botId == _visibleBotId) {
      return true;
    }
    return false;
  }

  /// Updates foreground visibility for all 3 chat perspectives (`Dialog` / `Session` / `Bot`).
  void setForegroundPerspective({
    required bool visible,
    required ChatPerspective perspective,
    int convId = 0,
    int botId = 0,
    Iterable<int> visibleConvIds = const <int>[],
  }) {
    if (!visible) {
      _foregroundVisible = false;
      _perspective = ChatPerspective.dialog;
      _visibleConvId = 0;
      _visibleBotId = 0;
      _visibleConvIds.clear();
      return;
    }
    _perspective = perspective;
    _visibleConvId = convId > 0 ? convId : 0;
    _visibleConvIds.clear();
    if (perspective == ChatPerspective.bot) {
      _visibleBotId = botId > 0 ? botId : 0;
      for (final int id in visibleConvIds) {
        if (id > 0) {
          _visibleConvIds.add(id);
        }
      }
      if (_visibleConvId > 0) {
        _visibleConvIds.add(_visibleConvId);
      }
      _foregroundVisible = _visibleConvIds.isNotEmpty || _visibleBotId > 0;
    } else {
      _visibleBotId = 0;
      if (_visibleConvId > 0) {
        _visibleConvIds.add(_visibleConvId);
      }
      _foregroundVisible = _visibleConvIds.isNotEmpty;
    }
  }

  /// Updates foreground chat visibility (single-conv convenience overload).
  /// Passing `visible: false` (or `convId <= 0`) clears visibility immediately.
  void setChatForegroundVisible(bool visible, {int? convId}) {
    if (!visible) {
      setForegroundPerspective(
        visible: false,
        perspective: ChatPerspective.dialog,
      );
      return;
    }
    final int resolved = convId ?? _visibleConvId;
    setForegroundPerspective(
      visible: resolved > 0,
      perspective: ChatPerspective.dialog,
      convId: resolved,
      visibleConvIds: resolved > 0 ? <int>[resolved] : const <int>[],
    );
  }

  /// Refreshes visible targets from [ws] while foreground chat remains active
  /// (e.g. after `chat.conv.list` or `chat.snapshot` adds a new `dm_bot` conv).
  void syncFromWorkspace(WorkspaceState ws, {int? convIdOverride}) {
    if (!_foregroundVisible) {
      return;
    }
    final int targetConvId = convIdOverride ?? _visibleConvId;
    final ({int botId, Set<int> convIds}) resolved =
        resolveVisibleTargetsForPerspective(
      ws: ws,
      activeConvId: targetConvId,
      perspective: ws.perspective,
    );
    setForegroundPerspective(
      visible: resolved.convIds.isNotEmpty || resolved.botId > 0,
      perspective: ws.perspective,
      convId: targetConvId,
      botId: resolved.botId,
      visibleConvIds: resolved.convIds,
    );
  }

  /// Syncs Flutter `AppLifecycleState.resumed` vs paused/backgrounded.
  void setAppResumed(bool resumed) {
    _appResumed = resumed;
  }

  /// Pauses chat foreground visibility while Muse Space overlays fullscreen chat
  /// so off-screen `TOPIC_TURN_STREAM`/`TOPIC_MSG` mutations never accumulate.
  void setBotSpaceOpen(bool open) {
    _botSpaceOpen = open;
  }

  void markNeedsHydrate(int convId) {
    if (convId > 0) {
      _needsHydrateConvIds.add(convId);
    }
  }

  bool needsHydrate(int convId) =>
      convId > 0 && _needsHydrateConvIds.contains(convId);

  void clearNeedsHydrate(int convId) {
    if (convId > 0) {
      _needsHydrateConvIds.remove(convId);
    }
  }

  /// Single-flight guard preventing duplicate concurrent `5929` calls for [convId].
  bool tryBeginResume(int convId) {
    if (convId <= 0 || _inFlightResumeConvIds.contains(convId)) {
      return false;
    }
    _inFlightResumeConvIds.add(convId);
    return true;
  }

  void endResume(int convId) {
    _inFlightResumeConvIds.remove(convId);
  }

  void reset() {
    _botSpaceOpen = false;
    _foregroundVisible = false;
    _perspective = ChatPerspective.dialog;
    _visibleConvId = 0;
    _visibleBotId = 0;
    _visibleConvIds.clear();
    _needsHydrateConvIds.clear();
    _inFlightResumeConvIds.clear();
  }
}

/// Pure reducer removing stale client-side streaming placeholder entries for
/// [convId] before settled persisted history (`loadHistory`) is merged (`BF-630` Rev3 §2.3).
ChatState reduceClearStreamingPlaceholder(ChatState state, int convId) {
  if (convId <= 0) {
    return state;
  }
  final List<ChatMessage>? existing = state.messagesByConv[convId];
  final TurnStreamSnapshot? stream = state.streamsByConv[convId];
  final bool hasStaleStream = stream != null && !stream.active;
  final bool hasPlaceholderMsg = existing != null &&
      existing.any(
        (ChatMessage m) =>
            !m.isUser &&
            m.msgId <= 0 &&
            (m.clientMsgId.startsWith('stream_') ||
                m.clientMsgId.startsWith('live_stream_')),
      );
  if (!hasStaleStream && !hasPlaceholderMsg) {
    return state;
  }
  final Map<int, List<ChatMessage>> nextMsgs = hasPlaceholderMsg
      ? (Map<int, List<ChatMessage>>.from(state.messagesByConv)
        ..[convId] = existing
            .where(
              (ChatMessage m) =>
                  m.isUser ||
                  m.msgId > 0 ||
                  (!m.clientMsgId.startsWith('stream_') &&
                      !m.clientMsgId.startsWith('live_stream_')),
            )
            .toList(growable: false))
      : state.messagesByConv;
  final Map<int, TurnStreamSnapshot> nextStreams = hasStaleStream
      ? (Map<int, TurnStreamSnapshot>.from(state.streamsByConv)..remove(convId))
      : state.streamsByConv;
  return state.copyWith(
    messagesByConv: nextMsgs,
    streamsByConv: nextStreams,
  );
}

/// Pure reducer applying a `chat.snapshot` message list + stale-stream sweep onto [ChatState].
ChatState reduceApplySnapshotToChatState(
  ChatState state,
  Map<String, Object?> snapshot, {
  String botDisplayName = 'Bot',
}) {
  ChatState nextState = state;
  final Object? rawMsgs = snapshot['messages'] ?? snapshot['items'];
  if (rawMsgs is List<Object?>) {
    for (final Object? entry in rawMsgs) {
      if (entry is Map<Object?, Object?>) {
        final Map<String, Object?> normalized = <String, Object?>{
          for (final MapEntry<Object?, Object?> e in entry.entries)
            if (e.key != null) e.key.toString(): e.value,
        };
        nextState = reduceApplyMessagePush(
          nextState,
          normalized,
          botDisplayName: botDisplayName,
        );
      }
    }
  }
  return reduceClearStaleSnapshotStreams(nextState, snapshot);
}

/// Pure reducer applying a `5911 chat.msg.history` response onto [ChatState],
/// clearing any stale streaming placeholder before merging settled history.
({ChatState state, bool hasMore}) reduceApplyHistoryResponseToChatState(
  ChatState state, {
  required int convId,
  required int beforeSeq,
  required String botDisplayName,
  required Map<String, Object?> resp,
}) {
  ChatState nextState =
      reduceHistoryTelemetryIntoState(state, convId, beforeSeq, resp);
  if (beforeSeq == 0) {
    final String lastTurnStatus = extractLastTurnStatus(resp);
    if (lastTurnStatus.isNotEmpty || resp.containsKey('last_turn_status')) {
      nextState = reduceLastTurnStatus(nextState, convId, lastTurnStatus);
    }
  }
  final Object? rawItems = resp['items'] ?? resp['messages'];
  if (rawItems is! List<Object?>) {
    return (state: nextState, hasMore: false);
  }
  if (beforeSeq == 0 && nextState.streamsByConv[convId]?.active != true) {
    nextState = reduceClearStreamingPlaceholder(nextState, convId);
  }
  for (final Object? entry in rawItems) {
    if (entry is! Map<Object?, Object?>) {
      continue;
    }
    nextState = reduceUpsertOrderedMessage(
      nextState,
      parseWireChatMessage(
        entry,
        fallbackConvId: convId,
        botDisplayName: botDisplayName,
      ),
      explicitQueueState: true,
      fromHistorySnapshot: true,
      activeStream: nextState.streamsByConv[convId],
    );
  }
  final List<ChatMessage>? curList = nextState.messagesByConv[convId];
  if (curList != null && curList.isNotEmpty) {
    final List<ChatMessage> enforced = enforceSingleActiveStreamingInList(
      curList,
      activeStream: nextState.streamsByConv[convId],
    );
    if (!identical(enforced, curList)) {
      final List<ChatMessage> sorted = List<ChatMessage>.from(enforced)
        ..sort(compareOrderedMessages);
      nextState = nextState.copyWith(
        messagesByConv: Map<int, List<ChatMessage>>.from(nextState.messagesByConv)
          ..[convId] = sorted,
      );
    }
  }
  final TurnStreamSnapshot? curStream = nextState.streamsByConv[convId];
  if (curStream != null && !curStream.active && curStream.phase == 'done') {
    final List<ChatMessage> loaded = nextState.messagesFor(convId);
    final bool settledInHistory = loaded.any(
      (ChatMessage m) =>
          !m.isUser &&
          !m.isStreamingStatus &&
          ((curStream.msgId > 0 && m.msgId == curStream.msgId) ||
              (curStream.turnId > 0 && m.turnId == curStream.turnId) ||
              (curStream.startedAtMs > 0 && m.createdAtMs >= curStream.startedAtMs)),
    );
    if (settledInHistory) {
      final Map<int, TurnStreamSnapshot> cleaned =
          Map<int, TurnStreamSnapshot>.from(nextState.streamsByConv)
            ..remove(convId);
      nextState = nextState.copyWith(streamsByConv: cleaned);
    }
  }
  return (state: nextState, hasMore: resp['has_more'] == true);
}

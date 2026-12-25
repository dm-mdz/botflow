import 'dart:async';

import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'chat_state.dart';
import 'presence_state.dart';
import 'primary_session_hydrator.dart';
import 'stream_handoff_state.dart';
import 'todos_tasks_state.dart';
import 'workspace_state.dart';

/// Executes snapshot recovery + active project conversation list reconciliation +
/// active chat history reload when an M3 `sync` push arrives.
Future<void> runPrimaryPushSyncRefresh({
  required PrimaryConnector connector,
  required WorkspaceNotifier workspaceNotifier,
  required ChatNotifier chatNotifier,
  required bool Function() isDisposed,
  required bool reloadHistory,
  ChatVisibilityGate? visibilityGate,
}) async {
  if (isDisposed()) return;
  try {
    await connector.recoverFromSnapshot(reason: 'sync');
  } on Object {
    return;
  }
  if (isDisposed()) return;

  final int activeProjId = workspaceNotifier.snapshotState.selectedProjectId;
  if (activeProjId > 0) {
    try {
      final Map<String, Object?> convResp = await connector.call(
        'chat.conv.list',
        <String, Object?>{'proj_id': activeProjId},
        linkId: BfRpcIds.chatConvList,
      );
      if (!isDisposed() &&
          convResp['ok'] != false &&
          convResp['items'] is List<Object?>) {
        final List<ConversationItem> projConvs =
            CoreHydrationMapper.parseConversations(activeProjId, convResp);
        final WorkspaceState cur = workspaceNotifier.snapshotState;
        final List<ConversationItem> mergedConvs = dedupeConversationsById(
          <ConversationItem>[
            ...cur.conversations.where((ConversationItem c) => c.projId != activeProjId),
            ...projConvs,
          ],
        );
        final List<ConversationItem> liveConvs =
            projConvs.where((ConversationItem c) => !c.dissolved).toList();
        final int openChatConvId = chatNotifier.activeConvId;
        final bool curValid = cur.selectedConvId != null &&
            liveConvs.any((ConversationItem c) => c.id == cur.selectedConvId);
        final bool openChatInProj = openChatConvId > 0 &&
            liveConvs.any((ConversationItem c) => c.id == openChatConvId);
        final int? resolvedConvId = curValid
            ? cur.selectedConvId
            : (openChatInProj
                ? openChatConvId
                : (openChatConvId > 0
                    ? (cur.selectedConvId ?? openChatConvId)
                    : (liveConvs.isNotEmpty
                        ? liveConvs.first.id
                        : cur.selectedConvId)));
        workspaceNotifier.replaceState(
          cur.copyWith(
            conversations: mergedConvs,
            selectedConvId: resolvedConvId,
          ),
        );
        if (visibilityGate != null &&
            visibilityGate.isChatForegroundVisible &&
            visibilityGate.perspective == ChatPerspective.bot) {
          visibilityGate.syncFromWorkspace(workspaceNotifier.snapshotState);
        }
        if (openChatConvId <= 0 &&
            resolvedConvId != null &&
            resolvedConvId > 0) {
          chatNotifier.selectConversation(resolvedConvId);
        }
      }
    } on Object {
      // Non-fatal: keep existing conversations if RPC fails transiently.
    }
  }
  if (isDisposed()) return;

  final WorkspaceState wsNow = workspaceNotifier.snapshotState;
  final int activeConvId = chatNotifier.activeConvId > 0
      ? chatNotifier.activeConvId
      : (wsNow.selectedConvId ?? 0);
  if (activeConvId > 0 &&
      (reloadHistory || !chatNotifier.hasMessagesFor(activeConvId))) {
    if (chatNotifier.activeConvId <= 0) {
      chatNotifier.selectConversation(activeConvId);
    }
    final String botName = wsNow.botForConversationId(activeConvId)?.name ??
        wsNow.botById(wsNow.selectedBotId)?.name ??
        'Bot';
    await chatNotifier.loadHistory(
      convId: activeConvId,
      botDisplayName: botName,
    );
  }
}

/// Refreshes pending approval todos and decisions across active projects.
void triggerPrimaryTodosDecisionsReconcile({
  required WorkspaceNotifier workspaceNotifier,
  required TodosTasksNotifier? todosTasksNotifier,
  required bool Function() isDisposed,
}) {
  if (isDisposed() || todosTasksNotifier == null) return;
  final WorkspaceState wsNow = workspaceNotifier.snapshotState;
  final Map<int, String> botNamesById = <int, String>{
    for (final BotItem b in wsNow.bots) b.id: b.name,
  };
  final List<int> activeProjIds = wsNow.projects
      .where((ProjectItem p) => !p.archived && p.id > 0)
      .map((ProjectItem p) => p.id)
      .toList();
  if (activeProjIds.isEmpty && wsNow.selectedProjectId > 0) {
    activeProjIds.add(wsNow.selectedProjectId);
  }
  unawaited(
    todosTasksNotifier.refreshPendingTodosAndDecisions(
      projIds: activeProjIds,
      botNamesById: botNamesById,
    ),
  );
}

/// Updates lightweight bot presence dots for any inbound `TOPIC_TURN_STREAM` payload.
void applyTopicTurnStreamPresence({
  required PresenceNotifier presenceNotifier,
  required Map<String, Object?> payload,
  required String kind,
  required int convId,
  required int botId,
}) {
  if (botId <= 0) return;
  final int? turnId = (payload['turn_id'] as num?)?.toInt();
  if (kind == 'done' || kind == 'error' || kind == 'cancelled') {
    presenceNotifier.markBotIdle(botId);
  } else if (kind == 'thinking') {
    presenceNotifier.syncFromTurnStream(
      botId: botId,
      code: BotPresenceCode.thinking,
      convId: convId > 0 ? convId : null,
      turnId: turnId,
    );
  } else if (kind == 'tool_step' || kind == 'tool') {
    presenceNotifier.syncFromTurnStream(
      botId: botId,
      code: BotPresenceCode.toolCalling,
      convId: convId > 0 ? convId : null,
      turnId: turnId,
    );
  } else if (kind == 'phase') {
    final String phase =
        (payload['phase'] ?? '').toString().trim().toLowerCase();
    final BotPresenceCode phaseCode =
        tryParseBotPresenceCode(phase) ?? BotPresenceCode.starting;
    presenceNotifier.syncFromTurnStream(
      botId: botId,
      code: phaseCode,
      convId: convId > 0 ? convId : null,
      turnId: turnId,
    );
  } else if (kind == 'delta' || kind == 'text') {
    presenceNotifier.syncFromTurnStream(
      botId: botId,
      code: BotPresenceCode.streaming,
      convId: convId > 0 ? convId : null,
      turnId: turnId,
    );
  }
}

/// Resumes active streams after reconnect/replay_gap snapshot recovery while honoring visibility gating.
void dispatchSnapshotRecoveredStreamResume({
  required PrimaryConnector connector,
  required ChatNotifier chatNotifier,
  required PresenceNotifier presenceNotifier,
  required StreamTimelineNotifier? timelineNotifier,
  required ChatState Function()? readChatState,
  required Map<String, Object?> snapshot,
  required bool hasVisibilityGating,
  required ChatVisibilityGate? visibilityGate,
  required int Function() resolveVisibleConvId,
  required bool Function(int convId, {int botId}) isForegroundConv,
}) {
  if (!hasVisibilityGating) {
    unawaited(resumeActiveStreamsFromCore(
      rpc: connector, chatNotifier: chatNotifier, presenceNotifier: presenceNotifier,
      timelineNotifier: timelineNotifier, currentChatState: readChatState?.call(),
    ));
    return;
  }
  final Set<int> fgConvIds = visibilityGate != null
      ? visibilityGate.visibleConvIds
      : <int>{if (resolveVisibleConvId() > 0) resolveVisibleConvId()};
  if (fgConvIds.isNotEmpty) {
    for (final int fgConvId in fgConvIds) {
      if (!isForegroundConv(fgConvId)) continue;
      if (visibilityGate == null || visibilityGate.tryBeginResume(fgConvId)) {
        unawaited(
          resumeActiveStreamsFromCore(
            rpc: connector, chatNotifier: chatNotifier, presenceNotifier: presenceNotifier,
            timelineNotifier: timelineNotifier, currentChatState: readChatState?.call(), convId: fgConvId,
          ).whenComplete(() {
            visibilityGate?.endResume(fgConvId);
            visibilityGate?.clearNeedsHydrate(fgConvId);
          }),
        );
      }
    }
  } else if (visibilityGate != null) {
    final Object? rawConvs = snapshot['conversations'] ?? snapshot['convs'];
    if (rawConvs is List<Object?>) {
      for (final Object? item in rawConvs) {
        if (item is Map<Object?, Object?>) {
          final int cid = (item['id'] as num?)?.toInt() ?? (item['conv_id'] as num?)?.toInt() ?? 0;
          if (cid > 0) visibilityGate.markNeedsHydrate(cid);
        }
      }
    }
  }
}

import 'dart:async';

import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'catalog_models_state.dart';
import 'chat_push_helpers.dart';
import 'chat_state.dart';
import 'cluster_state.dart';
import 'keyed_debounce_scheduler.dart';
import 'model_visibility_state.dart';
import 'presence_state.dart';
import 'primary_push_sync_ops.dart';
import 'primary_session_hydrator.dart';
import 'stream_handoff_state.dart';
import 'todos_tasks_state.dart';
import 'voice_asr_state.dart';
import 'workspace_state.dart';

export 'cross_device_alert_provider.dart';

/// Applies a `chat.snapshot` payload onto [workspaceNotifier], preserving valid
/// selections and upserting newly synced projects/bots/groups/conversations.
void applyWorkspaceSnapshot(
  WorkspaceNotifier workspaceNotifier,
  Map<String, Object?> snapshot,
) {
  final WorkspaceState cur = workspaceNotifier.snapshotState;
  List<ProjectItem> nextProjects = cur.projects;
  if (snapshot['projects'] is List<Object?>) {
    final List<ProjectItem> parsed = CoreHydrationMapper.parseProjects(snapshot);
    final Map<int, ProjectItem> prevById = <int, ProjectItem>{
      for (final ProjectItem p in cur.projects) p.id: p,
    };
    nextProjects = parsed.map((ProjectItem p) {
      final ProjectItem? prev = prevById[p.id];
      if (prev != null && p.stages.isEmpty && prev.stages.isNotEmpty) {
        return p.copyWith(stages: prev.stages);
      }
      return p;
    }).toList();
  }

  final Map<int, int> mgrByProjId = <int, int>{
    for (final ProjectItem p in nextProjects) p.id: p.managerBotId,
  };

  List<BotItem> nextBots = cur.bots;
  if (snapshot['bots'] is List<Object?>) {
    final List<Map<String, Object?>> rawBots = CoreHydrationMapper.readMapList(snapshot['bots']);
    final Map<int, BotItem> prevById = <int, BotItem>{for (final BotItem b in cur.bots) b.id: b};
    final List<BotItem> parsedBots = <BotItem>[];
    for (final Map<String, Object?> row in rawBots) {
      final int projId = CoreHydrationMapper.readInt(row['proj_id'], fallback: cur.selectedProjectId);
      final List<BotItem> one = CoreHydrationMapper.parseBots(projId, mgrByProjId[projId] ?? 0, <String, Object?>{'bots': <Object?>[row]});
      if (one.isEmpty) continue;
      final BotItem item = one.first;
      final BotItem? prev = prevById[item.id];
      parsedBots.add(
        prev != null && item.memorySummary.isEmpty && prev.memorySummary.isNotEmpty
            ? item.copyWith(memorySummary: prev.memorySummary)
            : item,
      );
    }
    nextBots = parsedBots;
  }

  List<BotGroupItem> nextGroups = cur.groups;
  if (snapshot['groups'] is List<Object?>) {
    nextGroups = CoreHydrationMapper.parseGroups(cur.selectedProjectId, <String, Object?>{'items': snapshot['groups']});
  }
  List<ConversationItem> nextConvs = cur.conversations;
  final Object? rawConvs = snapshot['conversations'] ?? snapshot['convs'];
  if (rawConvs is List<Object?>) {
    nextConvs = CoreHydrationMapper.parseConversations(cur.selectedProjectId, <String, Object?>{'items': rawConvs});
  }
  int nextProjId = cur.selectedProjectId;
  if (!(nextProjId > 0 && nextProjects.any((ProjectItem p) => p.id == nextProjId)) && nextProjects.isNotEmpty) {
    nextProjId = nextProjects.firstWhere((ProjectItem p) => !p.archived, orElse: () => nextProjects.first).id;
  }

  final List<BotItem> projBots = nextBots.where((BotItem b) => b.projId == nextProjId && !b.hidden).toList();
  int nextBotId = cur.selectedBotId;
  if (!(nextBotId > 0 && projBots.any((BotItem b) => b.id == nextBotId))) {
    if (projBots.isNotEmpty) {
      final int mgrId = mgrByProjId[nextProjId] ?? 0;
      nextBotId = projBots.firstWhere((BotItem b) => b.id == mgrId || b.isManager, orElse: () => projBots.first).id;
    } else if (nextBots.isNotEmpty) {
      nextBotId = nextBots.first.id;
    }
  }
  final List<ConversationItem> projConvs = nextConvs.where((ConversationItem c) => c.projId == nextProjId && !c.dissolved).toList();
  int? nextConvId = cur.selectedConvId;
  final bool convValid = nextConvId != null && nextConvId > 0 && (projConvs.isEmpty || projConvs.any((ConversationItem c) => c.id == nextConvId));
  if (!convValid && projConvs.isNotEmpty) {
    nextConvId = projConvs.first.id;
  } else if ((nextConvId == null || nextConvId <= 0) && nextBotId > 0) {
    nextConvId = nextBotId;
  }
  workspaceNotifier.replaceState(cur.copyWith(
    projects: nextProjects, groups: nextGroups, bots: nextBots,
    conversations: dedupeConversationsById(nextConvs),
    selectedProjectId: nextProjId, selectedBotId: nextBotId, selectedConvId: nextConvId,
  ));
}

/// Wires a live [PrimaryConnector]'s push topics (`TOPIC_TURN_STREAM`, `TOPIC_MSG`,
/// `TOPIC_BOT`, `TOPIC_PROJ`, `TOPIC_CONV`, `TOPIC_TASK`, `TOPIC_TODO`, `TOPIC_ACCT`,
/// `TOPIC_DEV`) and reconnect/sync `chat.snapshot` + `5929 chat.stream.resume` +
/// pending todos/decisions recovery directly into Riverpod notifiers.
void Function() bindPrimaryConnectorPushBridge({
  required PrimaryConnector connector,
  required ChatNotifier chatNotifier,
  required WorkspaceNotifier workspaceNotifier,
  required PresenceNotifier presenceNotifier,
  TodosTasksNotifier? todosTasksNotifier,
  void Function(CrossDeviceAlertEvent alert)? onCrossDeviceAlert,
  void Function(Map<String, Object?> payload, {required bool isForActiveConv})?
      onIncomingMessagePush,
  StreamTimelineNotifier? timelineNotifier,
  ModelVisibilityNotifier? modelVisibilityNotifier,
  CatalogModelsNotifier? catalogModelsNotifier,
  VoiceAsrNotifier? voiceAsrNotifier,
  ClusterNotifier? clusterNotifier,
  void Function()? onClusterPrimaryRedirectCheck,
  ChatVisibilityGate? visibilityGate,
  ChatState Function()? readChatState,
  int? Function()? readVisibleConvId,
}) {
  final KeyedDebounceScheduler debouncer = KeyedDebounceScheduler();
  bool syncNeedsHistory = false;
  bool disposed = false;
  final Set<int> historyInFlightConvs = <int>{};
  final Set<int> historyPendingConvs = <int>{};

  final bool hasVisibilityGating =
      visibilityGate != null || readVisibleConvId != null;

  int resolveVisibleConvId() {
    if (visibilityGate != null) {
      return visibilityGate.visibleConvId;
    }
    if (readVisibleConvId != null) {
      return readVisibleConvId() ?? 0;
    }
    return chatNotifier.activeConvId;
  }

  bool isForegroundConv(int convId, {int botId = 0}) {
    if (visibilityGate != null) {
      return visibilityGate.isForegroundChatConv(convId, botId: botId);
    }
    if (convId <= 0) {
      return false;
    }
    if (readVisibleConvId != null) {
      final int v = readVisibleConvId() ?? 0;
      return v > 0 && convId == v;
    }
    return true;
  }

  void requestConvHistoryRefresh(int targetConvId) {
    if (disposed || targetConvId <= 0) {
      return;
    }
    if (historyInFlightConvs.contains(targetConvId)) {
      historyPendingConvs.add(targetConvId);
      return;
    }
    historyInFlightConvs.add(targetConvId);
    final WorkspaceState wsNow = workspaceNotifier.snapshotState;
    final String botName = wsNow.botForConversationId(targetConvId)?.name ??
        wsNow.botById(wsNow.selectedBotId)?.name ??
        'Bot';
    unawaited(
      chatNotifier
          .loadHistory(
            convId: targetConvId,
            botDisplayName: botName,
          )
          .catchError((Object _) => false)
          .whenComplete(() {
        historyInFlightConvs.remove(targetConvId);
        if (!disposed && historyPendingConvs.remove(targetConvId)) {
          if (!chatNotifier.hasActiveStreamFor(targetConvId)) {
            requestConvHistoryRefresh(targetConvId);
          }
        }
      }),
    );
  }

  Future<void> runSyncRefresh({required bool reloadHistory}) =>
      runPrimaryPushSyncRefresh(
        connector: connector,
        workspaceNotifier: workspaceNotifier,
        chatNotifier: chatNotifier,
        isDisposed: () => disposed,
        reloadHistory: reloadHistory,
        visibilityGate: visibilityGate,
      );

  void scheduleSyncSnapshot({bool reloadHistory = false}) {
    if (reloadHistory) {
      syncNeedsHistory = true;
    }
    debouncer.schedule('sync', const Duration(milliseconds: 200), () {
      final bool needHistory = syncNeedsHistory;
      syncNeedsHistory = false;
      unawaited(runSyncRefresh(reloadHistory: needHistory));
    });
  }

  void triggerTodosDecisionsReconcile() =>
      triggerPrimaryTodosDecisionsReconcile(
        workspaceNotifier: workspaceNotifier,
        todosTasksNotifier: todosTasksNotifier,
        isDisposed: () => disposed,
      );

  void scheduleTodosDecisionsReconcile() {
    if (disposed || todosTasksNotifier == null) {
      return;
    }
    debouncer.schedule(
      'todos',
      const Duration(milliseconds: 200),
      triggerTodosDecisionsReconcile,
    );
  }

  final List<void Function()> unsubs = <void Function()>[
    connector.onTopic(BfTopics.topicTurnStream, (Map<String, Object?> payload) {
      // BF-490: session_handoff anchors are mirrored onto TOPIC_TURN_STREAM; route to timeline only.
      if (SessionHandoffCard.isSessionHandoffPayload(payload)) {
        timelineNotifier?.applyMessagePayload(payload);
        return;
      }
      final String kind = (payload['kind'] ?? '').toString().trim().toLowerCase();
      final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
      final int botId = (payload['bot_id'] as num?)?.toInt() ?? 0;

      applyTopicTurnStreamPresence(
        presenceNotifier: presenceNotifier,
        payload: payload,
        kind: kind,
        convId: convId,
        botId: botId,
      );

      // Boss Performance Iron Rule (BF-630 Rev3 §2.3 + P1 perspective fix):
      // gate BOTH timelineNotifier and chatNotifier strictly to active visible
      // perspective targets (Dialog conv / Session conv / Bot视角 all non-dissolved convs).
      if (hasVisibilityGating && !isForegroundConv(convId, botId: botId)) {
        if (convId > 0) {
          visibilityGate?.markNeedsHydrate(convId);
          if (kind == 'done' || kind == 'error' || kind == 'cancelled') {
            chatNotifier.clearBackgroundStreamIfAny(convId);
            timelineNotifier?.clearLiveConv(convId);
          }
        }
        return;
      }

      timelineNotifier?.applyTurnStreamPush(payload);
      chatNotifier.applyTurnStreamPush(payload);
    }),
    connector.onTopic(BfTopics.topicTurnMetric, (Map<String, Object?> payload) {
      chatNotifier.applyTurnMetricPush(payload);
    }),
    connector.onTopic(BfTopics.topicMsg, (Map<String, Object?> payload) {
      if (isWireSyncPayload(payload)) {
        scheduleSyncSnapshot(reloadHistory: true);
        return;
      }
      final String event =
          (payload['event'] ?? payload['kind'] ?? '').toString().trim().toLowerCase();
      final int convId = (payload['conv_id'] as num?)?.toInt() ?? 0;
      final int senderBotId = (payload['sender_bot_id'] as num?)?.toInt() ??
          (payload['bot_id'] as num?)?.toInt() ??
          0;
      final bool isForActiveConv = hasVisibilityGating
          ? isForegroundConv(convId, botId: senderBotId)
          : (convId > 0 && convId == resolveVisibleConvId());

      // BF-630 Rev3 §2.3 B.2: background TOPIC_MSG NEVER triggers loadHistory
      // or heavy timeline/message rebuilds; mark needsHydrate and notify service.
      if (hasVisibilityGating && !isForActiveConv) {
        if (convId > 0) {
          visibilityGate?.markNeedsHydrate(convId);
        }
        if (SessionHandoffCard.isSessionHandoffPayload(payload)) {
          timelineNotifier?.applyMessagePayload(payload);
        }
        onIncomingMessagePush?.call(payload, isForActiveConv: false);
        return;
      }

      timelineNotifier?.applyMessagePayload(payload);
      final bool streamingNow =
          convId > 0 && chatNotifier.hasActiveStreamFor(convId);

      if (event == 'msg_dispatched' ||
          event == 'msg_withdrawn' ||
          event == 'msg_requeued') {
        chatNotifier.applyMessagePush(payload);
        if (isForActiveConv && !streamingNow) {
          requestConvHistoryRefresh(convId);
        }
        return;
      }
      if (!wirePayloadHasMsgBody(payload)) {
        if (isForActiveConv && !(streamingNow && event == 'msg_updated')) {
          requestConvHistoryRefresh(convId);
        }
        return;
      }
      // P-4: Complete-body TOPIC_MSG push is directly upserted into ChatNotifier
      // without triggering a redundant full 50-message loadHistory HTTP round-trip.
      chatNotifier.applyMessagePush(payload);
      onIncomingMessagePush?.call(payload, isForActiveConv: isForActiveConv);
    }),
    connector.onTopic(BfTopics.topicConv, (Map<String, Object?> payload) {
      if (isWireSyncPayload(payload)) {
        scheduleSyncSnapshot(reloadHistory: true);
        return;
      }
      final String event =
          (payload['event'] ?? payload['action'] ?? '').toString().toLowerCase();
      if (event.contains('created') ||
          event.contains('updated') ||
          event.contains('dissolved')) {
        scheduleSyncSnapshot(reloadHistory: false);
      }
    }),
    connector.onTopic(BfTopics.topicBot, (Map<String, Object?> payload) {
      if (isWireSyncPayload(payload)) {
        scheduleSyncSnapshot(reloadHistory: false);
        return;
      }
      final String event =
          (payload['event'] ?? payload['kind'] ?? '').toString().toLowerCase();
      if (event == 'bot_retired') {
        workspaceNotifier.applyWorkerRetiredPush(payload);
        return;
      }
      if (event == 'bot_woken') {
        final bool applied = workspaceNotifier.applyWorkerWokenPush(payload);
        if (!applied) {
          scheduleSyncSnapshot(reloadHistory: false);
        }
        return;
      }
      if (event == 'bot_created' || event == 'bot_deleted') {
        scheduleSyncSnapshot(reloadHistory: false);
        return;
      }
      if (event == 'bot_updated' ||
          payload.containsKey('org_role') ||
          payload.containsKey('orgRole') ||
          payload.containsKey('model') ||
          payload.containsKey('effort') ||
          payload.containsKey('reasoning_tier') ||
          payload.containsKey('perm_mode') ||
          payload.containsKey('avatar_json') ||
          payload.containsKey('name')) {
        final bool patched = workspaceNotifier.applyBotUpdatedPush(payload);
        if (!patched) {
          scheduleSyncSnapshot(reloadHistory: false);
        }
      }
      if (payload.containsKey('state') ||
          payload.containsKey('state_name') ||
          payload.containsKey('stateName') ||
          payload.containsKey('presence_seq') ||
          event == 'presence') {
        presenceNotifier.applyPushJson(payload);
        final BotPresenceStatus parsed = parseBotPresenceStatus(
          payload['state'] ?? payload['status'],
          payload['state_name'] ?? payload['stateName'],
        );
        if (parsed == BotPresenceStatus.starting ||
            parsed == BotPresenceStatus.streaming) {
          final int botId = (payload['bot_id'] as num?)?.toInt() ?? 0;
          final int? activeConvId = (payload['active_conv_id'] as num?)?.toInt() ??
              (payload['activeConvId'] as num?)?.toInt() ??
              (payload['conv_id'] as num?)?.toInt();
          final int? activeTurnId = (payload['active_turn_id'] as num?)?.toInt() ??
              (payload['turn_id'] as num?)?.toInt();
          chatNotifier.touchActiveStreamHeartbeatForBot(
            botId: botId,
            activeConvId: activeConvId,
            activeTurnId: activeTurnId,
          );
        }
      }
    }),
    connector.onTopic(BfTopics.topicProj, (Map<String, Object?> payload) {
      if (isWireSyncPayload(payload)) {
        scheduleSyncSnapshot(reloadHistory: false);
        return;
      }
      final bool patched = workspaceNotifier.applyProjectUpdatedPush(payload);
      if (!patched) {
        scheduleSyncSnapshot(reloadHistory: false);
      }
    }),
    connector.onTopic(BfTopics.topicTask, (Map<String, Object?> payload) {
      if (todosTasksNotifier == null) {
        return;
      }
      if (isWireSyncPayload(payload)) {
        scheduleTodosDecisionsReconcile();
        return;
      }
      final int activeProjId = workspaceNotifier.snapshotState.selectedProjectId;
      final CrossDeviceAlertEvent? alert = todosTasksNotifier.applyTaskPush(
        payload,
        activeProjId: activeProjId > 0 ? activeProjId : null,
      );
      if (alert != null) {
        onCrossDeviceAlert?.call(alert);
      }
    }),
    connector.onTopic(BfTopics.topicTodo, (Map<String, Object?> payload) {
      if (todosTasksNotifier == null) {
        return;
      }
      if (isWireSyncPayload(payload)) {
        scheduleTodosDecisionsReconcile();
        return;
      }
      final Map<int, String> botNamesById = <int, String>{
        for (final BotItem b in workspaceNotifier.snapshotState.bots) b.id: b.name,
      };
      final CrossDeviceAlertEvent? alert = todosTasksNotifier.applyTodoPush(
        payload,
        botNamesById: botNamesById,
      );
      if (alert != null) {
        onCrossDeviceAlert?.call(alert);
      }
    }),
    connector.onTopic(BfTopics.topicAcct, (Map<String, Object?> payload) {
      modelVisibilityNotifier?.applyAcctPush(payload);
      catalogModelsNotifier?.applyAcctPush(payload);
    }),
    connector.onTopic(BfTopics.topicToolState, (Map<String, Object?> payload) {
      if (voiceAsrNotifier == null) {
        return;
      }
      final String event =
          (payload['event'] ?? payload['action'] ?? payload['kind'] ?? '')
              .toString()
              .trim()
              .toLowerCase();
      if (event == 'voice.asr.config_updated' ||
          event == 'voice_asr_config_updated') {
        unawaited(voiceAsrNotifier.loadConfig());
      }
    }),
    connector.onTopic(BfTopics.topicDev, (Map<String, Object?> payload) {
      final TopicDevPushClassification kind = classifyTopicDevClusterPush(payload);
      if (kind.isSyncApplied) {
        scheduleSyncSnapshot(reloadHistory: true);
        scheduleTodosDecisionsReconcile();
      }
      if (kind.isClusterRoleChanged) {
        // Strictly never feed unsigned Topic 13 frames into PrimaryConnector.handleFailoverNotification.
        if (clusterNotifier != null) {
          unawaited(clusterNotifier.onClusterRoleChangedPush());
        }
        onClusterPrimaryRedirectCheck?.call();
      } else if (kind.isHandoverRollback) {
        final String targetDev = (payload['target_device_id'] ?? '').toString().trim();
        final String reason = (payload['reason'] ?? '').toString().trim();
        if (clusterNotifier != null) {
          unawaited(
            clusterNotifier
                .onHandoverRollbackPush(targetDeviceId: targetDev, reason: reason)
                .then((String notice) {
              if (!disposed) {
                onCrossDeviceAlert?.call(CrossDeviceAlertEvent(
                  kind: 'cluster',
                  refId: 'rollback_${DateTime.now().millisecondsSinceEpoch}',
                  projId: workspaceNotifier.snapshotState.selectedProjectId,
                  title: notice,
                  isHighRisk: true,
                  createdAtMs: DateTime.now().millisecondsSinceEpoch,
                ));
              }
            }),
          );
        }
      } else if (kind.isTopologyEvent && clusterNotifier != null) {
        debouncer.schedule('topology', const Duration(milliseconds: 300), () {
          if (!disposed) {
            unawaited(clusterNotifier.refreshCluster());
          }
        });
      }
    }),
    connector.onSnapshotRecovered(
      (Map<String, Object?> snapshot, String reason) {
        if (reason == 'reconnect') {
          presenceNotifier.resetSeqs();
        }
        chatNotifier.applySnapshot(snapshot);
        timelineNotifier?.applySnapshotMessages(snapshot);
        applyWorkspaceSnapshot(workspaceNotifier, snapshot);
        if (visibilityGate != null &&
            visibilityGate.isChatForegroundVisible &&
            visibilityGate.perspective == ChatPerspective.bot) {
          visibilityGate.syncFromWorkspace(workspaceNotifier.snapshotState);
        }
        if (!disposed && (reason == 'reconnect' || reason == 'replay_gap')) {
          dispatchSnapshotRecoveredStreamResume(
            connector: connector,
            chatNotifier: chatNotifier,
            presenceNotifier: presenceNotifier,
            timelineNotifier: timelineNotifier,
            readChatState: readChatState,
            snapshot: snapshot,
            hasVisibilityGating: hasVisibilityGating,
            visibilityGate: visibilityGate,
            resolveVisibleConvId: resolveVisibleConvId,
            isForegroundConv: isForegroundConv,
          );
          triggerTodosDecisionsReconcile();
        }
      },
    ),
  ];
  return () {
    disposed = true;
    debouncer.dispose();
    historyInFlightConvs.clear();
    historyPendingConvs.clear();
    for (final void Function() fn in unsubs) {
      fn();
    }
  };
}

import 'dart:async';

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'account_state.dart';
import 'app_providers.dart';
import 'chat_state.dart';
import 'cluster_state.dart';
import 'files_state.dart';
import 'presence_state.dart';
import 'primary_session_hydrator.dart';
import 'todos_tasks_state.dart';
import 'workspace_state.dart';

Map<String, VendorHarnessDiag> _parseHarnessDiagFromCatalog(
  Map<String, Object?> catalogResp,
) {
  final Object? raw = catalogResp['harnesses'] ?? catalogResp['harness_diag'];
  if (raw is! List<Object?>) {
    return const <String, VendorHarnessDiag>{};
  }
  final Map<String, VendorHarnessDiag> out = <String, VendorHarnessDiag>{};
  for (final Object? entry in raw) {
    if (entry is Map<Object?, Object?>) {
      final VendorHarnessDiag? diag = VendorHarnessDiag.tryFromJson(entry);
      if (diag != null) {
        out[diag.vendor] = diag;
      }
    }
  }
  return Map<String, VendorHarnessDiag>.unmodifiable(out);
}

/// Resumes active streams via `5929 chat.stream.resume` (`{}` or `{conv_id}`),
/// forwarding `blocks` / `block_seq` / `finished_at_ms` into [streamTimelineProvider],
/// [chatProvider], and [presenceProvider] (`BF-497`).
Future<List<ResumedStreamRecord>> resumeActiveStreams(
  Ref ref, {
  int? convId,
}) {
  return resumeActiveStreamsFromCore(
    rpc: ref.read(primaryConnectorProvider),
    chatNotifier: ref.read(chatProvider.notifier),
    presenceNotifier: ref.read(presenceProvider.notifier),
    timelineNotifier: ref.read(streamTimelineProvider.notifier),
    currentChatState: ref.read(chatProvider),
    convId: convId,
  );
}

/// Computes local midnight (00:00:00.000) epoch milliseconds for `acct.usage.query`
/// (`P1-PORTABLE-TOKEN`: C11 filters strictly by `since_ms`; omitting `since_ms` returns all-time rows).
int computeLocalTodayStartMs({DateTime? now}) {
  final DateTime dt = now ?? DateTime.now();
  return DateTime(dt.year, dt.month, dt.day).millisecondsSinceEpoch;
}

/// Fetches authoritative live data from primary C11 core across all core RPCs
/// and hydrates every Riverpod domain notifier (including `BF-483` model visibility,
/// `BF-500` voice ASR config, `BF-490` handoff cards, and `BF-497` `5929` stream resume).
Future<void> syncAllStoresFromCore(Ref ref) async {
  final PortableRpcClient rpc = ref.read(primaryConnectorProvider);

  Future<Map<String, Object?>?> safeCall(
    String method,
    Map<String, Object?> params,
    int linkId,
  ) async {
    try {
      final Map<String, Object?> resp =
          await rpc.call(method, params, linkId: linkId);
      if (resp['ok'] == false) {
        return null;
      }
      return resp;
    } on Object {
      return null;
    }
  }

  // 1. Parallel top-level hydration via type-safe Record destructuring (zero positional index fragility, BF-550 P2-1 + BF-702 4876).
  final (
    (projResp, clusterStatusResp, nodeListResp, quotaResp, usageResp, todoResp),
    (vaultResp, schedResp, snapResp, catalogResp, asrCfgResp, budgetResp),
  ) = await (
    (
      safeCall('chat.proj.list', const <String, Object?>{}, BfRpcIds.chatProjList),
      safeCall('dev.cluster.status', const <String, Object?>{}, BfRpcIds.devClusterStatus),
      safeCall('dev.node.list', const <String, Object?>{}, BfRpcIds.devNodeList),
      safeCall('acct.quota.get', const <String, Object?>{}, BfRpcIds.acctQuotaGet),
      safeCall(
        'acct.usage.query',
        <String, Object?>{
          'since_ms': computeLocalTodayStartMs(),
          'tz_offset_min': computeLocalTzOffsetMin(),
        },
        BfRpcIds.acctUsageQuery,
      ),
      safeCall('sec.todo.list', const <String, Object?>{}, BfRpcIds.secTodoList),
    ).wait,
    (
      safeCall('sec.vault.list', const <String, Object?>{}, BfRpcIds.secVaultList),
      safeCall('task.schedule.list', const <String, Object?>{}, BfRpcIds.taskScheduleList),
      safeCall('chat.snapshot', const <String, Object?>{'reason': 'sync'}, BfRpcIds.chatSnapshot),
      safeCall('catalog.list', const <String, Object?>{}, BfRpcIds.catalogList),
      safeCall('voice.asr.config.get', const <String, Object?>{}, BfRpcIds.voiceAsrConfigGet),
      safeCall('acct.budget.get', const <String, Object?>{}, BfRpcIds.acctBudgetGet),
    ).wait,
  ).wait;

  // 1b. BF-483 model visibility + BF-632 live model catalog + BF-496 optional CLI diagnostics + BF-500 voice ASR config.
  if (catalogResp != null) {
    ref.read(modelVisibilityProvider.notifier).applyCatalogListResponse(catalogResp);
    ref.read(catalogModelsProvider.notifier).applyCatalogListResponse(catalogResp);
    final Map<String, VendorHarnessDiag> diagMap =
        _parseHarnessDiagFromCatalog(catalogResp);
    if (diagMap.isNotEmpty) {
      ref.read(harnessDiagProvider.notifier).state = diagMap;
    }
    ref.read(catalogProbedProvider.notifier).state = true;
  }
  if (asrCfgResp != null) {
    ref.read(voiceAsrProvider.notifier).applyConfigResponse(asrCfgResp);
  }

  // 2. Workspace projects, bots, groups, conversations
  final List<ProjectItem> projects = projResp != null
      ? CoreHydrationMapper.parseProjects(projResp)
      : const <ProjectItem>[];
  final List<BotItem> allBots = <BotItem>[];
  final List<BotGroupItem> allGroups = <BotGroupItem>[];
  final List<ConversationItem> allConvs = <ConversationItem>[];
  final List<LibraryAttachment> allAttachments = <LibraryAttachment>[];

  for (final ProjectItem proj in projects) {
    final (botsResp, convsResp, attachResp, groupsResp) = await (
      safeCall(
        'chat.bot.list',
        <String, Object?>{'proj_id': proj.id},
        BfRpcIds.chatBotList,
      ),
      safeCall(
        'chat.conv.list',
        <String, Object?>{'proj_id': proj.id},
        BfRpcIds.chatConvList,
      ),
      safeCall(
        'tool.file.attach.list',
        <String, Object?>{'proj_id': proj.id},
        BfRpcIds.toolFileAttachList,
      ),
      safeCall(
        'chat.group.list',
        <String, Object?>{'proj_id': proj.id},
        BfRpcIds.chatGroupList,
      ),
    ).wait;
    if (botsResp != null) {
      allBots.addAll(
        CoreHydrationMapper.parseBots(proj.id, proj.managerBotId, botsResp),
      );
    }
    if (convsResp != null) {
      allConvs.addAll(
        CoreHydrationMapper.parseConversations(proj.id, convsResp),
      );
    }
    if (attachResp != null) {
      allAttachments.addAll(CoreHydrationMapper.parseAttachments(attachResp));
    }
    if (groupsResp != null) {
      allGroups.addAll(CoreHydrationMapper.parseGroups(proj.id, groupsResp));
    }
  }

  final List<ConversationItem> dedupedConvs = dedupeConversationsById(allConvs);
  allConvs
    ..clear()
    ..addAll(dedupedConvs);

  final WorkspaceState prevWs = ref.read(workspaceProvider);
  final ClusterState prevCluster = ref.read(clusterProvider);
  final int? openFullScreenConvId = ref.read(phoneFullScreenConvIdProvider);
  final ChatNotifier chatNotifier = ref.read(chatProvider.notifier);

  final String nextLocalDevId =
      (clusterStatusResp?['local_device_id'] ?? '').toString().trim();
  final String nextRole =
      (clusterStatusResp?['role'] ?? '').toString().trim();
  final bool hostSwitched = prevCluster.localDeviceId.isNotEmpty &&
      nextLocalDevId.isNotEmpty &&
      prevCluster.localDeviceId != nextLocalDevId;

  // Snapshot old-host semantic UIDs before remapping onto the new host (`BF-662`).
  final ProjectItem? prevProjObj = prevWs.activeProject;
  final BotItem? prevBotObj = prevWs.activeBot;
  final int prevOpenConvId =
      (openFullScreenConvId != null && openFullScreenConvId > 0)
          ? openFullScreenConvId
          : (chatNotifier.activeConvId > 0
              ? chatNotifier.activeConvId
              : (prevWs.selectedConvId ?? 0));
  final ConversationItem? prevConvObj =
      prevOpenConvId > 0 ? prevWs.conversationById(prevOpenConvId) : null;

  int selectedProjId = 0;
  if (hostSwitched && prevProjObj != null) {
    final ProjectItem? byUid = prevProjObj.projUid.isNotEmpty
        ? projects.cast<ProjectItem?>().firstWhere(
              (ProjectItem? p) =>
                  p != null && p.projUid == prevProjObj.projUid,
              orElse: () => null,
            )
        : null;
    final ProjectItem? byName = byUid ??
        projects.cast<ProjectItem?>().firstWhere(
              (ProjectItem? p) => p != null && p.name == prevProjObj.name,
              orElse: () => null,
            );
    selectedProjId =
        byName?.id ?? (projects.isNotEmpty ? projects.first.id : 0);
  } else {
    final bool prevProjValid = prevWs.selectedProjectId > 0 &&
        projects.any((ProjectItem p) => p.id == prevWs.selectedProjectId);
    selectedProjId = prevProjValid
        ? prevWs.selectedProjectId
        : (projects.isNotEmpty ? projects.first.id : 0);
  }
  final List<BotItem> activeProjBots = allBots
      .where((BotItem b) => b.projId == selectedProjId && !b.hidden)
      .toList();
  BotItem? prevBot;
  if (hostSwitched && prevBotObj != null) {
    prevBot = prevBotObj.botUid.isNotEmpty
        ? activeProjBots.cast<BotItem?>().firstWhere(
              (BotItem? b) => b != null && b.botUid == prevBotObj.botUid,
              orElse: () => null,
            )
        : null;
    prevBot ??= activeProjBots.cast<BotItem?>().firstWhere(
          (BotItem? b) => b != null && b.name == prevBotObj.name,
          orElse: () => null,
        );
  } else if (prevWs.selectedBotId > 0) {
    prevBot = activeProjBots.cast<BotItem?>().firstWhere(
          (BotItem? b) => b != null && b.id == prevWs.selectedBotId,
          orElse: () => null,
        );
  }
  final BotItem? selectedBot = prevBot ??
      (activeProjBots.isNotEmpty
          ? activeProjBots.first
          : (allBots.isNotEmpty ? allBots.first : null));
  final int selectedBotId = selectedBot?.id ?? 0;
  final WorkspaceState hydratedWs = WorkspaceState(
    projects: projects,
    groups: allGroups,
    bots: allBots,
    conversations: allConvs,
    selectedProjectId: selectedProjId,
    selectedBotId: selectedBotId,
    perspective: prevWs.perspective,
  );
  final List<ConversationItem> activeProjConvs = allConvs
      .where((ConversationItem c) => c.projId == selectedProjId && !c.dissolved)
      .toList();
  int? selectedConvId;
  if (hostSwitched) {
    if (prevConvObj != null && prevConvObj.convUid.isNotEmpty) {
      final ConversationItem? byUid = activeProjConvs
          .cast<ConversationItem?>()
          .firstWhere(
            (ConversationItem? c) =>
                c != null && c.convUid == prevConvObj.convUid,
            orElse: () => null,
          );
      selectedConvId = byUid?.id;
    }
    if (selectedConvId == null && prevConvObj != null && prevConvObj.isGroup) {
      final ConversationItem? byTitle = activeProjConvs
          .cast<ConversationItem?>()
          .firstWhere(
            (ConversationItem? c) =>
                c != null && c.isGroup && c.title == prevConvObj.title,
            orElse: () => null,
          );
      selectedConvId = byTitle?.id;
    }
    selectedConvId ??= selectedBot != null
        ? hydratedWs.resolveDirectConvId(selectedBot)
        : (activeProjConvs.isNotEmpty ? activeProjConvs.first.id : null);
  } else {
    final int preservedOpenConvId =
        (openFullScreenConvId != null && openFullScreenConvId > 0)
            ? openFullScreenConvId
            : chatNotifier.activeConvId;
    final bool openConvValid = preservedOpenConvId > 0 &&
        (allConvs.isEmpty ||
            allConvs.any(
              (ConversationItem c) =>
                  c.id == preservedOpenConvId && !c.dissolved,
            ));
    selectedConvId = openConvValid
        ? preservedOpenConvId
        : (selectedBot != null
            ? hydratedWs.resolveDirectConvId(selectedBot)
            : (activeProjConvs.isNotEmpty ? activeProjConvs.first.id : null));
  }

  ref.read(workspaceProvider.notifier).replaceState(
        hydratedWs.copyWith(selectedConvId: selectedConvId),
      );

  // 3. Chat snapshot, foreground-scoped conversation history & BF-630 scoped `5929`
  final StreamTimelineNotifier timelineNotifier =
      ref.read(streamTimelineProvider.notifier);
  final ChatVisibilityGate gate = ref.read(chatVisibilityGateProvider);
  if (hostSwitched) {
    chatNotifier.migrateDraftOnHostSwitch(
      fromConvId: prevOpenConvId,
      toConvId: selectedConvId ?? 0,
      clearOldHostMessages: true,
    );
    timelineNotifier.clearLiveConvsExcept(0);
    if (openFullScreenConvId != null &&
        openFullScreenConvId > 0 &&
        selectedConvId != null &&
        selectedConvId > 0) {
      ref.read(phoneFullScreenConvIdProvider.notifier).state = selectedConvId;
    }
  }
  if (snapResp != null) {
    chatNotifier.applySnapshot(snapResp);
    timelineNotifier.applySnapshotMessages(snapResp);
  }
  final WorkspaceState wsAfter = ref.read(workspaceProvider);
  final int historyConvId = chatNotifier.activeConvId > 0
      ? chatNotifier.activeConvId
      : (selectedConvId ?? 0);
  if (historyConvId > 0 && chatNotifier.activeConvId <= 0) {
    chatNotifier.selectConversation(historyConvId);
  }
  if (gate.isChatForegroundVisible) {
    gate.syncFromWorkspace(
      wsAfter,
      convIdOverride: (hostSwitched && selectedConvId != null && selectedConvId > 0)
          ? selectedConvId
          : null,
    );
  }
  final Set<int> visibleIds = gate.visibleConvIds;
  if (!gate.isChatForegroundVisible || visibleIds.isEmpty) {
    chatNotifier.clearBackgroundStreamsExcept(0);
    timelineNotifier.clearLiveConvsExcept(0);
  } else {
    chatNotifier.clearBackgroundStreamsExceptSet(visibleIds);
    timelineNotifier.clearLiveConvsExceptSet(visibleIds);
    for (final int cid in visibleIds) {
      final bool shouldLoad = cid == historyConvId ||
          gate.needsHydrate(cid) ||
          !chatNotifier.hasMessagesFor(cid);
      if (shouldLoad) {
        final String botName = wsAfter.botForConversationId(cid)?.name ??
            wsAfter.botById(selectedBotId)?.name ??
            'Bot';
        await chatNotifier.loadHistory(
          convId: cid,
          botDisplayName: botName,
        );
      }
      if (gate.tryBeginResume(cid)) {
        try {
          await resumeActiveStreams(ref, convId: cid);
        } finally {
          gate.endResume(cid);
          gate.clearNeedsHydrate(cid);
        }
      } else {
        gate.clearNeedsHydrate(cid);
      }
    }
  }

  // 4. Cluster status & nodes (`BF-672`: preserve existing nodes when nodeListResp fails/null)
  final ClusterState curCluster = ref.read(clusterProvider);
  final String primaryDevId = (clusterStatusResp?['primary_device_id'] ??
          clusterStatusResp?['local_device_id'] ??
          curCluster.primaryDeviceId)
      .toString()
      .trim();
  final int clusterEpoch = CoreHydrationMapper.readInt(
    clusterStatusResp?['cluster_epoch'],
    fallback: curCluster.clusterEpoch,
  );
  final bool nodeListValid = nodeListResp != null &&
      nodeListResp['ok'] != false &&
      (nodeListResp['nodes'] is List || nodeListResp['items'] is List);
  final List<ClusterNode> nodes = nodeListValid
      ? CoreHydrationMapper.parseClusterNodes(
          nodeListResp,
          primaryDeviceId: primaryDevId,
        )
      : curCluster.nodes;
  final ClusterState nextCluster = ClusterState(
    clusterEpoch: clusterEpoch,
    primaryDeviceId: primaryDevId,
    nodes: nodes,
    managedByBot: curCluster.managedByBot,
    auditEntries: curCluster.auditEntries,
    role: nextRole.isNotEmpty ? nextRole : curCluster.role,
    localDeviceId: nextLocalDevId.isNotEmpty ? nextLocalDevId : curCluster.localDeviceId,
    lastRefreshedAtMs: nodeListValid
        ? DateTime.now().millisecondsSinceEpoch
        : curCluster.lastRefreshedAtMs,
  );
  ref.read(clusterProvider.notifier).replaceState(nextCluster);
  if (nextCluster.isFollowerAttached) {
    unawaited(
      ref
          .read(portablePrimaryRedirectorProvider)
          .maybeRedirectFromFollower(reason: 'sync'),
    );
  }

  // 5. Account & quota
  final AccountState curAcct = ref.read(accountProvider);
  final String coreAcctName =
      (clusterStatusResp?['account_name'] ?? '').toString().trim();
  final String coreAvatar =
      (clusterStatusResp?['avatar_json'] ?? '').toString().trim();
  ref.read(accountProvider.notifier).applySyncedAccount(
        accountName:
            coreAcctName.isNotEmpty ? coreAcctName : curAcct.accountName,
        avatarJson: coreAvatar.isNotEmpty ? coreAvatar : curAcct.avatarJson,
        enrolled: true,
        quotaBuckets: quotaResp != null
            ? CoreHydrationMapper.parseQuotaBuckets(quotaResp)
            : const <QuotaBucketItem>[],
      );

  // 6. Tasks, todos, vault, schedules, usage + real 4876 budget (domain-isolated BF-717 + BF-702)
  final Map<int, String> botNames = <int, String>{
    for (final BotItem b in allBots) b.id: b.name,
  };
  ref.read(approvalsProvider.notifier).replaceState(
    ApprovalsState(
      todos: todoResp != null
          ? CoreHydrationMapper.parseTodos(todoResp, botNamesById: botNames)
          : const <ApprovalTodoItem>[],
      vaultItems: vaultResp != null
          ? CoreHydrationMapper.parseVaultItems(vaultResp)
          : const <VaultMetadataItem>[],
    ),
  );
  ref.read(tasksScheduleProvider.notifier).replaceState(
    TasksScheduleState(
      schedules: schedResp != null
          ? CoreHydrationMapper.parseSchedules(schedResp, botNamesById: botNames)
          : const <PortableScheduleItem>[],
    ),
  );
  ref.read(usageProvider.notifier).applyHydratedUsage(
    usageResp: usageResp,
    budgetResp: budgetResp,
    projId: selectedProjId,
  );
  final TasksScheduleNotifier tasksNotifier =
      ref.read(tasksScheduleProvider.notifier);
  final TodosTasksNotifier ttNotifier = ref.read(todosTasksProvider.notifier);
  // Load tasks across all non-archived projects so every project card renders real counts & progress.
  final List<ProjectItem> activeProjects =
      projects.where((ProjectItem p) => !p.archived).toList();
  for (final ProjectItem proj in activeProjects) {
    await tasksNotifier.loadTasks(projId: proj.id, botNamesById: botNames);
  }
  final List<int> activeProjIds = activeProjects
      .map((ProjectItem p) => p.id)
      .where((int id) => id > 0)
      .toList();
  if (activeProjIds.isNotEmpty) {
    await ttNotifier.refreshDecisionsForProjects(activeProjIds);
  } else if (selectedProjId > 0) {
    await ref.read(approvalsProvider.notifier).refreshDecisions(projId: selectedProjId);
  }

  // 7. Files
  ref.read(filesProvider.notifier).replaceItems(allAttachments);
}

void _applySnapshotPresences(
  PresenceNotifier presenceNotifier,
  PresenceState currentPresence,
  Map<String, Object?> snapResp,
) {
  final Object? raw = snapResp['presences'] ?? snapResp['bot_presences'];
  if (raw is! List<Object?> || raw.isEmpty) {
    return;
  }
  final List<BotPresenceEntry> entries = <BotPresenceEntry>[];
  for (final Object? item in raw) {
    if (item is! Map<Object?, Object?>) {
      continue;
    }
    final int botId = CoreHydrationMapper.readInt(item['bot_id']);
    if (botId <= 0) {
      continue;
    }
    final Object? rawStateName = item['state_name'] ?? item['stateName'];
    final BotPresenceCode code = parseBotPresenceCode(
      item['state'] ?? item['status'],
      rawStateName,
    );
    final int seq = CoreHydrationMapper.readInt(
      item['presence_seq'] ?? item['seq'],
      fallback: (currentPresence.forBot(botId)?.presenceSeq ?? 0) + 1,
    );
    final Object? rawTurn = item['active_turn_id'] ?? item['turn_id'];
    final int activeConv = CoreHydrationMapper.readInt(
      item['active_conv_id'] ?? item['activeConvId'] ?? item['conv_id'],
    );
    String waitKind =
        (item['wait_kind'] ?? item['waitKind'] ?? '').toString().trim();
    if (waitKind.isEmpty &&
        rawStateName?.toString().trim().toLowerCase() == 'waiting_approval') {
      waitKind = 'approval';
    }
    final String errorSummary =
        (item['error_summary'] ?? item['errorSummary'] ?? '').toString().trim();
    entries.add(
      BotPresenceEntry(
        botId: botId,
        status: code.toLegacyStatus(),
        presenceSeq: seq,
        execDeviceId: (item['exec_device_id'] ?? '').toString().trim(),
        bootEpoch: CoreHydrationMapper.readInt(
          item['boot_epoch'] ?? item['bootEpoch'],
        ),
        presenceCode: code,
        activeTurnId: !code.isBusy || rawTurn == null || rawTurn == 0
            ? null
            : rawTurn.toString(),
        activeTurnUid: code.isBusy
            ? (item['active_turn_uid'] ?? item['turn_uid'] ?? '')
                .toString()
                .trim()
            : '',
        activeConvId: code.isBusy && activeConv > 0 ? activeConv : null,
        canStop: code.isBusy,
        leaseExpireMs: code.isBusy
            ? CoreHydrationMapper.readInt(item['lease_expire_ms'])
            : 0,
        waitKind: code == BotPresenceCode.waitingUser ? waitKind : '',
        errorSummary: code == BotPresenceCode.error ? errorSummary : '',
      ),
    );
  }
  if (entries.isNotEmpty) {
    presenceNotifier.applySnapshot(entries);
  }
}

/// Focused manual pull-to-refresh sync for the Phone Bot directory (`BF-726`):
/// refreshes projects, bots, groups, conversations/unread, and live presence
/// without firing redundant heavy RPCs (vault/usage/quota/catalog/ASR), while
/// retaining cached slices on any total or per-project partial RPC failure
/// (`safeCall == null` vs valid empty `{ok: true, items: []}`).
Future<bool> refreshBotDirectoryFromCore(Ref ref) async {
  final PortableRpcClient rpc = ref.read(primaryConnectorProvider);

  Future<Map<String, Object?>?> safeCall(
    String method,
    Map<String, Object?> params,
    int linkId,
  ) async {
    try {
      final Map<String, Object?> resp =
          await rpc.call(method, params, linkId: linkId);
      if (resp['ok'] == false) {
        return null;
      }
      return resp;
    } on Object {
      return null;
    }
  }

  final WorkspaceState prevWs = ref.read(workspaceProvider);
  bool partialFailure = false;

  final (Map<String, Object?>? projResp, Map<String, Object?>? snapResp) =
      await (
    safeCall('chat.proj.list', const <String, Object?>{}, BfRpcIds.chatProjList),
    safeCall(
      'chat.snapshot',
      const <String, Object?>{'reason': 'manual_refresh'},
      BfRpcIds.chatSnapshot,
    ),
  ).wait;

  // Total outage: keep 100% of cached workspace & presence untouched.
  if (projResp == null && snapResp == null) {
    return false;
  }

  final List<ProjectItem> nextProjects;
  if (projResp == null) {
    partialFailure = true;
    nextProjects = prevWs.projects;
  } else {
    nextProjects = CoreHydrationMapper.parseProjects(projResp);
  }

  final List<BotItem> allBots = <BotItem>[];
  final List<BotGroupItem> allGroups = <BotGroupItem>[];
  final List<ConversationItem> allConvs = <ConversationItem>[];

  for (final ProjectItem proj in nextProjects) {
    final (botsResp, convsResp, groupsResp) = await (
      safeCall(
        'chat.bot.list',
        <String, Object?>{'proj_id': proj.id},
        BfRpcIds.chatBotList,
      ),
      safeCall(
        'chat.conv.list',
        <String, Object?>{'proj_id': proj.id},
        BfRpcIds.chatConvList,
      ),
      safeCall(
        'chat.group.list',
        <String, Object?>{'proj_id': proj.id},
        BfRpcIds.chatGroupList,
      ),
    ).wait;

    if (botsResp != null) {
      allBots.addAll(
        CoreHydrationMapper.parseBots(proj.id, proj.managerBotId, botsResp),
      );
    } else {
      partialFailure = true;
      allBots.addAll(prevWs.bots.where((BotItem b) => b.projId == proj.id));
    }

    if (convsResp != null) {
      allConvs.addAll(CoreHydrationMapper.parseConversations(proj.id, convsResp));
    } else {
      partialFailure = true;
      allConvs.addAll(
        prevWs.conversations.where((ConversationItem c) => c.projId == proj.id),
      );
    }

    if (groupsResp != null) {
      allGroups.addAll(CoreHydrationMapper.parseGroups(proj.id, groupsResp));
    } else {
      partialFailure = true;
      allGroups.addAll(
        prevWs.groups.where((BotGroupItem g) => g.projId == proj.id),
      );
    }
  }

  final List<ConversationItem> dedupedConvs = dedupeConversationsById(allConvs);

  if (snapResp != null) {
    _applySnapshotPresences(
      ref.read(presenceProvider.notifier),
      ref.read(presenceProvider),
      snapResp,
    );
    ref.read(chatProvider.notifier).applySnapshot(snapResp);
    ref.read(streamTimelineProvider.notifier).applySnapshotMessages(snapResp);
  } else {
    partialFailure = true;
  }

  final bool prevProjValid = prevWs.selectedProjectId > 0 &&
      nextProjects.any((ProjectItem p) => p.id == prevWs.selectedProjectId);
  final int selectedProjId = prevProjValid
      ? prevWs.selectedProjectId
      : (nextProjects.isNotEmpty ? nextProjects.first.id : 0);

  final List<BotItem> activeProjBots = allBots
      .where((BotItem b) => b.projId == selectedProjId && !b.hidden)
      .toList();
  BotItem? selectedBot;
  if (prevWs.selectedBotId > 0) {
    selectedBot = activeProjBots.cast<BotItem?>().firstWhere(
          (BotItem? b) => b != null && b.id == prevWs.selectedBotId,
          orElse: () => null,
        );
  }
  selectedBot ??= activeProjBots.isNotEmpty
      ? activeProjBots.first
      : (allBots.isNotEmpty ? allBots.first : null);
  final int selectedBotId = selectedBot?.id ?? 0;

  final WorkspaceState hydratedWs = WorkspaceState(
    projects: nextProjects,
    groups: allGroups,
    bots: allBots,
    conversations: dedupedConvs,
    selectedProjectId: selectedProjId,
    selectedBotId: selectedBotId,
    perspective: prevWs.perspective,
  );
  final int? prevConvId = prevWs.selectedConvId;
  final bool prevConvValid = prevConvId != null &&
      prevConvId > 0 &&
      (dedupedConvs.isEmpty ||
          dedupedConvs.any(
            (ConversationItem c) => c.id == prevConvId && !c.dissolved,
          ));
  final int? selectedConvId = prevConvValid
      ? prevConvId
      : (selectedBot != null
          ? hydratedWs.resolveDirectConvId(selectedBot)
          : (dedupedConvs.isNotEmpty ? dedupedConvs.first.id : null));

  ref.read(workspaceProvider.notifier).replaceState(
        hydratedWs.copyWith(selectedConvId: selectedConvId),
      );
  return !partialFailure;
}

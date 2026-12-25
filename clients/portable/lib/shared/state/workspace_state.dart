import 'dart:convert';

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/rpc.gen.dart';
import '../proto/gen/vendors.gen.dart';
import '../proto/primary_connector.dart';
import 'workspace_conv_resolver.dart';
import 'workspace_models.dart';
import 'workspace_push_helpers.dart';
import 'workspace_session_ops.dart';
import 'workspace_state_model.dart';

export 'workspace_conv_resolver.dart';
export 'workspace_group_ops.dart';
export 'workspace_models.dart';
export 'workspace_session_ops.dart';
export 'workspace_state_model.dart';
export 'workspace_worker_ops.dart';

class WorkspaceNotifier extends StateNotifier<WorkspaceState> {
  WorkspaceNotifier(
    super.initial, {
    PortableRpcClient? rpc,
    List<VendorSpec> Function()? catalogVendorsReader,
  })  : _rpc = rpc,
        _catalogVendorsReader = catalogVendorsReader;

  static const int maxMemoryCodePoints = 4000;

  final PortableRpcClient? _rpc;
  final List<VendorSpec> Function()? _catalogVendorsReader;
  List<VendorSpec>? get _catalogVendors => _catalogVendorsReader?.call();
  int _localProjSeq = 10;
  int _localGroupSeq = 50;
  int _localBotSeq = 300;
  int _localConvSeq = 900;

  final Set<String> dirtyRetiredParents = <String>{};
  final Map<int, Future<int>> _inFlightDirectConv = <int, Future<int>>{};

  PortableRpcClient? get rpcClient => _rpc;
  int nextLocalGroupId() => ++_localGroupSeq;
  int nextLocalBotId() => ++_localBotSeq;
  int nextLocalConvId() => ++_localConvSeq;

  void replaceState(WorkspaceState next) => state = next;
  WorkspaceState get snapshotState => state;

  void selectProject(int projId) {
    final List<BotItem> nextBots = state.bots
        .where((BotItem b) => b.projId == projId && !b.hidden)
        .toList();
    final BotItem? nextBot = nextBots.isNotEmpty ? nextBots.first : null;
    final int nextBotId = nextBot?.id ?? state.selectedBotId;
    final int? strictConvId =
        nextBot != null ? state.findDirectConvIdForBot(nextBot) : null;
    final int fallbackConvId =
        nextBot != null ? state.resolveDirectConvId(nextBot) : nextBotId;
    state = state.copyWith(
      selectedProjectId: projId,
      selectedBotId: nextBotId,
      selectedConvId: strictConvId ?? (fallbackConvId > 0 ? fallbackConvId : state.selectedConvId),
    );
  }

  void selectBot(int botId) {
    final BotItem? bot = state.botById(botId) ?? state.retiredById[botId];
    final int? strictConvId =
        bot != null ? state.findDirectConvIdForBot(bot) : null;
    final int fallbackConvId =
        bot != null ? state.resolveDirectConvId(bot) : botId;
    state = state.copyWith(
      selectedBotId: botId,
      selectedConvId: strictConvId ?? (fallbackConvId > 0 ? fallbackConvId : state.selectedConvId),
    );
  }

  /// Resolves the bot's real active `dm_human` `conv_id` via cached `dmConvId` /
  /// `chat.conv.list(5906)` / idempotent `chat.conv.create(5907)` with per-bot
  /// in-flight dedup and strict list-success guard.
  Future<int> resolveOrEnsureDirectConvId(BotItem bot) =>
      resolveOrEnsureDirectConvIdForNotifier(
        this,
        bot,
        inFlight: _inFlightDirectConv,
      );

  void selectConversation(int convId) {
    final ConversationItem? conv = state.conversationById(convId);
    final int? firstBot = conv?.primaryBotId;
    state = state.copyWith(
      selectedConvId: convId,
      selectedBotId: firstBot ?? state.selectedBotId,
    );
  }

  void setPerspective(ChatPerspective perspective) {
    state = state.copyWith(perspective: perspective);
  }

  void toggleGroupCollapsed(int groupId) {
    final Set<int> next = Set<int>.from(state.collapsedGroupIds);
    if (!next.add(groupId)) {
      next.remove(groupId);
    }
    state = state.copyWith(collapsedGroupIds: next);
  }

  void updateBotExecDevice({
    required int botId,
    required String newDeviceId,
    required int newBindEpoch,
  }) {
    state = state.copyWith(
      bots: state.bots
          .map(
            (BotItem b) => b.id == botId
                ? b.copyWith(
                    execDeviceId: newDeviceId,
                    bindEpoch: newBindEpoch,
                  )
                : b,
          )
          .toList(),
    );
  }

  void toggleBotPaused(int botId) {
    state = state.copyWith(
      bots: state.bots
          .map((BotItem b) => b.id == botId ? b.copyWith(paused: !b.paused) : b)
          .toList(),
    );
  }

  void toggleBotPinned(int botId) {
    state = state.copyWith(
      bots: state.bots
          .map((BotItem b) => b.id == botId ? b.copyWith(pinned: !b.pinned) : b)
          .toList(),
    );
  }

  void updateBotModelAndPerm({
    required int botId,
    String? modelId,
    String? permMode,
    String? reasoningTier,
    String? serviceTier,
  }) {
    state = state.copyWith(
      bots: state.bots
          .map(
            (BotItem b) => b.id == botId
                ? b.copyWith(
                    modelId: modelId,
                    permMode: permMode,
                    reasoningTier: reasoningTier,
                    serviceTier: serviceTier,
                  )
                : b,
          )
          .toList(),
    );
  }

  Future<ProjectItem?> createProject({required String name}) async {
    final String trimmed = name.trim();
    if (trimmed.isEmpty) {
      return null;
    }
    int projId = ++_localProjSeq;
    int managerId = ++_localBotSeq;
    int? dmConvId;
    ProjectManagerBootstrapMeta meta = const ProjectManagerBootstrapMeta();

    if (_rpc != null) {
      final Map<String, Object?> resp = await _rpc.call(
        'chat.proj.create',
        <String, Object?>{'name': trimmed},
        linkId: BfRpcIds.chatProjCreate,
      );
      if (resp['ok'] == false || resp.containsKey('error_code')) {
        return null;
      }
      final Object? rawProjId = resp['id'] ?? resp['proj_id'];
      if (rawProjId is num && rawProjId.toInt() > 0) {
        projId = rawProjId.toInt();
      }
      final int parsedMgrId =
          (resp['manager_bot_id'] as num?)?.toInt() ?? 0;
      final int parsedDm = (resp['dm_conv_id'] as num?)?.toInt() ?? 0;
      if (parsedDm > 0) {
        dmConvId = parsedDm;
      }
      if (parsedMgrId > 0) {
        // P0-1 dedup: server atomically created Tier-1 「一级项目管理」; sync only.
        managerId = parsedMgrId;
        meta = await fetchServerManagerBootstrapMeta(
          rpc: _rpc,
          projId: projId,
          managerBotId: managerId,
          fallbackDmConvId: dmConvId,
        );
        dmConvId = meta.dmConvId ?? dmConvId;
      } else {
        // Legacy fallback ONLY when older server returns manager_bot_id == 0.
        final ({int? managerBotId, int? dmConvId}) legacy =
            await createLegacyProjectManagerFallback(
          rpc: _rpc,
          projId: projId,
          meta: meta,
        );
        if (legacy.managerBotId != null && legacy.managerBotId! > 0) {
          managerId = legacy.managerBotId!;
        }
        dmConvId = legacy.dmConvId ?? dmConvId;
      }
    }

    final int resolvedDmConvId = dmConvId ?? managerId;
    final int groupId = meta.groupId > 0 ? meta.groupId : projId * 10 + 1;
    final ProjectItem created = ProjectItem(
      id: projId,
      name: trimmed,
      managerBotId: managerId,
      stages: const <ProjectStage>[
        ProjectStage(id: 'st-1', title: '需求确认', completed: false),
        ProjectStage(id: 'st-2', title: '核心实现', completed: false),
        ProjectStage(id: 'st-3', title: '测试验收', completed: false),
      ],
    );
    final BotGroupItem group = BotGroupItem(
      id: groupId,
      projId: projId,
      name: '核心成员',
      sortOrder: 1,
    );
    final BotItem mgrBot = BotItem(
      id: managerId,
      projId: projId,
      groupId: groupId,
      name: meta.name,
      roleTitle: meta.roleTitle,
      vendorId: meta.vendorId,
      modelId: meta.modelId,
      permMode: 'default',
      execDeviceId: meta.execDeviceId,
      bindEpoch: 1,
      accentColorValue: BotItem.defaultAccentColorValue,
      isManager: true,
      dmConvId: resolvedDmConvId,
    );
    final ConversationItem directConv = ConversationItem(
      id: resolvedDmConvId,
      projId: projId,
      title: mgrBot.name,
      isGroup: false,
      kind: 'dm_human',
      memberBotIds: <int>[managerId],
    );
    state = state.copyWith(
      projects: <ProjectItem>[...state.projects, created],
      groups: <BotGroupItem>[...state.groups, group],
      bots: <BotItem>[
        ...state.bots.where((BotItem b) => b.id != managerId),
        mgrBot,
      ],
      conversations: dedupeConversationsById(<ConversationItem>[...state.conversations, directConv]),
      selectedProjectId: projId,
      selectedBotId: managerId,
      selectedConvId: resolvedDmConvId,
    );
    return created;
  }

  Future<bool> updateProject({
    required int projId,
    String? name,
    int? managerBotId,
    List<ProjectStage>? stages,
    bool? extDirector,
  }) async {
    if (managerBotId != null) {
      for (final ProjectItem p in state.projects) {
        if (p.id == projId &&
            p.managerBotId > 0 &&
            managerBotId != p.managerBotId) {
          // Tier-1 「一级项目管理」 is immutable once bound.
          return false;
        }
      }
    }
    if (_rpc != null) {
      final Map<String, Object?> resp = await _rpc.call(
        'chat.proj.update',
        <String, Object?>{
          'id': projId,
          if (name != null) 'name': name.trim(),
          if (managerBotId != null) 'manager_bot_id': managerBotId,
          if (stages != null)
            'stages_json': jsonEncode(
              stages.map((ProjectStage s) => s.toJson()).toList(),
            ),
          if (extDirector != null) 'ext_director': extDirector,
        },
        linkId: BfRpcIds.chatProjUpdate,
      );
      if (resp['ok'] == false || resp.containsKey('error_code')) {
        return false;
      }
    }
    state = state.copyWith(
      projects: state.projects
          .map(
            (ProjectItem p) => p.id == projId
                ? p.copyWith(
                    name: name?.trim().isNotEmpty == true ? name!.trim() : null,
                    managerBotId: managerBotId,
                    stages: stages,
                    extDirector: extDirector,
                  )
                : p,
          )
          .toList(),
      bots: managerBotId == null
          ? null
          : state.bots
              .map(
                (BotItem b) => b.projId == projId
                    ? b.copyWith(isManager: b.id == managerBotId)
                    : b,
              )
              .toList(),
    );
    return true;
  }

  /// Pauses or resumes a Bot scope via `task.pause(6150)` / `task.resume(6151)`.
  Future<bool> setBotPaused({
    required int botId,
    required bool paused,
  }) async {
    if (_rpc != null) {
      try {
        final Map<String, Object?> resp = await _rpc.call(
          paused ? 'task.pause' : 'task.resume',
          <String, Object?>{'scope': 'bot', 'id': botId},
          linkId: paused ? BfRpcIds.taskPause : BfRpcIds.taskResume,
        );
        if (resp['ok'] == false || resp.containsKey('error_code')) {
          return false;
        }
      } on Object {
        return false;
      }
    }
    state = state.copyWith(
      bots: state.bots
          .map((BotItem b) => b.id == botId ? b.copyWith(paused: paused) : b)
          .toList(),
    );
    return true;
  }

  /// Consumes C11 `TOPIC_PROJ` broadcast to keep project title, archive state,
  /// stages, and `ext_director` strictly synchronized across all entries.
  bool applyProjectUpdatedPush(Map<String, Object?> payload) {
    final ProjectItem? patched = patchProjectFromPushPayload(
      projects: state.projects,
      payload: payload,
    );
    if (patched == null) {
      return false;
    }
    state = state.copyWith(
      projects: state.projects
          .map((ProjectItem p) => p.id == patched.id ? patched : p)
          .toList(),
    );
    return true;
  }

  Future<bool> archiveProject({
    required int projId,
    required bool archived,
  }) async {
    if (_rpc != null) {
      final Map<String, Object?> resp = await _rpc.call(
        'chat.proj.archive',
        <String, Object?>{'id': projId, 'archived': archived},
        linkId: BfRpcIds.chatProjArchive,
      );
      if (resp['ok'] == false) {
        return false;
      }
    }
    state = state.copyWith(
      projects: state.projects
          .map(
            (ProjectItem p) =>
                p.id == projId ? p.copyWith(archived: archived) : p,
          )
          .toList(),
    );
    return true;
  }

  Future<BotItem?> createBot({
    required int projId,
    required int groupId,
    required String name,
    required String roleTitle,
    required String vendorId,
    required String modelId,
    required String permMode,
    required String execDeviceId,
    required int accentColorValue,
    required String avatarJson,
    String reasoningTier = 'medium',
    String serviceTier = 'default',
    int roleId = 0,
    int? forkFromBotId,
    bool vaultFillTerm = false,
    bool vaultFillBrowser = false,
  }) async {
    final String trimmed = name.trim();
    if (trimmed.isEmpty) {
      return null;
    }
    final NormalizedModelTierSelection normalized = ModelTierSelectionHelper.normalize(
      vendorId: vendorId, modelId: modelId, reasoningTier: reasoningTier,
      serviceTier: serviceTier, permMode: permMode, catalogVendors: _catalogVendors,
    );
    int botId = ++_localBotSeq;
    int? dmConvId;
    if (_rpc != null) {
      final Map<String, Object?> resp = await _rpc.call(
        'chat.bot.create',
        <String, Object?>{
          'proj_id': projId,
          'group_id': groupId,
          if (roleId > 0) 'role_id': roleId,
          if (forkFromBotId != null && forkFromBotId > 0)
            'fork_from_bot_id': forkFromBotId,
          'name': trimmed,
          'role_title': roleTitle.trim(),
          'vendor': normalized.vendorId,
          'model': normalized.modelId,
          if (normalized.reasoningTier.isNotEmpty) ...<String, Object?>{
            'effort': normalized.reasoningTier,
            'reasoning_tier': normalized.reasoningTier,
          },
          'service_tier': normalized.serviceTier,
          'perm_mode': normalized.permMode,
          'exec_device_id': execDeviceId,
          'avatar_json': avatarJson,
          if (vaultFillTerm) 'vault_fill_term': true,
          if (vaultFillBrowser) 'vault_fill_browser': true,
        },
        linkId: BfRpcIds.chatBotCreate,
      );
      if (resp['ok'] == false || resp.containsKey('error_code')) {
        return null;
      }
      final Object? rawBotId = resp['id'] ?? resp['bot_id'];
      if (rawBotId is int && rawBotId > 0) {
        botId = rawBotId;
      }
      final Object? rawDmConvId = resp['dm_conv_id'];
      if (rawDmConvId is int && rawDmConvId > 0) {
        dmConvId = rawDmConvId;
      }
    }
    final int resolvedDmConvId = dmConvId ?? botId;
    final BotItem created = BotItem(
      id: botId,
      projId: projId,
      groupId: groupId,
      roleId: roleId,
      name: trimmed,
      roleTitle: roleTitle.trim().isEmpty ? '专项协作成员' : roleTitle.trim(),
      vendorId: normalized.vendorId,
      modelId: normalized.modelId,
      reasoningTier: normalized.reasoningTier.isNotEmpty
          ? normalized.reasoningTier
          : 'medium',
      serviceTier: normalized.serviceTier,
      permMode: normalized.permMode,
      execDeviceId: execDeviceId,
      bindEpoch: 1,
      accentColorValue: accentColorValue,
      avatarJson: avatarJson,
      dmConvId: resolvedDmConvId,
      vaultFillTerm: vaultFillTerm,
      vaultFillBrowser: vaultFillBrowser,
    );
    final ConversationItem direct = ConversationItem(
      id: resolvedDmConvId,
      projId: projId,
      title: created.name,
      isGroup: false,
      kind: 'dm_human',
      memberBotIds: <int>[botId],
    );
    state = state.copyWith(
      bots: <BotItem>[...state.bots, created],
      conversations: dedupeConversationsById(<ConversationItem>[...state.conversations, direct]),
    );
    return created;
  }

  /// Single-source write entry (`chat.bot.update(5900)`) shared by chat composer sheet,
  /// Bot editor sheet, and context menu. Never overrides `exec_device_id` implicitly.
  Future<bool> updateBot({
    required int botId,
    String? name,
    int? roleId,
    String? roleTitle,
    String? vendorId,
    String? modelId,
    String? permMode,
    String? reasoningTier,
    String? serviceTier,
    int? accentColorValue,
    String? avatarJson,
    bool? pinned,
    bool? hidden,
    int? groupId,
    String? parentBotUid,
    bool? vaultFillTerm,
    bool? vaultFillBrowser,
  }) async {
    final BotItem? existing = state.botById(botId);
    final String effectiveVendor = vendorId ?? existing?.vendorId ?? 'agy';
    final String effectiveModel = modelId ?? existing?.modelId ?? '';
    final String effectiveTier = reasoningTier ?? existing?.reasoningTier ?? '';
    final String effectiveService =
        serviceTier ?? existing?.serviceTier ?? 'default';
    final String effectivePerm = permMode ?? existing?.permMode ?? 'default';

    final NormalizedModelTierSelection normalized = ModelTierSelectionHelper.normalize(
      vendorId: effectiveVendor, modelId: effectiveModel, reasoningTier: effectiveTier,
      serviceTier: effectiveService, permMode: effectivePerm, catalogVendors: _catalogVendors,
    );

    final bool sendVendor = vendorId != null;
    final bool sendModel = modelId != null || vendorId != null;
    final bool sendTier =
        (reasoningTier != null || vendorId != null || modelId != null) &&
            normalized.reasoningTier.isNotEmpty;
    final bool sendService = serviceTier != null || vendorId != null;
    final bool sendPerm = permMode != null || vendorId != null;

    if (_rpc != null) {
      try {
        final Map<String, Object?> resp = await _rpc.call(
          'chat.bot.update',
          <String, Object?>{
            'id': botId,
            'bot_id': botId,
            if (groupId != null) 'group_id': groupId,
            if (roleId != null) 'role_id': roleId,
            if (name != null) 'name': name.trim(),
            if (roleTitle != null) 'role_title': roleTitle.trim(),
            if (sendVendor) 'vendor': normalized.vendorId,
            if (sendModel) ...<String, Object?>{
              'model': normalized.modelId,
              'model_id': normalized.modelId,
            },
            if (sendPerm) 'perm_mode': normalized.permMode,
            if (sendTier) ...<String, Object?>{
              'effort': normalized.reasoningTier,
              'reasoning_tier': normalized.reasoningTier,
            },
            if (sendService) 'service_tier': normalized.serviceTier,
            if (avatarJson != null) 'avatar_json': avatarJson,
            if (pinned != null) 'pinned': pinned,
            if (hidden != null) 'hidden': hidden,
            if (parentBotUid != null) 'parent_bot_uid': parentBotUid.trim(),
            if (vaultFillTerm != null) 'vault_fill_term': vaultFillTerm,
            if (vaultFillBrowser != null)
              'vault_fill_browser': vaultFillBrowser,
          },
          linkId: BfRpcIds.chatBotUpdate,
        );
        if (resp['ok'] == false || resp.containsKey('error_code')) {
          return false;
        }
      } on Object {
        return false;
      }
    }
    state = state.copyWith(
      bots: state.bots
          .map(
            (BotItem b) => b.id == botId
                ? applyBotParentUidPatch(
                    b.copyWith(
                      groupId: groupId,
                      roleId: roleId,
                      name: name?.trim().isNotEmpty == true ? name!.trim() : null,
                      roleTitle: roleTitle?.trim(),
                      vendorId: sendVendor ? normalized.vendorId : null,
                      modelId: sendModel ? normalized.modelId : null,
                      permMode: sendPerm ? normalized.permMode : null,
                      reasoningTier: sendTier ? normalized.reasoningTier : null,
                      serviceTier: sendService ? normalized.serviceTier : null,
                      accentColorValue: accentColorValue,
                      avatarJson: avatarJson,
                      pinned: pinned,
                      hidden: hidden,
                      vaultFillTerm: vaultFillTerm,
                      vaultFillBrowser: vaultFillBrowser,
                    ),
                    bots: state.bots,
                    parentBotUid: parentBotUid,
                  )
                : b,
          )
          .toList(),
    );
    return true;
  }

  /// Consumes full-field `TOPIC_BOT` (`event/kind == "bot_updated"`) server broadcasts
  /// (`vendor`/`model`/`effort`/`reasoning_tier`/`service_tier`/`perm_mode`/`name`/
  /// `avatar_json`/`role_id`/`exec_device_id`/`bind_epoch`/`pinned`/`hidden`/`sort_order`).
  bool applyBotUpdatedPush(Map<String, Object?> payload) {
    final BotItem? patched = patchBotFromPushPayload(
      bots: state.bots, payload: payload, catalogVendors: _catalogVendors,
    );
    if (patched == null) return false;
    state = state.copyWith(
      bots: state.bots.map((BotItem b) => b.id == patched.id ? patched : b).toList(),
    );
    return true;
  }
}

import 'dart:collection';

import '../proto/gen/vendors.gen.dart';
import 'model_tier_aggregator.dart';

/// Chat viewing perspective aligned with Desktop (`dialog` / `bot` / `session`).
enum ChatPerspective {
  dialog('dialog', '会话视角'),
  bot('bot', 'Bot 视角'),
  session('session', 'Session 视角');

  const ChatPerspective(this.wireValue, this.label);
  final String wireValue;
  final String label;
}

/// A single project milestone stage synced from primary SQLite `chat_proj.stages_json`.
/// Supports both legacy boolean `{completed}` and Desktop numeric `{done, total, status}` rows.
class ProjectStage {
  const ProjectStage({
    required this.id,
    required this.title,
    required this.completed,
    this.done,
    this.total,
    this.status = '',
    this.nextStep = '',
  });

  final String id;
  final String title;
  final bool completed;
  final int? done;
  final int? total;
  final String status;
  final String nextStep;

  bool get isCompleted {
    if (completed) {
      return true;
    }
    if (status.trim().toLowerCase() == 'done') {
      return true;
    }
    if (total != null && total! > 0 && done != null && done! >= total!) {
      return true;
    }
    return false;
  }

  int get effectiveTotal => (total != null && total! >= 0) ? total! : 1;

  int get effectiveDone {
    final int tot = effectiveTotal;
    if (done != null) {
      return done!.clamp(0, tot);
    }
    return isCompleted ? tot : 0;
  }

  static int? _parseOptInt(Object? raw) {
    if (raw is int) return raw;
    if (raw is num) return raw.round();
    if (raw is String && raw.trim().isNotEmpty) {
      return int.tryParse(raw.trim());
    }
    return null;
  }

  factory ProjectStage.fromWireMap(Map<Object?, Object?> raw, int index) {
    final String rawName = (raw['name'] ?? '').toString().trim();
    final String rawTitle = (raw['title'] ?? '').toString().trim();
    final String title = rawTitle.isNotEmpty
        ? rawTitle
        : (rawName.isNotEmpty ? rawName : '阶段 ${index + 1}');
    final int? parsedDone = raw['done'] is bool ? null : _parseOptInt(raw['done']);
    final int? parsedTotal = _parseOptInt(raw['total']);
    final String rawStatus = (raw['status'] ?? '').toString().trim().toLowerCase();
    final bool doneBool = raw['completed'] == true ||
        raw['done'] == true ||
        rawStatus == 'done' ||
        (parsedTotal != null &&
            parsedTotal > 0 &&
            parsedDone != null &&
            parsedDone >= parsedTotal);
    final String effectiveStatus = rawStatus.isNotEmpty
        ? rawStatus
        : (doneBool
            ? 'done'
            : ((parsedDone != null && parsedDone > 0) ? 'doing' : 'todo'));
    final String nextStep =
        (raw['next_step'] ?? raw['nextStep'] ?? raw['next'] ?? '').toString().trim();
    final String rawId = (raw['id'] ?? '').toString().trim();
    return ProjectStage(
      id: rawId.isNotEmpty ? rawId : 'stage_$index',
      title: title,
      completed: doneBool,
      done: parsedDone != null ? (parsedDone < 0 ? 0 : parsedDone) : null,
      total: parsedTotal != null ? (parsedTotal < 0 ? 0 : parsedTotal) : null,
      status: effectiveStatus,
      nextStep: nextStep,
    );
  }

  ProjectStage copyWith({
    String? title,
    bool? completed,
    int? done,
    int? total,
    String? status,
    String? nextStep,
  }) {
    final bool nextCompleted = completed ?? this.completed;
    final int? nextTotal = total ?? this.total;
    final int? nextDone = done ??
        (completed != null && nextTotal != null
            ? (completed ? nextTotal : 0)
            : this.done);
    final String nextStatus = status ??
        (completed != null ? (completed ? 'done' : 'todo') : this.status);
    return ProjectStage(
      id: id,
      title: title ?? this.title,
      completed: nextCompleted,
      done: nextDone,
      total: nextTotal,
      status: nextStatus,
      nextStep: nextStep ?? this.nextStep,
    );
  }

  Map<String, Object?> toJson() => <String, Object?>{
        'id': id,
        'title': title,
        'name': title,
        'completed': isCompleted,
        'status': isCompleted ? 'done' : (effectiveDone > 0 ? 'doing' : 'todo'),
        if (done != null || total != null) ...<String, Object?>{
          'done': effectiveDone,
          'total': effectiveTotal,
        },
        if (nextStep.isNotEmpty) 'next_step': nextStep,
      };
}

/// Project entity mirrored from primary device `chat.snapshot`.
class ProjectItem {
  const ProjectItem({
    required this.id,
    required this.name,
    required this.managerBotId,
    required this.stages,
    this.projUid = '',
    this.archived = false,
    this.extDirector = false,
  });

  final int id;
  final String name;
  final int managerBotId;
  final List<ProjectStage> stages;
  final String projUid;
  final bool archived;

  /// External director toggle persisted on primary `chat_proj.ext_director`.
  final bool extDirector;

  /// Single-source project progress aligned 1:1 with Desktop `HomeProjectCard.svelte`:
  /// sums numeric stage `{done, total}` (or boolean `completed`/`status == 'done'`) first;
  /// falls back to formal project task completion when no stage denominator exists.
  ({int done, int total, int percent, bool fromStages}) computeProgress({
    int doneTasks = 0,
    int totalTasks = 0,
  }) {
    int stageTotal = 0;
    int stageDone = 0;
    for (final ProjectStage s in stages) {
      final int tot = s.effectiveTotal;
      if (tot > 0) {
        stageTotal += tot;
        stageDone += s.effectiveDone.clamp(0, tot);
      }
    }
    if (stageTotal > 0) {
      final int pct = ((stageDone / stageTotal) * 100).round().clamp(0, 100);
      return (done: stageDone, total: stageTotal, percent: pct, fromStages: true);
    }
    if (totalTasks > 0) {
      final int clampedDone = doneTasks.clamp(0, totalTasks);
      final int pct = ((clampedDone / totalTasks) * 100).round().clamp(0, 100);
      return (
        done: clampedDone,
        total: totalTasks,
        percent: pct,
        fromStages: false,
      );
    }
    return (done: 0, total: 0, percent: 0, fromStages: false);
  }

  ProjectItem copyWith({
    String? name,
    int? managerBotId,
    List<ProjectStage>? stages,
    String? projUid,
    bool? archived,
    bool? extDirector,
  }) {
    return ProjectItem(
      id: id,
      name: name ?? this.name,
      managerBotId: managerBotId ?? this.managerBotId,
      stages: stages ?? this.stages,
      projUid: projUid ?? this.projUid,
      archived: archived ?? this.archived,
      extDirector: extDirector ?? this.extDirector,
    );
  }
}

/// Bot group entity mirrored from primary device.
class BotGroupItem {
  const BotGroupItem({
    required this.id,
    required this.projId,
    required this.name,
    required this.sortOrder,
  });

  final int id;
  final int projId;
  final String name;
  final int sortOrder;
}

/// Cross-project & peer Bot member metadata returned by `chat.conv.list(5906)`.
class ConvMemberInfo {
  const ConvMemberInfo({
    required this.botId,
    required this.name,
    this.roleName = '',
    this.projId = 0,
    this.projName = '',
    this.crossProject = false,
  });

  final int botId;
  final String name;
  final String roleName;
  final int projId;
  final String projName;
  final bool crossProject;
}

/// Direct or named group conversation synced from primary `chat_conv`.
class ConversationItem {
  const ConversationItem({
    required this.id,
    required this.projId,
    required this.title,
    required this.isGroup,
    required this.memberBotIds,
    this.convUid = '',
    this.kind = '',
    this.dissolved = false,
    this.lastSnippet = '',
    this.crossProject = false,
    this.lastSeq = 0,
    this.lastMsgMs = 0,
    this.members = const <ConvMemberInfo>[],
  });

  final int id;
  final int projId;
  final String title;
  final bool isGroup;
  final List<int> memberBotIds;
  final String convUid;
  final String kind;
  final bool dissolved;
  final String lastSnippet;
  final bool crossProject;
  final int lastSeq;
  final int lastMsgMs;
  final List<ConvMemberInfo> members;

  bool get isHumanDirect =>
      !isGroup &&
      kind.trim().toLowerCase() != 'dm_bot' &&
      memberBotIds.length <= 1 &&
      !dissolved;

  int? get primaryBotId => memberBotIds.isEmpty ? null : memberBotIds.first;

  ConversationItem copyWith({
    String? title,
    List<int>? memberBotIds,
    String? convUid,
    String? kind,
    bool? dissolved,
    String? lastSnippet,
    bool? crossProject,
    int? lastSeq,
    int? lastMsgMs,
    List<ConvMemberInfo>? members,
  }) {
    return ConversationItem(
      id: id,
      projId: projId,
      title: title ?? this.title,
      isGroup: isGroup,
      memberBotIds: memberBotIds ?? this.memberBotIds,
      convUid: convUid ?? this.convUid,
      kind: kind ?? this.kind,
      dissolved: dissolved ?? this.dissolved,
      lastSnippet: lastSnippet ?? this.lastSnippet,
      crossProject: crossProject ?? this.crossProject,
      lastSeq: lastSeq ?? this.lastSeq,
      lastMsgMs: lastMsgMs ?? this.lastMsgMs,
      members: members ?? this.members,
    );
  }
}

/// Deduplicates conversations by `conv.id` while preserving insertion order and
/// merging richer cross-project metadata (`members`, `memberBotIds`, `lastSeq`, `lastMsgMs`).
List<ConversationItem> dedupeConversationsById(
  Iterable<ConversationItem> convs,
) {
  final LinkedHashMap<int, ConversationItem> byId =
      LinkedHashMap<int, ConversationItem>();
  for (final ConversationItem next in convs) {
    if (next.id <= 0) {
      continue;
    }
    final ConversationItem? prev = byId[next.id];
    if (prev == null) {
      byId[next.id] = next;
      continue;
    }
    final List<int> mergedMemberIds = <int>[
      ...prev.memberBotIds,
      for (final int mid in next.memberBotIds)
        if (!prev.memberBotIds.contains(mid)) mid,
    ];
    final LinkedHashMap<int, ConvMemberInfo> membersByBot =
        LinkedHashMap<int, ConvMemberInfo>();
    for (final ConvMemberInfo m in prev.members) {
      membersByBot[m.botId] = m;
    }
    for (final ConvMemberInfo m in next.members) {
      final ConvMemberInfo? existing = membersByBot[m.botId];
      if (existing == null) {
        membersByBot[m.botId] = m;
      } else {
        membersByBot[m.botId] = ConvMemberInfo(
          botId: m.botId,
          name: m.name.isNotEmpty ? m.name : existing.name,
          roleName: m.roleName.isNotEmpty ? m.roleName : existing.roleName,
          projId: m.projId > 0 ? m.projId : existing.projId,
          projName: m.projName.isNotEmpty ? m.projName : existing.projName,
          crossProject: existing.crossProject || m.crossProject,
        );
      }
    }
    byId[next.id] = prev.copyWith(
      title: next.title.trim().isNotEmpty ? next.title : prev.title,
      memberBotIds: mergedMemberIds,
      convUid: next.convUid.isNotEmpty ? next.convUid : prev.convUid,
      kind: next.kind.isNotEmpty ? next.kind : prev.kind,
      dissolved: next.dissolved,
      lastSnippet:
          next.lastSnippet.isNotEmpty ? next.lastSnippet : prev.lastSnippet,
      crossProject: prev.crossProject || next.crossProject,
      lastSeq: next.lastSeq > prev.lastSeq ? next.lastSeq : prev.lastSeq,
      lastMsgMs:
          next.lastMsgMs > prev.lastMsgMs ? next.lastMsgMs : prev.lastMsgMs,
      members: membersByBot.values.toList(),
    );
  }
  return byId.values.toList();
}

/// Bot entity mirrored from primary device (`chat_bot` + `chat_bot_device_binding`).
class BotItem {
  /// Canonical default plush body color (`#4D8DFF`) matching P2 backend/desktop default.
  static const int defaultAccentColorValue = 0xFF4D8DFF;

  /// Organization role constants aligned with Slice 0 `chat_bot.org_role` schema.
  static const String orgRoleWorker = 'worker';
  static const String orgRoleForeman = 'foreman';

  static String normalizeOrgRole(Object? raw) {
    final String s = (raw ?? '').toString().trim().toLowerCase();
    return s == orgRoleForeman ? orgRoleForeman : orgRoleWorker;
  }

  /// Parses additive `BF-715` `vault_fill_mask` / `vault_fill_term` / `vault_fill_browser`
  /// fail-closed (default `false` when omitted).
  static ({bool term, bool browser}) parseVaultFillFlags(
    Map<Object?, Object?> row, {
    bool fallbackTerm = false,
    bool fallbackBrowser = false,
  }) {
    bool? readOptBool(List<String> keys) {
      for (final String k in keys) {
        if (!row.containsKey(k)) continue;
        final Object? v = row[k];
        if (v is bool) return v;
        if (v is num) return v.toInt() != 0;
        if (v is String) {
          final String low = v.trim().toLowerCase();
          if (low == 'true' || low == '1') return true;
          if (low == 'false' || low == '0') return false;
        }
      }
      return null;
    }

    int? mask;
    final Object? rawMask = row['vault_fill_mask'] ?? row['vaultFillMask'];
    if (rawMask is int) {
      mask = rawMask;
    } else if (rawMask is num) {
      mask = rawMask.toInt();
    } else if (rawMask is String) {
      mask = int.tryParse(rawMask.trim());
    }

    final bool? termExplicit =
        readOptBool(const <String>['vault_fill_term', 'vaultFillTerm']);
    final bool? browserExplicit =
        readOptBool(const <String>['vault_fill_browser', 'vaultFillBrowser']);
    final bool term = termExplicit ??
        (mask != null ? (mask & 1) != 0 : fallbackTerm);
    final bool browser = browserExplicit ??
        (mask != null ? (mask & 2) != 0 : fallbackBrowser);
    return (term: term, browser: browser);
  }

  const BotItem({
    required this.id,
    required this.projId,
    required this.groupId,
    required this.name,
    required this.roleTitle,
    required this.vendorId,
    required this.modelId,
    required this.permMode,
    required this.execDeviceId,
    required this.bindEpoch,
    this.accentColorValue = defaultAccentColorValue,
    this.roleId = 0,
    this.sortOrder = 0,
    this.avatarJson = '',
    this.reasoningTier = 'medium',
    this.serviceTier = 'default',
    this.isManager = false,
    this.orgRole = orgRoleWorker,
    this.pinned = false,
    this.hidden = false,
    this.paused = false,
    this.handoffSummaryEnabled = true,
    this.handoffSummary = '',
    this.memorySummary = '',
    this.extraDirs = const <String>[],
    this.botUid = '',
    this.parentBotId,
    this.parentBotUid = '',
    this.ephemeral = false,
    this.retiredMs = 0,
    this.dmConvId,
    this.vaultFillTerm = false,
    this.vaultFillBrowser = false,
  });

  final int id;
  final int projId;
  final int groupId;
  final int roleId;
  final int sortOrder;
  final String name;
  final String roleTitle;
  final String vendorId;
  final String modelId;
  final String permMode;
  final String execDeviceId;
  final int bindEpoch;
  final int accentColorValue;
  final String avatarJson;
  final String reasoningTier;
  final String serviceTier;
  final bool isManager;
  final String orgRole;
  final bool pinned;
  final bool hidden;
  final bool paused;
  final bool handoffSummaryEnabled;
  final String handoffSummary;
  final String memorySummary;
  final List<String> extraDirs;
  final String botUid;
  final int? parentBotId;
  final String parentBotUid;
  final bool ephemeral;
  final int retiredMs;
  final int? dmConvId;
  final bool vaultFillTerm;
  final bool vaultFillBrowser;

  int get vaultFillMask => (vaultFillTerm ? 1 : 0) | (vaultFillBrowser ? 2 : 0);

  bool get isTemp => ephemeral;

  /// Tier-1 project director identity anchored strictly to `proj.managerBotId`.
  bool isProjectDirector(ProjectItem proj) => id == proj.managerBotId;

  /// Tier-2 Foreman: permanent non-director Bot with `orgRole == 'foreman'`.
  bool get isForeman => !isManager && !isTemp && orgRole == orgRoleForeman;

  bool get isRetiredWorker => ephemeral && retiredMs > 0;

  /// Looks up canonical vendor capability contract from generated `bfVendors`.
  VendorSpec get vendorSpec => ModelTierSelectionHelper.vendorSpecFor(vendorId);

  BotItem copyWith({
    int? projId,
    int? groupId,
    int? roleId,
    int? sortOrder,
    String? name,
    String? roleTitle,
    String? vendorId,
    String? modelId,
    String? permMode,
    String? execDeviceId,
    int? bindEpoch,
    int? accentColorValue,
    String? avatarJson,
    String? reasoningTier,
    String? serviceTier,
    bool? isManager,
    String? orgRole,
    bool? pinned,
    bool? hidden,
    bool? paused,
    bool? handoffSummaryEnabled,
    String? handoffSummary,
    String? memorySummary,
    List<String>? extraDirs,
    String? botUid,
    int? parentBotId,
    bool clearParentBotId = false,
    String? parentBotUid,
    bool? ephemeral,
    int? retiredMs,
    int? dmConvId,
    bool? vaultFillTerm,
    bool? vaultFillBrowser,
  }) {
    return BotItem(
      id: id,
      projId: projId ?? this.projId,
      groupId: groupId ?? this.groupId,
      roleId: roleId ?? this.roleId,
      sortOrder: sortOrder ?? this.sortOrder,
      name: name ?? this.name,
      roleTitle: roleTitle ?? this.roleTitle,
      vendorId: vendorId ?? this.vendorId,
      modelId: modelId ?? this.modelId,
      permMode: permMode ?? this.permMode,
      execDeviceId: execDeviceId ?? this.execDeviceId,
      bindEpoch: bindEpoch ?? this.bindEpoch,
      accentColorValue: accentColorValue ?? this.accentColorValue,
      avatarJson: avatarJson ?? this.avatarJson,
      reasoningTier: reasoningTier ?? this.reasoningTier,
      serviceTier: serviceTier ?? this.serviceTier,
      isManager: isManager ?? this.isManager,
      orgRole: orgRole != null ? normalizeOrgRole(orgRole) : this.orgRole,
      pinned: pinned ?? this.pinned,
      hidden: hidden ?? this.hidden,
      paused: paused ?? this.paused,
      handoffSummaryEnabled:
          handoffSummaryEnabled ?? this.handoffSummaryEnabled,
      handoffSummary: handoffSummary ?? this.handoffSummary,
      memorySummary: memorySummary ?? this.memorySummary,
      extraDirs: extraDirs ?? this.extraDirs,
      botUid: botUid ?? this.botUid,
      parentBotId: clearParentBotId ? null : (parentBotId ?? this.parentBotId),
      parentBotUid: parentBotUid ?? this.parentBotUid,
      ephemeral: ephemeral ?? this.ephemeral,
      retiredMs: retiredMs ?? this.retiredMs,
      dmConvId: dmConvId ?? this.dmConvId,
      vaultFillTerm: vaultFillTerm ?? this.vaultFillTerm,
      vaultFillBrowser: vaultFillBrowser ?? this.vaultFillBrowser,
    );
  }
}

/// Normalized model + reasoning tier + service tier + permission selection shared across
/// chat composer (`ComposerModelPopover`) and Bot editor (`PlushEditorSheet`).
class NormalizedModelTierSelection {
  const NormalizedModelTierSelection({
    required this.vendorId,
    required this.modelId,
    required this.reasoningTier,
    required this.serviceTier,
    required this.permMode,
  });

  final String vendorId;
  final String modelId;
  final String reasoningTier;
  final String serviceTier;
  final String permMode;
}

/// Pure single-source model & reasoning-tier normalization helpers aligned with Desktop
/// `composer-selection.ts` and `vendors.gen.dart` (including `agy.xhigh`).
abstract final class ModelTierSelectionHelper {
  static VendorSpec vendorSpecFor(
    String vendorId, {
    List<VendorSpec>? catalogVendors,
  }) {
    final String low = normalizeCatalogVendorId(vendorId);
    final List<VendorSpec> pool =
        (catalogVendors != null && catalogVendors.isNotEmpty)
            ? catalogVendors
            : bfVendors;
    for (final VendorSpec spec in pool) {
      if (spec.id.toLowerCase() == low) {
        return spec;
      }
    }
    return pool.first;
  }

  /// Resolves valid `(vendorId, modelId, reasoningTier, serviceTier, permMode)` tuple.
  /// Preserves exact concrete live model IDs (e.g. `gemini-4-neon-high`) while
  /// syncing [reasoningTier] to any embedded tier suffix (1:1 Desktop parity).
  static NormalizedModelTierSelection normalize({
    required String vendorId,
    required String modelId,
    required String reasoningTier,
    required String serviceTier,
    required String permMode,
    VendorSpec? vendorSpec,
    List<VendorSpec>? catalogVendors,
  }) {
    final VendorSpec vendor =
        vendorSpec ?? vendorSpecFor(vendorId, catalogVendors: catalogVendors);
    final String trimmedModel = modelId.trim();
    final String resolvedModel =
        trimmedModel.isNotEmpty ? trimmedModel : vendor.defaultModel;

    final ExtractedModelBaseTier extracted =
        extractModelBaseAndTier(vendor.id, resolvedModel);
    final String candidateTier =
        (extracted.hasEmbeddedTier && extracted.tier.isNotEmpty
                ? extracted.tier
                : reasoningTier)
            .trim()
            .toLowerCase();
    final String resolvedTier;
    if (extracted.hasEmbeddedTier && extracted.tier.isNotEmpty) {
      resolvedTier = candidateTier;
    } else if (vendor.reasoningTiers.isEmpty) {
      resolvedTier = '';
    } else {
      resolvedTier = vendor.reasoningTiers.contains(candidateTier)
          ? candidateTier
          : vendor.defaultTier;
    }

    final String candidateService = serviceTier.trim().toLowerCase();
    final String resolvedService = vendor.supportsFast &&
            vendor.serviceTiers.isNotEmpty
        ? (vendor.serviceTiers.contains(candidateService)
            ? candidateService
            : vendor.serviceTiers.first)
        : 'default';

    final String trimmedPerm = permMode.trim();
    final String normalizedPerm =
        trimmedPerm == 'accept-edits' ? 'acceptEdits' : trimmedPerm;
    final String resolvedPerm =
        vendor.permModes.any((VendorPermMode p) => p.id == normalizedPerm)
            ? normalizedPerm
            : vendor.defaultPermMode;

    return NormalizedModelTierSelection(
      vendorId: vendor.id,
      modelId: resolvedModel,
      reasoningTier: resolvedTier,
      serviceTier: resolvedService,
      permMode: resolvedPerm,
    );
  }

  static String tierLabel(String tier) => switch (tier.trim().toLowerCase()) {
        'low' => '低 (low)',
        'medium' => '中 (medium)',
        'high' => '高 (high)',
        'xhigh' => '超高 (xhigh)',
        'max' => '极高 (max)',
        _ => tier,
      };

  static String tierShortLabel(String tier) => switch (tier.trim().toLowerCase()) {
        'low' => '低',
        'medium' => '中',
        'high' => '高',
        'xhigh' => '超高',
        'max' => '极高',
        _ => tier.trim(),
      };
}

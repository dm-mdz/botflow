import 'dart:convert';

import '../proto/gen/vendors.gen.dart';
import 'workspace_models.dart';

const Set<String> _structuralProjEvents = <String>{
  'created',
  'deleted',
  'archived',
  'restored',
  'copied',
  'workspace_updated',
  'ui_pref_updated',
};

/// Pure reducer patching a [ProjectItem] from C11 `TOPIC_PROJ` push payloads
/// (including `name`, `archived`, `stages_json`, and `ext_director`).
/// Returns `null` for structural project events or bare zero-metadata payloads
/// so `primary_push_bridge.dart` falls through to authoritative `chat.snapshot`.
ProjectItem? patchProjectFromPushPayload({
  required List<ProjectItem> projects,
  required Map<String, Object?> payload,
}) {
  final Object? nested = payload['project'];
  final Map<Object?, Object?> raw =
      nested is Map<Object?, Object?> ? nested : payload;
  final String ev = ((payload['event'] ??
              payload['action'] ??
              payload['kind'] ??
              raw['event'] ??
              raw['action'] ??
              raw['kind']) as String? ??
          '')
      .trim();
  if (_structuralProjEvents.contains(ev)) {
    return null;
  }
  final int projId =
      (raw['proj_id'] as num?)?.toInt() ?? (raw['id'] as num?)?.toInt() ?? 0;
  if (projId <= 0) {
    return null;
  }
  ProjectItem? existing;
  for (final ProjectItem p in projects) {
    if (p.id == projId) {
      existing = p;
      break;
    }
  }
  if (existing == null) {
    return null;
  }

  final String? name =
      raw['name'] is String && (raw['name']! as String).trim().isNotEmpty
          ? (raw['name']! as String).trim()
          : null;
  final bool? archived = raw['archived'] is bool ? raw['archived']! as bool : null;
  final bool? extDir = raw['ext_director'] is bool
      ? raw['ext_director']! as bool
      : (raw['external_director'] is bool
          ? raw['external_director']! as bool
          : null);

  List<ProjectStage>? parsedStages;
  final Object? rawStages = raw['stages'] ?? raw['stages_json'];
  List<Object?>? stageList;
  if (rawStages is List<Object?>) {
    stageList = rawStages;
  } else if (rawStages is String && rawStages.trim().isNotEmpty) {
    try {
      final Object? decoded = jsonDecode(rawStages);
      if (decoded is List<Object?>) {
        stageList = decoded;
      }
    } on Object {
      stageList = null;
    }
  }
  if (stageList != null) {
    final List<ProjectStage> list = <ProjectStage>[];
    for (int i = 0; i < stageList.length; i += 1) {
      final Object? s = stageList[i];
      if (s is Map<Object?, Object?>) {
        list.add(ProjectStage.fromWireMap(s, i));
      }
    }
    parsedStages = list;
  }

  final int? pushedManagerBotId = (raw['manager_bot_id'] as num?)?.toInt();
  final int? validManagerBotId =
      (pushedManagerBotId != null && pushedManagerBotId > 0)
          ? pushedManagerBotId
          : null;
  final bool hasMetadata = name != null ||
      archived != null ||
      extDir != null ||
      parsedStages != null ||
      validManagerBotId != null;
  if (!hasMetadata) {
    return null;
  }

  return existing.copyWith(
    name: name,
    managerBotId: validManagerBotId,
    archived: archived,
    stages: parsedStages,
    extDirector: extDir,
  );
}

/// Pure reducer patching a [BotItem] from full-field C11 `TOPIC_BOT` (`bot_updated`)
/// broadcasts (`vendor`/`model`/`effort`/`reasoning_tier`/`service_tier`/`perm_mode`/
/// `name`/`avatar_json`/`role_id`/`exec_device_id`/`bind_epoch`/`pinned`/`hidden`).
BotItem? patchBotFromPushPayload({
  required List<BotItem> bots,
  required Map<String, Object?> payload,
  List<VendorSpec>? catalogVendors,
}) {
  final Object? nested = payload['bot'];
  final Map<Object?, Object?> raw =
      nested is Map<Object?, Object?> ? nested : payload;
  final int botId =
      (raw['bot_id'] as num?)?.toInt() ?? (raw['id'] as num?)?.toInt() ?? 0;
  if (botId <= 0) {
    return null;
  }
  BotItem? existing;
  for (final BotItem b in bots) {
    if (b.id == botId) {
      existing = b;
      break;
    }
  }
  if (existing == null) {
    return null;
  }

  String? readNonEmptyStr(List<String> keys) {
    for (final String k in keys) {
      final Object? v = raw[k];
      if (v is String && v.trim().isNotEmpty) {
        return v.trim();
      }
    }
    return null;
  }

  final String? pushedVendor = readNonEmptyStr(<String>['vendor', 'vendor_id']);
  final String? pushedModel = readNonEmptyStr(<String>['model', 'model_id']);
  final String? pushedTier =
      readNonEmptyStr(<String>['reasoning_tier', 'effort']);
  final String? pushedService = readNonEmptyStr(<String>['service_tier']);
  final String? pushedPerm = readNonEmptyStr(<String>['perm_mode']);
  final String? pushedName = readNonEmptyStr(<String>['name']);
  final String? pushedRoleTitle = readNonEmptyStr(<String>['role_title']);
  final String? pushedOrgRole = readNonEmptyStr(<String>['org_role', 'orgRole']);
  final String? pushedExecDev = readNonEmptyStr(<String>['exec_device_id']);
  final String? pushedAvatar =
      raw['avatar_json'] is String ? raw['avatar_json']! as String : null;

  final int? pushedProjId = (raw['proj_id'] as num?)?.toInt();
  final bool hasGroupIdKey =
      raw.containsKey('group_id') || raw.containsKey('groupId');
  final int? pushedGroupId = (raw['group_id'] as num?)?.toInt() ??
      (raw['groupId'] as num?)?.toInt();
  final int? resolvedGroupId = hasGroupIdKey
      ? ((pushedGroupId != null && pushedGroupId > 0) ? pushedGroupId : 0)
      : null;
  final int? pushedRoleId = (raw['role_id'] as num?)?.toInt();
  final int? pushedSortOrder = (raw['sort_order'] as num?)?.toInt();
  final int? pushedBindEpoch = (raw['bind_epoch'] as num?)?.toInt();
  final bool? pushedPinned =
      raw['pinned'] is bool ? raw['pinned']! as bool : null;
  final bool? pushedHidden =
      raw['hidden'] is bool ? raw['hidden']! as bool : null;
  final bool? pushedHandoffEnabled = raw['handoff_summary'] is bool
      ? raw['handoff_summary']! as bool
      : null;
  final String? pushedBotUid = readNonEmptyStr(<String>['bot_uid', 'botUid']);
  final Object? rawParentUid = raw.containsKey('parent_bot_uid')
      ? raw['parent_bot_uid']
      : (raw.containsKey('parentBotUid') ? raw['parentBotUid'] : null);
  final bool hasParentUidKey =
      raw.containsKey('parent_bot_uid') || raw.containsKey('parentBotUid');
  final String? pushedParentBotUid = hasParentUidKey
      ? (rawParentUid is String ? rawParentUid.trim() : '')
      : null;
  final bool hasParentIdKey =
      raw.containsKey('parent_bot_id') || raw.containsKey('parentBotId');
  final int? pushedParentBotId =
      (raw['parent_bot_id'] as num?)?.toInt() ??
          (raw['parentBotId'] as num?)?.toInt();
  final bool clearParentId = (hasParentIdKey &&
          (pushedParentBotId == null || pushedParentBotId <= 0)) ||
      (pushedParentBotUid != null &&
          pushedParentBotUid.isEmpty &&
          (pushedParentBotId == null || pushedParentBotId <= 0));
  final bool? pushedEphemeral = raw['ephemeral'] is bool
      ? raw['ephemeral']! as bool
      : (raw['ephemeral'] is num ? (raw['ephemeral']! as num).toInt() == 1 : null);
  final int? pushedRetiredMs = (raw['retired_ms'] as num?)?.toInt() ??
      (raw['retiredMs'] as num?)?.toInt();
  final int? pushedDmConvId = (raw['dm_conv_id'] as num?)?.toInt() ??
      (raw['dmConvId'] as num?)?.toInt();

  final NormalizedModelTierSelection normalized =
      ModelTierSelectionHelper.normalize(
    vendorId: pushedVendor ?? existing.vendorId,
    modelId: pushedModel ?? existing.modelId,
    reasoningTier: pushedTier ?? existing.reasoningTier,
    serviceTier: pushedService ?? existing.serviceTier,
    permMode: pushedPerm ?? existing.permMode,
    catalogVendors: catalogVendors,
  );

  final bool nextEphemeral = pushedEphemeral ?? existing.ephemeral;
  final String? resolvedOrgRole = pushedOrgRole == null
      ? null
      : ((existing.isManager || nextEphemeral)
          ? BotItem.orgRoleWorker
          : BotItem.normalizeOrgRole(pushedOrgRole));

  final bool hasVaultFillFields = raw.containsKey('vault_fill_mask') ||
      raw.containsKey('vaultFillMask') ||
      raw.containsKey('vault_fill_term') ||
      raw.containsKey('vaultFillTerm') ||
      raw.containsKey('vault_fill_browser') ||
      raw.containsKey('vaultFillBrowser');
  final ({bool term, bool browser}) vaultFill = hasVaultFillFields
      ? BotItem.parseVaultFillFlags(
          raw,
          fallbackTerm: existing.vaultFillTerm,
          fallbackBrowser: existing.vaultFillBrowser,
        )
      : (term: existing.vaultFillTerm, browser: existing.vaultFillBrowser);

  return existing.copyWith(
    projId: (pushedProjId != null && pushedProjId > 0) ? pushedProjId : null,
    groupId: resolvedGroupId,
    roleId: (pushedRoleId != null && pushedRoleId >= 0) ? pushedRoleId : null,
    sortOrder: pushedSortOrder,
    name: pushedName,
    roleTitle: pushedRoleTitle,
    orgRole: resolvedOrgRole,
    vendorId: normalized.vendorId,
    modelId: normalized.modelId,
    reasoningTier: normalized.reasoningTier.isNotEmpty
        ? normalized.reasoningTier
        : existing.reasoningTier,
    serviceTier: normalized.serviceTier,
    permMode: normalized.permMode,
    avatarJson: pushedAvatar,
    execDeviceId: pushedExecDev,
    bindEpoch: (pushedBindEpoch != null && pushedBindEpoch > 0)
        ? pushedBindEpoch
        : null,
    pinned: pushedPinned,
    hidden: pushedHidden,
    handoffSummaryEnabled: pushedHandoffEnabled,
    botUid: pushedBotUid,
    parentBotId: (pushedParentBotId != null && pushedParentBotId > 0)
        ? pushedParentBotId
        : null,
    clearParentBotId: clearParentId,
    parentBotUid: pushedParentBotUid,
    ephemeral: pushedEphemeral,
    retiredMs: pushedRetiredMs,
    dmConvId: (pushedDmConvId != null && pushedDmConvId > 0)
        ? pushedDmConvId
        : null,
    vaultFillTerm: hasVaultFillFields ? vaultFill.term : null,
    vaultFillBrowser: hasVaultFillFields ? vaultFill.browser : null,
  );
}

/// Applies a local `parentBotUid` update to [bot], resolving matching `parentBotId`
/// within the same project (or clearing both when [parentBotUid] is empty).
BotItem applyBotParentUidPatch(
  BotItem bot, {
  required List<BotItem> bots,
  String? parentBotUid,
}) {
  if (parentBotUid == null) {
    return bot;
  }
  final String trimmed = parentBotUid.trim();
  if (trimmed.isEmpty) {
    return bot.copyWith(parentBotUid: '', clearParentBotId: true);
  }
  int? matchedParentId;
  for (final BotItem candidate in bots) {
    if (candidate.projId == bot.projId &&
        candidate.botUid.trim() == trimmed) {
      matchedParentId = candidate.id;
      break;
    }
  }
  return bot.copyWith(
    parentBotUid: trimmed,
    parentBotId: matchedParentId,
    clearParentBotId: matchedParentId == null,
  );
}

/// Builds or merges a [BotItem] from `BF-613` worker RPC/push payloads
/// (`chat.bot.worker.spawn`/`retire`/`wake`/`retired.list`, `bot_retired`, `bot_woken`).
BotItem? buildBotFromWorkerPayload({
  required Map<String, Object?> payload,
  BotItem? existing,
  BotItem? fallbackParent,
  required bool retired,
  int? nowMs,
}) {
  final Object? nested = payload['bot'];
  final Map<Object?, Object?> raw =
      nested is Map<Object?, Object?> ? nested : payload;
  int readIntField(List<String> keys, {int fallback = 0}) {
    for (final String k in keys) {
      final Object? v = raw[k] ?? payload[k];
      if (v is int) return v;
      if (v is num) return v.toInt();
      if (v is String) {
        final int? p = int.tryParse(v.trim());
        if (p != null) return p;
      }
    }
    return fallback;
  }

  String readStrField(List<String> keys, {String fallback = ''}) {
    for (final String k in keys) {
      final Object? v = raw[k] ?? payload[k];
      if (v is String && v.trim().isNotEmpty) {
        return v.trim();
      }
    }
    return fallback;
  }

  final int botId = readIntField(<String>['bot_id', 'botId', 'id'],
      fallback: existing?.id ?? 0);
  if (botId <= 0) {
    return null;
  }
  final int parsedRetiredMs =
      readIntField(<String>['retired_ms', 'retiredMs'], fallback: 0);
  final int resolvedRetiredMs = retired
      ? (parsedRetiredMs > 0
          ? parsedRetiredMs
          : (nowMs ?? DateTime.now().millisecondsSinceEpoch))
      : 0;
  final int parsedParentId = readIntField(
    <String>['parent_bot_id', 'parentBotId'],
    fallback: existing?.parentBotId ?? fallbackParent?.id ?? 0,
  );
  final String resolvedParentUid = readStrField(
    <String>['parent_bot_uid', 'parentBotUid'],
    fallback: existing?.parentBotUid.isNotEmpty == true
        ? existing!.parentBotUid
        : (fallbackParent?.botUid ?? ''),
  );
  final String resolvedBotUid = readStrField(
    <String>['bot_uid', 'botUid'],
    fallback: existing?.botUid ?? '',
  );

  if (existing != null) {
    final BotItem patched = patchBotFromPushPayload(
          bots: <BotItem>[existing],
          payload: payload,
        ) ??
        existing;
    return patched.copyWith(
      botUid: resolvedBotUid.isNotEmpty ? resolvedBotUid : patched.botUid,
      parentBotId: parsedParentId > 0 ? parsedParentId : patched.parentBotId,
      parentBotUid: resolvedParentUid.isNotEmpty
          ? resolvedParentUid
          : patched.parentBotUid,
      ephemeral: true,
      hidden: retired,
      retiredMs: resolvedRetiredMs,
    );
  }

  final int projId = readIntField(
    <String>['proj_id', 'projId'],
    fallback: fallbackParent?.projId ?? 0,
  );
  final String vendor = readStrField(
    <String>['vendor', 'vendor_id'],
    fallback: fallbackParent?.vendorId ?? 'agy',
  );
  final String model = readStrField(
    <String>['model', 'model_id'],
    fallback: fallbackParent?.modelId ?? '',
  );
  final String name = readStrField(
    <String>['name', 'label'],
    fallback: '临时分身 #$botId',
  );
  final String roleTitle = readStrField(
    <String>['role_title', 'roleTitle'],
    fallback: fallbackParent?.roleTitle ?? '弹性临时工',
  );
  final String permMode = readStrField(
    <String>['perm_mode', 'permMode'],
    fallback: fallbackParent?.permMode ?? 'default',
  );
  final String execDev = readStrField(
    <String>['exec_device_id', 'execDeviceId'],
    fallback: fallbackParent?.execDeviceId ?? '',
  );
  final String avatarJson = (raw['avatar_json'] is String)
      ? raw['avatar_json']! as String
      : (fallbackParent?.avatarJson ?? '');
  final String reasoningTier = readStrField(
    <String>['effort', 'reasoning_tier'],
    fallback: fallbackParent?.reasoningTier ?? 'medium',
  );
  final String serviceTier = readStrField(
    <String>['service_tier'],
    fallback: fallbackParent?.serviceTier ?? 'default',
  );
  final int groupId = readIntField(
    <String>['group_id', 'groupId'],
    fallback: fallbackParent?.groupId ?? 0,
  );
  final int roleId = readIntField(
    <String>['role_id', 'roleId'],
    fallback: fallbackParent?.roleId ?? 0,
  );
  final int bindEpoch = readIntField(
    <String>['bind_epoch', 'bindEpoch'],
    fallback: 1,
  );
  final int parsedDmConvId = readIntField(
    <String>['dm_conv_id', 'dmConvId'],
    fallback: 0,
  );

  return BotItem(
    id: botId,
    projId: projId,
    groupId: groupId,
    roleId: roleId,
    name: name,
    roleTitle: roleTitle,
    vendorId: vendor.isEmpty ? 'agy' : vendor,
    modelId: model,
    permMode: permMode,
    execDeviceId: execDev,
    bindEpoch: bindEpoch > 0 ? bindEpoch : 1,
    accentColorValue:
        fallbackParent?.accentColorValue ?? BotItem.defaultAccentColorValue,
    avatarJson: avatarJson,
    reasoningTier: reasoningTier,
    serviceTier: serviceTier,
    hidden: retired,
    botUid: resolvedBotUid,
    parentBotId: parsedParentId > 0 ? parsedParentId : null,
    parentBotUid: resolvedParentUid,
    ephemeral: true,
    retiredMs: resolvedRetiredMs,
    dmConvId: parsedDmConvId > 0 ? parsedDmConvId : null,
  );
}

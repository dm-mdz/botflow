import 'dart:convert';

import '../proto/gen/wire.gen.dart';
import 'account_state.dart';
import 'cluster_state.dart';
import 'files_state.dart';
import 'todos_tasks_state.dart';
import 'workspace_state.dart';

/// Pure conversion helpers translating live C11 `botflow-core` JSON RPC payloads
/// into portable Riverpod domain models.
abstract final class CoreHydrationMapper {
  static int readInt(Object? raw, {int fallback = 0}) {
    if (raw is int) {
      return raw;
    }
    if (raw is num) {
      return raw.toInt();
    }
    if (raw is String) {
      return int.tryParse(raw.trim()) ?? fallback;
    }
    return fallback;
  }

  static double readDouble(Object? raw, {double fallback = 0.0}) {
    if (raw is num) {
      return raw.toDouble();
    }
    if (raw is String) {
      return double.tryParse(raw.trim()) ?? fallback;
    }
    return fallback;
  }

  static List<Map<String, Object?>> readMapList(Object? raw) {
    if (raw is! List<Object?>) {
      return const <Map<String, Object?>>[];
    }
    final List<Map<String, Object?>> out = <Map<String, Object?>>[];
    for (final Object? entry in raw) {
      if (entry is Map<Object?, Object?>) {
        final Map<String, Object?> m = <String, Object?>{};
        entry.forEach((Object? k, Object? v) {
          if (k != null) {
            m[k.toString()] = v;
          }
        });
        out.add(m);
      }
    }
    return out;
  }

  static List<ProjectItem> parseProjects(Map<String, Object?> resp) {
    final List<Map<String, Object?>> items =
        readMapList(resp['items'] ?? resp['projects']);
    final List<ProjectItem> out = <ProjectItem>[];
    for (final Map<String, Object?> row in items) {
      final int id = readInt(row['id']);
      if (id <= 0) {
        continue;
      }
      final List<ProjectStage> stages = _parseStages(row['stages'] ?? row['stages_json']);
      out.add(
        ProjectItem(
          id: id,
          name: (row['name'] ?? '未命名项目').toString(),
          managerBotId: readInt(row['manager_bot_id']),
          projUid: (row['proj_uid'] ?? row['projUid'] ?? '').toString().trim(),
          archived: row['archived'] == true,
          extDirector: row['ext_director'] == true,
          stages: stages,
        ),
      );
    }
    return out;
  }

  static List<ProjectStage> _parseStages(Object? raw) {
    Object? source = raw;
    if (source is String && source.trim().isNotEmpty) {
      try {
        source = jsonDecode(source);
      } on Object {
        source = null;
      }
    }
    final List<Map<String, Object?>> list = readMapList(source);
    final List<ProjectStage> out = <ProjectStage>[];
    for (int i = 0; i < list.length; i += 1) {
      out.add(ProjectStage.fromWireMap(list[i], i));
    }
    return out;
  }

  static List<BotGroupItem> parseGroups(
    int projId,
    Map<String, Object?> resp,
  ) {
    final List<Map<String, Object?>> items = readMapList(resp['items']);
    final List<BotGroupItem> out = <BotGroupItem>[];
    for (int i = 0; i < items.length; i += 1) {
      final Map<String, Object?> row = items[i];
      final int id = readInt(row['id']);
      if (id <= 0) {
        continue;
      }
      out.add(
        BotGroupItem(
          id: id,
          projId: readInt(row['proj_id'], fallback: projId),
          name: (row['name'] ?? '默认分组').toString(),
          sortOrder: readInt(row['sort_order'], fallback: i + 1),
        ),
      );
    }
    return out;
  }

  static List<BotItem> parseBots(
    int projId,
    int managerBotId,
    Map<String, Object?> resp,
  ) {
    final List<Map<String, Object?>> items =
        readMapList(resp['items'] ?? resp['bots']);
    final List<BotItem> out = <BotItem>[];
    for (final Map<String, Object?> row in items) {
      final int id = readInt(row['id'] ?? row['bot_id']);
      if (id <= 0) {
        continue;
      }
      final String vendor = (row['vendor'] ?? 'agy').toString();
      final String avatarJson = (row['avatar_json'] ?? '').toString();
      final int parsedParentId = readInt(row['parent_bot_id']);
      final int parsedDmConvId = readInt(row['dm_conv_id'] ?? row['dmConvId']);
      final bool isMgr = id == managerBotId;
      final bool isEph =
          row['ephemeral'] == true || readInt(row['ephemeral']) == 1;
      final String parsedOrgRole = (isMgr || isEph)
          ? BotItem.orgRoleWorker
          : BotItem.normalizeOrgRole(row['org_role'] ?? row['orgRole']);
      final ({bool term, bool browser}) vaultFill =
          BotItem.parseVaultFillFlags(row);
      out.add(
        BotItem(
          id: id,
          projId: readInt(row['proj_id'], fallback: projId),
          groupId: readInt(row['group_id']),
          roleId: readInt(row['role_id']),
          name: (row['name'] ?? 'Bot #$id').toString(),
          roleTitle: (row['role_title'] ??
                  (isMgr
                      ? '一级项目管理'
                      : (parsedOrgRole == BotItem.orgRoleForeman
                          ? '二级管理'
                          : '协作成员')))
              .toString(),
          vendorId: vendor.isEmpty ? 'agy' : vendor,
          modelId: (row['model'] ?? row['model_id'] ?? '').toString(),
          permMode: (row['perm_mode'] ?? 'default').toString(),
          execDeviceId: (row['exec_device_id'] ?? '').toString(),
          bindEpoch: readInt(row['bind_epoch'], fallback: 1),
          accentColorValue: _accentFromAvatar(avatarJson, vendor),
          avatarJson: avatarJson,
          reasoningTier: (row['effort'] ?? row['reasoning_tier'] ?? '').toString(),
          serviceTier: (row['service_tier'] ?? 'default').toString(),
          isManager: isMgr,
          orgRole: parsedOrgRole,
          pinned: row['pinned'] == true,
          hidden: row['hidden'] == true,
          sortOrder: readInt(row['sort_order']),
          botUid: (row['bot_uid'] ?? '').toString().trim(),
          parentBotId: parsedParentId > 0 ? parsedParentId : null,
          parentBotUid: (row['parent_bot_uid'] ?? '').toString().trim(),
          ephemeral: isEph,
          retiredMs: readInt(row['retired_ms']),
          dmConvId: parsedDmConvId > 0 ? parsedDmConvId : null,
          vaultFillTerm: vaultFill.term,
          vaultFillBrowser: vaultFill.browser,
        ),
      );
    }
    return out;
  }

  static int _accentFromAvatar(String avatarJson, String vendor) {
    if (avatarJson.trim().startsWith('{')) {
      try {
        final Object? decoded = jsonDecode(avatarJson);
        if (decoded is Map<Object?, Object?>) {
          Map<Object?, Object?> spec = decoded;
          for (final String key
              in const <String>['plush', 'plush_look', 'plushLook', 'look']) {
            final Object? nested = decoded[key];
            if (nested is Map<Object?, Object?>) {
              spec = nested;
              break;
            }
          }
          final String hex = (spec['color'] ?? '').toString().trim();
          if (hex.startsWith('#') && hex.length == 7) {
            final int? rgb = int.tryParse(hex.substring(1), radix: 16);
            if (rgb != null) {
              return 0xFF000000 | rgb;
            }
          }
        }
      } on Object {
        // Fall through to canonical default color.
      }
    }
    return BotItem.defaultAccentColorValue;
  }

  static List<ConversationItem> parseConversations(
    int projId,
    Map<String, Object?> resp,
  ) {
    final List<Map<String, Object?>> items = readMapList(resp['items']);
    final List<ConversationItem> out = <ConversationItem>[];
    for (final Map<String, Object?> row in items) {
      final int id = readInt(row['id']);
      if (id <= 0) {
        continue;
      }
      final int convProjId = readInt(row['proj_id'], fallback: projId);
      final String kind = (row['kind'] ?? 'dm').toString().toLowerCase();
      final bool isGroup = kind.contains('group');
      final List<int> memberIds = <int>[];
      final Object? rawMembers = row['member_bot_ids'] ?? row['bots'];
      if (rawMembers is List<Object?>) {
        for (final Object? m in rawMembers) {
          final int mid = readInt(m);
          if (mid > 0 && !memberIds.contains(mid)) {
            memberIds.add(mid);
          }
        }
      }
      final List<ConvMemberInfo> memberInfos = <ConvMemberInfo>[];
      final List<Map<String, Object?>> rawMemberObjs =
          readMapList(row['members']);
      bool inferredCrossProject =
          row['cross_project'] == true || row['crossProject'] == true;
      for (final Map<String, Object?> mRow in rawMemberObjs) {
        final int mid = readInt(mRow['bot_id'] ?? mRow['botId'] ?? mRow['id']);
        if (mid <= 0) {
          continue;
        }
        if (!memberIds.contains(mid)) {
          memberIds.add(mid);
        }
        final int mProjId = readInt(mRow['proj_id'] ?? mRow['projId']);
        final bool mCross = mRow['cross_project'] == true ||
            mRow['crossProject'] == true ||
            (mProjId > 0 && convProjId > 0 && mProjId != convProjId);
        if (mCross) {
          inferredCrossProject = true;
        }
        memberInfos.add(
          ConvMemberInfo(
            botId: mid,
            name: (mRow['name'] ?? mRow['bot_name'] ?? '').toString().trim(),
            roleName: (mRow['role_name'] ?? mRow['roleName'] ?? '')
                .toString()
                .trim(),
            projId: mProjId,
            projName: (mRow['proj_name'] ?? mRow['projName'] ?? '')
                .toString()
                .trim(),
            crossProject: mCross,
          ),
        );
      }
      out.add(
        ConversationItem(
          id: id,
          projId: convProjId,
          title: (row['title'] ?? '会话 #$id').toString(),
          isGroup: isGroup,
          convUid: (row['conv_uid'] ?? row['convUid'] ?? '').toString().trim(),
          kind: kind,
          memberBotIds: memberIds,
          dissolved: row['dissolved'] == true,
          crossProject: inferredCrossProject,
          lastSeq: readInt(row['last_seq'] ?? row['lastSeq']),
          lastMsgMs: readInt(row['last_msg_ms'] ?? row['lastMsgMs']),
          members: memberInfos,
        ),
      );
    }
    return out;
  }

  static List<ClusterNode> parseClusterNodes(
    Map<String, Object?> resp, {
    required String primaryDeviceId,
  }) {
    final List<Map<String, Object?>> rows =
        readMapList(resp['nodes'] ?? resp['items']);
    final List<ClusterNode> out = <ClusterNode>[];
    for (final Map<String, Object?> row in rows) {
      final String devId = (row['device_id'] ?? '').toString().trim();
      if (devId.isEmpty) {
        continue;
      }
      final String rawForm =
          (row['device_form_factor'] ?? 'desktop').toString().toLowerCase();
      final DeviceFormFactor form = switch (rawForm) {
        'phone' => DeviceFormFactor.phone,
        'tablet' => DeviceFormFactor.tablet,
        _ => DeviceFormFactor.desktop,
      };
      final Map<String, HarnessCapEntry> caps =
          _parseHarnesses(row['harnesses_json']);
      final bool? rawCanRunBot = row['can_run_bot'] is bool
          ? row['can_run_bot']! as bool
          : (row['can_run_bot'] is num ? (row['can_run_bot']! as num) != 0 : null);
      final bool? rawVendorReady = row['vendor_ready'] is bool
          ? row['vendor_ready']! as bool
          : (row['vendor_ready'] is num ? (row['vendor_ready']! as num) != 0 : null);
      out.add(
        ClusterNode(
          deviceId: devId,
          displayName: (row['name'] ?? devId).toString(),
          osLabel: (row['os'] ?? 'Desktop').toString(),
          nodeTier: readInt(row['role_tier'], fallback: 20),
          formFactor: form,
          online: row['online'] == true,
          rttMs: readInt(row['rtt_ms']),
          isPrimary: row['is_primary'] == true || devId == primaryDeviceId,
          headless: row['headless'] == true,
          allowDesktopTakeover: row['allow_desktop_takeover'] != false,
          addrLan: (row['addr_lan'] ?? row['addrLan'] ?? '').toString().trim(),
          botCap: (row['bot_cap'] ?? row['botCap'] ?? '').toString().trim(),
          canRunBot: rawCanRunBot,
          vendorReady: rawVendorReady,
          harnessCaps: caps,
        ),
      );
    }
    return out;
  }

  static Map<String, HarnessCapEntry> _parseHarnesses(Object? raw) {
    final Map<String, HarnessCapEntry> out = <String, HarnessCapEntry>{};
    Object? parsed = raw;
    if (parsed is String && parsed.trim().isNotEmpty) {
      try {
        parsed = jsonDecode(parsed);
      } on Object {
        parsed = null;
      }
    }
    if (parsed is List<Object?>) {
      for (final Object? entry in parsed) {
        if (entry is String && entry.trim().isNotEmpty) {
          out[entry.trim()] = const HarnessCapEntry(enabled: true);
        } else if (entry is Map<Object?, Object?>) {
          final String id =
              (entry['vendor'] ?? entry['id'] ?? '').toString().trim();
          if (id.isNotEmpty) {
            out[id] = HarnessCapEntry(
              enabled: entry['enabled'] != false,
              version: (entry['version'] ?? '').toString(),
            );
          }
        }
      }
    } else if (parsed is Map<Object?, Object?>) {
      parsed.forEach((Object? k, Object? v) {
        if (k == null) {
          return;
        }
        final String key = k.toString();
        if (v is bool) {
          out[key] = HarnessCapEntry(enabled: v);
        } else if (v is Map<Object?, Object?>) {
          out[key] = HarnessCapEntry(
            enabled: v['enabled'] != false,
            version: (v['version'] ?? '').toString(),
          );
        }
      });
    }
    return out;
  }

  static List<ApprovalTodoItem> parseTodos(
    Map<String, Object?> resp, {
    required Map<int, String> botNamesById,
  }) {
    final List<Map<String, Object?>> rows = readMapList(resp['items']);
    final List<ApprovalTodoItem> out = <ApprovalTodoItem>[];
    for (final Map<String, Object?> row in rows) {
      final String status = (row['status'] ?? 'pending').toString().toLowerCase();
      if (status != 'pending' && status.isNotEmpty) {
        continue;
      }
      final String todoId = (row['todo_id'] ?? row['id'] ?? '').toString();
      if (todoId.isEmpty) {
        continue;
      }
      final int botId = readInt(row['bot_id']);
      final String detailJson = (row['detail_json'] ?? '').toString();
      String detail = detailJson;
      bool highRisk = false;
      String? targetDev;
      if (detailJson.trim().startsWith('{')) {
        try {
          final Object? d = jsonDecode(detailJson);
          if (d is Map<Object?, Object?>) {
            detail = (d['summary'] ?? d['command'] ?? d['detail'] ?? detailJson)
                .toString();
            highRisk = d['high_risk'] == true || d['is_high_risk'] == true;
            final Object? td = d['target_device_id'] ?? d['device_id'];
            if (td != null && td.toString().isNotEmpty) {
              targetDev = td.toString();
            }
          }
        } on Object {
          // Keep raw text.
        }
      }
      out.add(
        ApprovalTodoItem(
          todoId: todoId,
          projId: readInt(row['proj_id']),
          convId: readInt(row['conv_id']),
          botName: botNamesById[botId] ?? (botId > 0 ? 'Bot #$botId' : '系统'),
          kind: (row['kind'] ?? 'tool_exec').toString(),
          title: (row['title'] ?? '待确认操作').toString(),
          detail: detail,
          createdAtLabel: _formatRelativeMs(readInt(row['created_ms'])),
          isHighRisk: highRisk,
          targetDeviceId: targetDev,
        ),
      );
    }
    return out;
  }

  static List<VaultMetadataItem> parseVaultItems(Map<String, Object?> resp) {
    final List<Map<String, Object?>> rows = readMapList(resp['items']);
    final List<VaultMetadataItem> out = <VaultMetadataItem>[];
    for (final Map<String, Object?> row in rows) {
      final String id = (row['ref_id'] ?? row['id'] ?? '').toString();
      if (id.isEmpty) {
        continue;
      }
      final String label = (row['note']?.toString().trim().isNotEmpty == true)
          ? row['note'].toString().trim()
          : ((row['username']?.toString().trim().isNotEmpty == true)
              ? row['username'].toString().trim()
              : id);
      out.add(
        VaultMetadataItem(
          id: id,
          label: label,
          scope: (row['scope'] ?? '全局').toString(),
          updatedAtLabel: _formatRelativeMs(readInt(row['updated_ms'])),
        ),
      );
    }
    return out;
  }

  static List<PortableScheduleItem> parseSchedules(
    Map<String, Object?> resp, {
    required Map<int, String> botNamesById,
  }) {
    final List<Map<String, Object?>> rows = readMapList(resp['items']);
    final List<PortableScheduleItem> out = <PortableScheduleItem>[];
    for (final Map<String, Object?> row in rows) {
      final int id = readInt(row['id']);
      if (id <= 0) {
        continue;
      }
      final int botId = readInt(row['bot_id']);
      out.add(
        PortableScheduleItem(
          id: id,
          projId: readInt(row['proj_id']),
          botId: botId,
          name: (row['prompt'] ?? row['name'] ?? '定时任务 #$id').toString(),
          cronExpr: (row['expr'] ?? '').toString(),
          botName: botNamesById[botId] ?? (botId > 0 ? 'Bot #$botId' : '助手'),
          enabled: row['enabled'] != false,
        ),
      );
    }
    return out;
  }

  static List<QuotaBucketItem> parseQuotaBuckets(
    Map<String, Object?> resp, {
    DateTime? now,
  }) {
    final bool valid = resp['valid'] == true;
    final String status = (resp['status'] ?? '').toString().toLowerCase();
    final String vendorId = (resp['vendor'] ?? '').toString().trim();
    if (vendorId.isEmpty || (!valid && status == 'missing')) {
      return const <QuotaBucketItem>[];
    }
    final List<Map<String, Object?>> rawBuckets = readMapList(resp['buckets']);
    final List<QuotaBucketItem> out = <QuotaBucketItem>[];
    final String vendorLabel = switch (vendorId.toLowerCase()) {
      'claude' => 'Claude Code',
      'gemini' => 'Gemini CLI',
      'codex' => 'OpenAI Codex',
      'agy' => 'Antigravity',
      _ => vendorId,
    };
    if (rawBuckets.isNotEmpty) {
      for (final Map<String, Object?> b in rawBuckets) {
        final double remRatio =
            readDouble(b['remaining_ratio'], fallback: 1.0).clamp(0.0, 1.0);
        final double usedRatio = (1.0 - remRatio).clamp(0.0, 1.0);
        final String win = (b['window'] ?? '5h').toString();
        final String groupLabel = normalizeQuotaGroupLabel(
          (b['group'] ?? b['bucket'] ?? '').toString(),
        );
        final int resetMs = readInt(b['reset_ms']);
        out.add(
          QuotaBucketItem(
            vendorId: vendorId,
            vendorLabel: vendorLabel,
            windowLabel: win,
            usedRatio: usedRatio,
            remainingLabel: remRatio >= 0.995
                ? '满额'
                : '剩余 ${(remRatio * 100).round()}%',
            resetLabel: formatResetLabel(
              window: win,
              resetMs: resetMs,
              remainingRatio: remRatio,
              now: now,
            ),
            groupLabel: groupLabel,
          ),
        );
      }
      if (out.length > 1) {
        final List<QuotaPoolGroup> sortedPools = groupQuotaBucketsByPool(out);
        if (sortedPools.length > 1) {
          out
            ..clear()
            ..addAll(sortedPools.expand((QuotaPoolGroup p) => p.buckets));
        }
      }
    } else if (valid) {
      final double remRatio =
          readDouble(resp['remaining_ratio'], fallback: 1.0).clamp(0.0, 1.0);
      out.add(
        QuotaBucketItem(
          vendorId: vendorId,
          vendorLabel: vendorLabel,
          windowLabel: '5h',
          usedRatio: (1.0 - remRatio).clamp(0.0, 1.0),
          remainingLabel: remRatio >= 0.995
              ? '满额'
              : '剩余 ${(remRatio * 100).round()}%',
          resetLabel: formatResetLabel(
            window: '5h',
            resetMs: readInt(resp['reset_ms']),
            remainingRatio: remRatio,
            now: now,
          ),
        ),
      );
    }
    return out;
  }

  /// Formats quota reset label (`BF-741` parity with Desktop):
  /// - `resetMs <= 0`: `'满额'` ONLY when `remainingRatio >= 0.995`, else `'按周期刷新'`
  /// - stale (`diff <= 0`, checked BEFORE `>= 24h` / `7d`): `'满额'` if full else `'即将重置'`
  /// - `>= 24h`: relative `'X天Y小时后重置'` (or `'X天后重置'` when `Y == 0`)
  /// - `< 24h`: countdown `'H:MM 后重置'`
  static String formatResetLabel({
    required String window,
    required int resetMs,
    double remainingRatio = 1.0,
    DateTime? now,
  }) {
    final bool isFull = remainingRatio >= 0.995;
    if (resetMs <= 0) {
      return isFull ? '满额' : '按周期刷新';
    }
    final DateTime cur = now ?? DateTime.now();
    final DateTime target = DateTime.fromMillisecondsSinceEpoch(resetMs);
    final Duration diff = target.difference(cur);
    if (diff.inSeconds <= 0) {
      return isFull ? '满额' : '即将重置';
    }
    final int totalHours = diff.inHours;
    if (totalHours >= 24) {
      final int days = totalHours ~/ 24;
      final int remHours = totalHours % 24;
      if (remHours == 0) {
        return '$days天后重置';
      }
      return '$days天$remHours小时后重置';
    }
    final int mins = diff.inMinutes % 60;
    return '$totalHours:${mins.toString().padLeft(2, '0')} 后重置';
  }

  static List<UsageBucketSummary> parseUsageBuckets(Map<String, Object?> resp) {
    return parseUsageRangeResponse(resp, range: '1d')?.buckets ??
        const <UsageBucketSummary>[];
  }

  static String _basenameOf(String rawPath) {
    final String normalized = rawPath.replaceAll('\\', '/').trim();
    if (normalized.isEmpty) {
      return 'file';
    }
    final int slash = normalized.lastIndexOf('/');
    final String base =
        slash >= 0 ? normalized.substring(slash + 1) : normalized;
    return base.isEmpty ? normalized : base;
  }

  static List<LibraryAttachment> parseAttachments(Map<String, Object?> resp) {
    final List<Map<String, Object?>> rows = readMapList(resp['items']);
    final List<LibraryAttachment> out = <LibraryAttachment>[];
    for (final Map<String, Object?> row in rows) {
      final String id = (row['id'] ?? row['attachment_id'] ?? '').toString();
      if (id.isEmpty) {
        continue;
      }
      final String rawPath = (row['file_path'] ?? '').toString().trim();
      final String rawName = (row['name'] ?? '').toString().trim();
      final String displayName =
          rawName.isNotEmpty ? rawName : _basenameOf(rawPath);
      out.add(
        LibraryAttachment(
          id: id,
          projId: readInt(row['proj_id']),
          botId: readInt(row['bot_id']) > 0 ? readInt(row['bot_id']) : null,
          fileName: displayName,
          filePath: rawPath,
          mimeType: (row['mime_type'] ?? 'application/octet-stream').toString(),
          sizeBytes: readInt(row['size_bytes']),
          sha256Hex: (row['sha256'] ?? '').toString(),
          createdAtLabel: _formatRelativeMs(readInt(row['created_ms'])),
        ),
      );
    }
    return out;
  }

  static String _formatRelativeMs(int tsMs) {
    if (tsMs <= 0) {
      return '刚刚';
    }
    final int diffMin =
        DateTime.now().difference(DateTime.fromMillisecondsSinceEpoch(tsMs)).inMinutes;
    if (diffMin <= 1) {
      return '刚刚';
    }
    if (diffMin < 60) {
      return '$diffMin 分钟前';
    }
    final int diffHours = diffMin ~/ 60;
    if (diffHours < 24) {
      return '$diffHours 小时前';
    }
    return '${diffHours ~/ 24} 天前';
  }
}

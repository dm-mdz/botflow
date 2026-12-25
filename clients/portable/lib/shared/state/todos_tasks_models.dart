import 'dart:convert';

Map<String, Object?> _decodeJsonObject(Object? raw) {
  if (raw is Map<Object?, Object?>) {
    return raw.map((Object? k, Object? v) => MapEntry<String, Object?>(k.toString(), v));
  }
  if (raw is String && raw.trim().startsWith('{')) {
    try {
      final Object? decoded = jsonDecode(raw);
      if (decoded is Map<Object?, Object?>) {
        return decoded.map((Object? k, Object? v) => MapEntry<String, Object?>(k.toString(), v));
      }
    } on Object {
      // Ignore malformed JSON payloads and keep safe empty map.
    }
  }
  return const <String, Object?>{};
}

int _parseWireInt(Object? raw) {
  if (raw is int) return raw;
  if (raw is num) return raw.toInt();
  if (raw is String) return int.tryParse(raw.trim()) ?? 0;
  return 0;
}

/// Security approval / takeover / inquiry todo item from M4 `sec.todo.list`.
class ApprovalTodoItem {
  const ApprovalTodoItem({
    required this.todoId,
    required this.projId,
    required this.convId,
    required this.botName,
    required this.kind,
    required this.title,
    required this.detail,
    required this.createdAtLabel,
    this.isHighRisk = false,
    this.allowAlwaysDisabled = false,
    this.dangerSummary = '',
    this.targetDeviceId,
    this.optionsJson = '',
    this.payload = const <String, Object?>{},
  });

  /// Parses an M4 `sec.todo.list` / `sec_gate_pending` wire row, enforcing `BF-562`
  /// (`dangerous` / `allow_always_disabled` / `admin_op:` -> `isHighRisk=true`, `allowAlwaysGrant=false`)
  /// and extracting `BF-499` declarative checklist payloads when present.
  factory ApprovalTodoItem.fromWireMap(
    Map<String, Object?> row, {
    Map<int, String> botNamesById = const <int, String>{},
    String createdAtLabel = '刚刚',
  }) {
    final String todoId = (row['todo_id'] ?? row['id'] ?? '').toString();
    final int botId = _parseWireInt(row['bot_id']);
    final String scopePattern = (row['scope_pattern'] ?? '').toString().trim();
    final String rawOptionsJson = (row['options_json'] ?? '').toString();
    final String rawDetailJson = (row['detail_json'] ?? '').toString();
    final Map<String, Object?> opts = _decodeJsonObject(row['options'] ?? rawOptionsJson);
    final Map<String, Object?> detailMap = _decodeJsonObject(rawDetailJson);

    final bool dangerous = row['dangerous'] == true ||
        row['high_risk'] == true ||
        row['is_high_risk'] == true ||
        opts['dangerous'] == true ||
        opts['danger_level']?.toString().toLowerCase() == 'high' ||
        detailMap['dangerous'] == true ||
        detailMap['high_risk'] == true ||
        detailMap['is_high_risk'] == true ||
        scopePattern.startsWith('admin_op:');
    final bool alwaysDisabled = row['allow_always_disabled'] == true ||
        opts['allow_always_disabled'] == true ||
        detailMap['allow_always_disabled'] == true ||
        dangerous;
    final bool highRisk = dangerous || alwaysDisabled;

    final String summary = (opts['summary'] ??
            detailMap['summary'] ??
            detailMap['context'] ??
            opts['reason'] ??
            detailMap['command'] ??
            detailMap['detail'] ??
            '')
        .toString()
        .trim();
    final String detail = summary.isNotEmpty
        ? summary
        : (rawDetailJson.trim().startsWith('{') ? '' : rawDetailJson);
    final Object? td = opts['target_device_id'] ??
        detailMap['target_device_id'] ??
        detailMap['device_id'] ??
        row['target_device_id'];
    final String? targetDev =
        (td != null && td.toString().trim().isNotEmpty) ? td.toString().trim() : null;

    Map<String, Object?> basePayload = _decodeJsonObject(row['payload'] ?? row['payload_json']);
    if (basePayload.isEmpty) {
      basePayload = _decodeJsonObject(opts['payload'] ?? opts['payload_json']);
    }
    if (basePayload.isEmpty && opts.containsKey('items')) {
      basePayload = opts;
    } else if (basePayload.isEmpty && detailMap.containsKey('items')) {
      basePayload = detailMap;
    }

    final Map<String, Object?> payload = <String, Object?>{...basePayload};
    final Object? decisionUid =
        payload['decision_uid'] ?? row['decision_uid'] ?? detailMap['decision_uid'] ?? opts['decision_uid'];
    if (decisionUid != null && decisionUid.toString().trim().isNotEmpty) {
      payload['decision_uid'] = decisionUid.toString().trim();
    }
    final Object? decisionId =
        payload['decision_id'] ?? row['decision_id'] ?? detailMap['decision_id'] ?? opts['decision_id'];
    if (decisionId != null && decisionId.toString().trim().isNotEmpty) {
      payload['decision_id'] = decisionId;
    }
    Object? rawOptions = payload['options'] ?? detailMap['options'] ?? opts['options'] ?? row['options'];
    if (rawOptions == null && rawOptionsJson.trim().startsWith('[')) {
      try {
        final Object? decodedOpts = jsonDecode(rawOptionsJson.trim());
        if (decodedOpts is List<Object?>) {
          rawOptions = decodedOpts;
        }
      } on Object {
        // Ignore malformed JSON option arrays.
      }
    }
    if (rawOptions != null) {
      payload['options'] = rawOptions;
    }
    final Object? rawChoices =
        payload['choices'] ?? detailMap['choices'] ?? opts['choices'] ?? row['choices'];
    if (rawChoices != null) {
      payload['choices'] = rawChoices;
    }

    return ApprovalTodoItem(
      todoId: todoId,
      projId: _parseWireInt(row['proj_id']),
      convId: _parseWireInt(row['conv_id']),
      botName: botNamesById[botId] ??
          (row['bot_name']?.toString().trim().isNotEmpty == true
              ? row['bot_name'].toString().trim()
              : (botId > 0 ? 'Bot #$botId' : '系统')),
      kind: (row['kind'] ?? 'tool_exec').toString(),
      title: (row['title'] ?? '待确认操作').toString(),
      detail: detail,
      createdAtLabel: createdAtLabel,
      isHighRisk: highRisk,
      allowAlwaysDisabled: alwaysDisabled,
      dangerSummary: highRisk ? summary : '',
      targetDeviceId: targetDev,
      optionsJson: rawOptionsJson,
      payload: payload,
    );
  }

  final String todoId;
  final int projId;
  final int convId;
  final String botName;

  /// `tool_exec` | `takeover` | `secure_store` | `decision` | `review_checklist` | `mcp_tool`
  final String kind;
  final String title;
  final String detail;
  final String createdAtLabel;
  final bool isHighRisk;
  final bool allowAlwaysDisabled;
  final String dangerSummary;
  final String? targetDeviceId;
  final String optionsJson;
  final Map<String, Object?> payload;

  bool get isSecureStore {
    final String k = kind.trim().toLowerCase();
    return k == 'secure_store' || k == 'secure_input' || k == 'vault_input';
  }
  bool get isRiskLocked => isHighRisk || allowAlwaysDisabled;
  bool get allowDirectApprove => !isSecureStore;
  bool get allowAlwaysGrant => !isRiskLocked && !isSecureStore;
}

/// Task status aligned with backend B3 `task_item` (including `blocked`).
enum PortableTaskStatus {
  pending,
  inProgress,
  blocked,
  done,
}

/// Normalizes C11 backend `task.list` / `task.create` status strings (e.g. `TODO`, `IN_PROGRESS`, `BLOCKED`, `DONE`).
PortableTaskStatus parsePortableTaskStatus(String? raw) {
  final String norm = (raw ?? '').trim().toUpperCase();
  switch (norm) {
    case 'DONE':
    case 'ACCEPTED':
    case 'COMPLETED':
      return PortableTaskStatus.done;
    case 'BLOCKED':
    case 'REVIEW':
    case 'SUBMITTED':
    case 'WAITING':
      return PortableTaskStatus.blocked;
    case 'IN_PROGRESS':
    case 'INPROGRESS':
    case 'RUNNING':
    case 'ACTIVE':
    case 'REWORK':
      return PortableTaskStatus.inProgress;
    case 'TODO':
    case 'PENDING':
    case 'QUEUED':
    default:
      return PortableTaskStatus.pending;
  }
}

class PortableTaskItem {
  const PortableTaskItem({
    required this.id,
    required this.projId,
    required this.title,
    required this.assigneeBot,
    required this.status,
    this.botId = 0,
    this.desc = '',
    this.paused = false,
    this.rejectReason = '',
  });

  final int id;
  final int projId;
  final String title;
  final String assigneeBot;
  final PortableTaskStatus status;
  final int botId;
  final String desc;
  final bool paused;
  final String rejectReason;

  PortableTaskItem copyWith({
    String? title,
    PortableTaskStatus? status,
    int? botId,
    String? desc,
    bool? paused,
    String? rejectReason,
  }) {
    return PortableTaskItem(
      id: id,
      projId: projId,
      title: title ?? this.title,
      assigneeBot: assigneeBot,
      status: status ?? this.status,
      botId: botId ?? this.botId,
      desc: desc ?? this.desc,
      paused: paused ?? this.paused,
      rejectReason: rejectReason ?? this.rejectReason,
    );
  }
}

/// Pending human decision card (`task.decision.list(6153)` / `answer(6155)`).
class PendingDecisionItem {
  const PendingDecisionItem({
    required this.id,
    required this.projId,
    required this.title,
    required this.prompt,
    required this.options,
    required this.botName,
    this.answeredOption,
    this.note = '',
  });

  final String id;
  final int projId;
  final String title;
  final String prompt;
  final List<String> options;
  final String botName;
  final String? answeredOption;
  final String note;

  bool get isAnswered => answeredOption != null && answeredOption!.isNotEmpty;

  PendingDecisionItem copyWith({
    String? answeredOption,
    String? note,
  }) {
    return PendingDecisionItem(
      id: id,
      projId: projId,
      title: title,
      prompt: prompt,
      options: options,
      botName: botName,
      answeredOption: answeredOption ?? this.answeredOption,
      note: note ?? this.note,
    );
  }
}

class PortableScheduleItem {
  const PortableScheduleItem({
    required this.id,
    required this.name,
    required this.cronExpr,
    required this.botName,
    required this.enabled,
    this.projId = 1,
    this.botId = 0,
  });

  final int id;
  final String name;
  final String cronExpr;
  final String botName;
  final bool enabled;
  final int projId;
  final int botId;

  PortableScheduleItem copyWith({
    String? name,
    String? cronExpr,
    String? botName,
    bool? enabled,
    int? projId,
    int? botId,
  }) {
    return PortableScheduleItem(
      id: id,
      name: name ?? this.name,
      cronExpr: cronExpr ?? this.cronExpr,
      botName: botName ?? this.botName,
      enabled: enabled ?? this.enabled,
      projId: projId ?? this.projId,
      botId: botId ?? this.botId,
    );
  }
}

/// Vault metadata row: strictly metadata only, zero plaintext secret residency.
class VaultMetadataItem {
  const VaultMetadataItem({
    required this.id,
    required this.label,
    required this.scope,
    required this.updatedAtLabel,
  });

  final String id;
  final String label;
  final String scope;
  final String updatedAtLabel;
}

class UsageBucketSummary {
  const UsageBucketSummary({
    required this.vendorLabel,
    required this.todayCostUsd,
    required this.dailyBudgetUsd,
    required this.inputTokens,
    required this.outputTokens,
    this.cacheReadTokens = 0,
    this.cacheCreationTokens = 0,
    this.reasoningTokens = 0,
  });

  final String vendorLabel;
  final double todayCostUsd;
  final double dailyBudgetUsd;
  final int inputTokens;
  final int outputTokens;
  final int cacheReadTokens;
  final int cacheCreationTokens;
  final int reasoningTokens;

  int get totalTokens =>
      inputTokens +
      outputTokens +
      cacheReadTokens +
      cacheCreationTokens +
      reasoningTokens;
}

class UsageTrendPoint {
  const UsageTrendPoint({
    required this.label,
    required this.tokens,
    required this.costUsd,
    this.date = '',
    this.inputTokens = 0,
    this.outputTokens = 0,
    this.cacheReadTokens = 0,
    this.cacheCreationTokens = 0,
    this.reasoningTokens = 0,
    this.turns = 0,
  });

  final String label;
  final int tokens;
  final double costUsd;
  final String date;
  final int inputTokens;
  final int outputTokens;
  final int cacheReadTokens;
  final int cacheCreationTokens;
  final int reasoningTokens;
  final int turns;

  String get selectionKey => date.trim().isNotEmpty ? date.trim() : label;
}

/// Real daily budget policy parsed from `4876 acct.budget.get` (`BF-702`, zero fake `$20`/`cost*2`).
class UsageBudgetConfig {
  const UsageBudgetConfig({
    this.scopeType = 'global',
    this.scopeId = 0,
    this.period = 'daily',
    this.warnUsd = 0.0,
    this.blockUsd = 0.0,
    this.warnTokens = 0,
    this.enabled = false,
  });

  final String scopeType;
  final int scopeId;
  final String period;
  final double warnUsd;
  final double blockUsd;
  final int warnTokens;
  final bool enabled;

  /// Effective active USD ceiling (`blockUsd` if configured, else `warnUsd`; `0.0` when disabled).
  double get effectiveLimitUsd {
    if (!enabled) return 0.0;
    if (blockUsd > 0.0) return blockUsd;
    if (warnUsd > 0.0) return warnUsd;
    return 0.0;
  }
}

/// Single recent turn row from `4875 acct.usage.query` `turns[]` (up to 500 rows)
/// used for `1d` 24h hourly bucketing and `project` / `bot` / `model` leaderboards (`BF-702`).
class UsageTurnRecord {
  const UsageTurnRecord({
    required this.projId,
    required this.botId,
    required this.vendor,
    required this.model,
    required this.inputTokens,
    required this.outputTokens,
    this.cacheReadTokens = 0,
    this.cacheCreationTokens = 0,
    this.reasoningTokens = 0,
    this.costUsd = 0.0,
    this.createdMs = 0,
  });

  final int projId;
  final int botId;
  final String vendor;
  final String model;
  final int inputTokens;
  final int outputTokens;
  final int cacheReadTokens;
  final int cacheCreationTokens;
  final int reasoningTokens;
  final double costUsd;
  final int createdMs;

  int get totalTokens =>
      inputTokens +
      outputTokens +
      cacheReadTokens +
      cacheCreationTokens +
      reasoningTokens;
}

/// Aggregated leaderboard row for `vendor` / `project` / `bot` / `model` rankings (`BF-702`).
class UsageDestinationRankItem {
  const UsageDestinationRankItem({
    required this.dim,
    required this.key,
    required this.label,
    required this.totalTokens,
    required this.inputTokens,
    required this.outputTokens,
    this.cacheReadTokens = 0,
    this.cacheCreationTokens = 0,
    this.reasoningTokens = 0,
    this.turns = 0,
    this.costUsd = 0.0,
    this.sharePct = 0.0,
    this.cacheHitPct = 0.0,
  });

  final String dim;
  final String key;
  final String label;
  final int totalTokens;
  final int inputTokens;
  final int outputTokens;
  final int cacheReadTokens;
  final int cacheCreationTokens;
  final int reasoningTokens;
  final int turns;
  final double costUsd;
  final double sharePct;
  final double cacheHitPct;
}

/// Declarative checklist item normalized from `BF-499` `review_checklist` payload.
class ReviewChecklistItemSpec {
  const ReviewChecklistItemSpec({
    required this.id,
    required this.title,
    this.sectionId = '',
    this.detail = '',
    this.badge = '',
    this.checked = false,
    this.required = false,
    this.allowNote = true,
    this.note = '',
    this.notePlaceholder = '添加单项批注…',
  });

  final String id;
  final String title;
  final String sectionId;
  final String detail;
  final String badge;
  final bool checked;
  final bool required;
  final bool allowNote;
  final String note;
  final String notePlaceholder;
}

/// Normalized declarative `BF-499` review checklist payload (capped at 64 items).
class ReviewChecklistPayloadSpec {
  const ReviewChecklistPayloadSpec({
    required this.items,
    this.sections = const <({String id, String title})>[],
    this.summary = '',
    this.allowPartial = true,
    this.submitLabel = '提交评审结论',
    this.globalNotePlaceholder = '补充总体评审意见（可选）…',
  });

  final List<ReviewChecklistItemSpec> items;
  final List<({String id, String title})> sections;
  final String summary;
  final bool allowPartial;
  final String submitLabel;
  final String globalNotePlaceholder;

  String encodeReceiptJson({
    required Map<String, bool> checkedMap,
    required Map<String, String> notesMap,
    String globalNote = '',
  }) {
    final List<String> checkedIds = <String>[];
    final List<String> uncheckedIds = <String>[];
    final List<Map<String, Object?>> rows = <Map<String, Object?>>[];
    for (final ReviewChecklistItemSpec it in items) {
      final bool ok = checkedMap[it.id] == true;
      (ok ? checkedIds : uncheckedIds).add(it.id);
      rows.add(<String, Object?>{'id': it.id, 'checked': ok, 'note': (notesMap[it.id] ?? '').trim()});
    }
    final bool allOk = checkedIds.length == items.length && items.isNotEmpty;
    return jsonEncode(<String, Object?>{
      'kind': 'review_checklist',
      'decision': allOk ? 'approved' : 'changes_requested',
      'checked_ids': checkedIds,
      'unchecked_ids': uncheckedIds,
      'items': rows,
      'global_note': globalNote.trim(),
      'checked_count': checkedIds.length,
      'total_count': items.length,
    });
  }

  static ReviewChecklistPayloadSpec parse({
    required Map<String, Object?> metadata,
    String fallbackDetail = '',
  }) {
    Map<String, Object?> src = _decodeJsonObject(metadata['payload'] ?? metadata['payload_json']);
    if (src.isEmpty && metadata.containsKey('items')) src = metadata;
    if (src.isEmpty) {
      final Map<String, Object?> opts = _decodeJsonObject(metadata['options_json']);
      src = _decodeJsonObject(opts['payload'] ?? opts['payload_json']);
      if (src.isEmpty && opts.containsKey('items')) src = opts;
    }
    if (src.isEmpty) src = _decodeJsonObject(fallbackDetail);

    final List<({String id, String title})> sections = <({String id, String title})>[];
    if (src['sections'] is List<Object?>) {
      for (final Object? s in src['sections']! as List<Object?>) {
        final Map<String, Object?> m = _decodeJsonObject(s);
        final String id = (m['id'] ?? '').toString().trim();
        final String title = (m['title'] ?? '').toString().trim();
        if (id.isNotEmpty && title.isNotEmpty) sections.add((id: id, title: title));
      }
    }
    final List<ReviewChecklistItemSpec> items = <ReviewChecklistItemSpec>[];
    if (src['items'] is List<Object?>) {
      int idx = 0;
      for (final Object? raw in src['items']! as List<Object?>) {
        if (items.length >= 64) break;
        final Map<String, Object?> m = _decodeJsonObject(raw);
        final String title = (m['title'] ?? '').toString().trim();
        if (title.isEmpty) continue;
        idx += 1;
        final String id = (m['id']?.toString().trim().isNotEmpty == true)
            ? m['id'].toString().trim()
            : 'item_$idx';
        items.add(
          ReviewChecklistItemSpec(
            id: id,
            title: title,
            sectionId: (m['section_id'] ?? '').toString().trim(),
            detail: (m['detail'] ?? '').toString().trim(),
            badge: (m['badge'] ?? '').toString().trim(),
            checked: m['checked'] == true,
            required: m['required'] == true,
            allowNote: m['allow_note'] != false,
            note: (m['note'] ?? '').toString(),
            notePlaceholder: (m['note_placeholder']?.toString().trim().isNotEmpty == true)
                ? m['note_placeholder'].toString().trim()
                : '添加单项批注…',
          ),
        );
      }
    }
    return ReviewChecklistPayloadSpec(
      items: items,
      sections: sections,
      summary: (src['summary'] ?? '').toString().trim(),
      allowPartial: src['allow_partial'] != false,
      submitLabel: (src['submit_label']?.toString().trim().isNotEmpty == true)
          ? src['submit_label'].toString().trim()
          : '提交评审结论',
      globalNotePlaceholder: (src['global_note_placeholder']?.toString().trim().isNotEmpty == true)
          ? src['global_note_placeholder'].toString().trim()
          : '补充总体评审意见（可选）…',
    );
  }
}

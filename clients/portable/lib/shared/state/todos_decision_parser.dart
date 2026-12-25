import 'dart:convert';

import 'todos_tasks_models.dart';

/// Parses a loose wire double from RPC / push payloads.
double readWireDouble(Object? raw) => raw is double
    ? raw
    : (raw is num
        ? raw.toDouble()
        : (raw is String ? double.tryParse(raw.trim()) ?? 0.0 : 0.0));

/// Parses a loose wire integer (supports numeric or embedded integer string).
int? readWireInt(Object? raw) {
  if (raw is int) return raw;
  if (raw is num) return raw.toInt();
  if (raw is String) {
    final String trimmed = raw.trim();
    if (trimmed.isEmpty) return null;
    return int.tryParse(trimmed) ??
        int.tryParse(RegExp(r'-?\d+').stringMatch(trimmed) ?? '');
  }
  return null;
}

/// Parses decision option labels from a JSON string, list, or `{options: [...]}` map.
List<String> parseDecisionOptions(Object? raw) {
  Object? source = raw;
  if (source is String && source.trim().isNotEmpty) {
    try {
      source = jsonDecode(source.trim());
    } on Object {
      source = null;
    }
  }
  if (source is Map<Object?, Object?>) {
    source = source['options'];
  }
  if (source is! List<Object?>) {
    return const <String>['方案 A', '方案 B'];
  }
  final List<String> out = <String>[];
  for (final Object? entry in source) {
    if (entry is String && entry.trim().isNotEmpty) {
      out.add(entry.trim());
    } else if (entry is Map<Object?, Object?>) {
      final String label = (entry['label'] ??
              entry['title'] ??
              entry['text'] ??
              entry['id'] ??
              '')
          .toString()
          .trim();
      if (label.isNotEmpty) {
        out.add(label);
      }
    }
  }
  return out.isEmpty ? const <String>['方案 A', '方案 B'] : out;
}

/// Parses a single pending decision object from RPC or `TOPIC_TASK` push payload.
PendingDecisionItem? parsePendingDecisionItem(
  Map<Object?, Object?> raw, {
  int fallbackProjId = 0,
  bool requireNonEmptyId = true,
}) {
  final String id = (raw['decision_id'] ??
          raw['id'] ??
          raw['decision_uid'] ??
          raw['decisionUid'] ??
          '')
      .toString()
      .trim();
  final int? parsedIdNum = int.tryParse(id);
  if ((requireNonEmptyId && id.isEmpty) ||
      (parsedIdNum != null && parsedIdNum <= 0)) {
    return null;
  }
  final String title =
      (raw['title'] ?? raw['question'] ?? '待确认决策').toString().trim();
  final String prompt =
      (raw['prompt'] ?? raw['context_text'] ?? raw['context'] ?? '')
          .toString()
          .trim();
  final String? answered = (raw['answered_option'] ??
          raw['chosen_option'] ??
          raw['answer_opt'] ??
          raw['opt'])
      ?.toString()
      .trim();
  return PendingDecisionItem(
    id: id,
    projId: readWireInt(raw['proj_id'] ?? raw['projId']) ?? fallbackProjId,
    title: title.isEmpty ? '待确认决策' : title,
    prompt: prompt,
    options: parseDecisionOptions(raw['options'] ?? raw['options_json']),
    botName: (raw['bot_name']?.toString().trim().isNotEmpty == true)
        ? raw['bot_name'].toString().trim()
        : '管理 Bot',
    answeredOption: (answered != null && answered.isNotEmpty) ? answered : null,
    note: (raw['note'] ?? raw['answer_note'] ?? '').toString().trim(),
  );
}

/// Parses a `task.decision.list(6153)` response payload into [PendingDecisionItem]s.
List<PendingDecisionItem> parsePendingDecisionsList(
  Map<String, Object?> resp, {
  required int fallbackProjId,
}) {
  final Object? raw = resp['items'] ?? resp['decisions'];
  if (raw is! List<Object?> || raw.isEmpty) {
    return const <PendingDecisionItem>[];
  }
  final List<PendingDecisionItem> items = <PendingDecisionItem>[];
  for (final Object? entry in raw) {
    if (entry is Map<Object?, Object?>) {
      final String status =
          (entry['status'] ?? 'OPEN').toString().trim().toUpperCase();
      if (status == 'ANSWERED' || status == 'CLOSED' || status == 'EXPIRED') {
        continue;
      }
      final PendingDecisionItem? parsed = parsePendingDecisionItem(
        entry,
        fallbackProjId: fallbackProjId,
        requireNonEmptyId: false,
      );
      if (parsed != null && !parsed.isAnswered) {
        items.add(parsed);
      }
    }
  }
  return items;
}

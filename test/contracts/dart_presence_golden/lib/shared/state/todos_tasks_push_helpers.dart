import 'dart:async';

import '../proto/gen/rpc.gen.dart';
import 'todos_tasks_state.dart';

export 'approvals_state.dart'
    show
        isStaleRpcFailure,
        kDmNotFoundErrorCode,
        kStaleDecisionErrorCodes,
        kStaleDecisionErrorNames,
        kStaleTodoErrorCodes,
        kStaleTodoErrorNames;

const Set<String> _closedTodoStatuses = <String>{
  'answered',
  'resolved',
  'expired',
  'cancelled',
  'canceled',
  'closed',
  'done',
};

const Set<String> _closedTodoEvents = <String>{
  'todo_answered',
  'todo_resolved',
  'todo_expired',
  'todo_cancelled',
  'todo_canceled',
  'todo_closed',
  'todo_removed',
  'todo_done',
  'decision_todo_answered',
  'decision_todo_closed',
  'decision_todo_expired',
};

const Set<String> _closedTodoActions = <String>{
  'cancel',
  'cancelled',
  'canceled',
  'answered',
  'expired',
  'removed',
  'closed',
  'resolved',
  'done',
};

const Set<String> _taskRefreshEvents = <String>{
  'task_created',
  'task_updated',
  'task_submitted',
  'task_accepted',
  'task_rejected',
  'pause_changed',
  'task_paused',
  'task_resumed',
};

final Expando<Timer> _taskRefreshTimers = Expando<Timer>('bf_task_push_timer');

/// Cancels any pending throttled task refresh timer attached to [notifier].
void cancelTaskPushRefreshTimer(TodosTasksNotifier notifier) {
  _taskRefreshTimers[notifier]?.cancel();
  _taskRefreshTimers[notifier] = null;
}

Map<String, Object?> _asStringMap(Object? raw) {
  if (raw is Map<String, Object?>) {
    return raw;
  }
  if (raw is Map<Object?, Object?>) {
    final Map<String, Object?> out = <String, Object?>{};
    raw.forEach((Object? k, Object? v) {
      if (k != null) {
        out[k.toString()] = v;
      }
    });
    return out;
  }
  return const <String, Object?>{};
}

int? _parsePushInt(Object? raw) {
  if (raw is int) return raw;
  if (raw is num) return raw.toInt();
  if (raw is String) {
    final String trimmed = raw.trim();
    if (trimmed.isEmpty) return null;
    return int.tryParse(trimmed);
  }
  return null;
}

bool _hasTodoContentFields(Map<String, Object?> row) {
  for (final String k in const <String>[
    'title',
    'detail',
    'detail_json',
    'options',
    'options_json',
    'payload',
    'payload_json',
    'scope_pattern',
    'tool_name',
    'command',
    'cmd',
    'reason',
  ]) {
    final Object? v = row[k];
    if (v is String && v.trim().isNotEmpty) return true;
    if (v is Map && v.isNotEmpty) return true;
    if (v is List && v.isNotEmpty) return true;
  }
  return false;
}

bool _isRpcOk(Map<String, Object?> resp) {
  if (resp['ok'] == false) return false;
  final Object? errCode = resp['error_code'];
  if (errCode is int && errCode != 0) return false;
  return true;
}

/// Real-time `BF-617` `TOPIC_TODO(8)` & `TOPIC_TASK(7)` push consumers and
/// reconnect reconciliation helpers for [TodosTasksNotifier].
extension TodosTasksPushOps on TodosTasksNotifier {
  /// Consumes a `TOPIC_TODO(8)` push payload idempotently.
  /// Returns a [CrossDeviceAlertEvent] when a new pending todo arrives (outside initial snapshot).
  CrossDeviceAlertEvent? applyTodoPush(
    Map<String, Object?> payload, {
    Map<int, String> botNamesById = const <int, String>{},
    bool isInitialSnapshot = false,
    int? nowMs,
  }) {
    final Map<String, Object?> nested = _asStringMap(payload['todo']);
    final Map<String, Object?> row = nested.isNotEmpty ? nested : payload;

    final String status =
        (row['status'] ?? payload['status'] ?? '').toString().trim().toLowerCase();
    final String event =
        (payload['event'] ?? payload['kind'] ?? '').toString().trim().toLowerCase();
    final String action =
        (payload['action'] ?? row['action'] ?? '').toString().trim().toLowerCase();
    final String kind =
        (row['kind'] ?? payload['kind'] ?? '').toString().trim().toLowerCase();

    // P1-BF651-2: Ignore M3 sync control signals & decision_todo_open mirrors
    // (decisions are tracked authoritatively via TOPIC_TASK / task.decision.list).
    if (event == 'sync' ||
        action == 'sync' ||
        kind == 'sync' ||
        status == 'sync' ||
        event == 'decision_todo_open' ||
        action == 'decision_todo_open') {
      return null;
    }

    final String rawTodoId = (row['todo_id'] ?? '').toString().trim();
    final String rawFallbackId = (row['id'] ?? '').toString().trim();
    final String todoId = rawTodoId.isNotEmpty ? rawTodoId : rawFallbackId;
    final String decisionId = (row['decision_id'] ??
            payload['decision_id'] ??
            row['decision_uid'] ??
            payload['decision_uid'] ??
            '')
        .toString()
        .trim();

    final TodosTasksState cur = snapshotState;
    if (_closedTodoStatuses.contains(status) ||
        _closedTodoEvents.contains(event) ||
        _closedTodoActions.contains(action)) {
      if (todoId.isEmpty && decisionId.isEmpty) {
        return null;
      }
      bool matchesClosed(ApprovalTodoItem t) {
        if (todoId.isNotEmpty && t.todoId == todoId) return true;
        if (decisionId.isNotEmpty &&
            (t.todoId == decisionId ||
                (t.payload['decision_id']?.toString().trim() ?? '') ==
                    decisionId)) {
          return true;
        }
        return false;
      }

      final bool existed = cur.todos.any(matchesClosed) ||
          (todoId.isNotEmpty && cur.selectedTodoIds.contains(todoId));
      if (!existed) {
        return null;
      }
      final Set<String> removedIds = cur.todos
          .where(matchesClosed)
          .map((ApprovalTodoItem t) => t.todoId)
          .toSet();
      if (todoId.isNotEmpty) {
        removedIds.add(todoId);
      }
      final Set<String> nextSel = Set<String>.from(cur.selectedTodoIds)
        ..removeAll(removedIds);
      replaceState(
        cur.copyWith(
          todos: cur.todos
              .where((ApprovalTodoItem t) => !matchesClosed(t))
              .toList(),
          selectedTodoIds: nextSel,
        ),
      );
      return null;
    }

    // P1-BF651-2: Reject empty/non-positive IDs (`id <= 0`) and content-less stub payloads.
    if (todoId.isEmpty) {
      return null;
    }
    final int? parsedNumId = int.tryParse(todoId);
    if (parsedNumId != null && parsedNumId <= 0) {
      return null;
    }
    if (rawTodoId.isEmpty && parsedNumId == null) {
      return null;
    }
    if (!_hasTodoContentFields(row)) {
      return null;
    }

    final ApprovalTodoItem parsed = ApprovalTodoItem.fromWireMap(
      row,
      botNamesById: botNamesById,
    );
    final int existingIdx =
        cur.todos.indexWhere((ApprovalTodoItem t) => t.todoId == todoId);
    if (existingIdx >= 0) {
      final List<ApprovalTodoItem> nextTodos = List<ApprovalTodoItem>.from(cur.todos);
      nextTodos[existingIdx] = parsed;
      replaceState(cur.copyWith(todos: nextTodos));
      return null;
    }

    replaceState(
      cur.copyWith(todos: <ApprovalTodoItem>[parsed, ...cur.todos]),
    );
    if (isInitialSnapshot) {
      return null;
    }
    return CrossDeviceAlertEvent(
      kind: 'todo',
      refId: parsed.todoId,
      projId: parsed.projId,
      title: parsed.title,
      subtitle: parsed.detail.isNotEmpty ? parsed.detail : parsed.botName,
      isHighRisk: parsed.isRiskLocked,
      createdAtMs: nowMs ?? DateTime.now().millisecondsSinceEpoch,
    );
  }

  /// Consumes a `TOPIC_TASK(7)` push payload for cross-device decisions and task/pause updates.
  /// Returns a [CrossDeviceAlertEvent] when a new pending decision arrives.
  CrossDeviceAlertEvent? applyTaskPush(
    Map<String, Object?> payload, {
    int? activeProjId,
    Duration throttleDuration = const Duration(milliseconds: 250),
    int? nowMs,
  }) {
    final String event =
        (payload['event'] ?? payload['kind'] ?? payload['action'] ?? payload['type'] ?? '')
            .toString()
            .trim()
            .toLowerCase();
    final String kind = (payload['kind'] ?? '').toString().trim().toLowerCase();
    if (event == 'sync' || kind == 'sync') {
      return null;
    }
    final TodosTasksState cur = snapshotState;

    if (event == 'decision_answered' ||
        event == 'decision_closed' ||
        event == 'decision_expired') {
      final String targetId =
          (payload['decision_id'] ?? payload['id'] ?? '').toString().trim();
      final String targetUid =
          (payload['decision_uid'] ?? payload['decisionUid'] ?? '').toString().trim();
      if (targetId.isEmpty && targetUid.isEmpty) {
        return null;
      }
      final List<PendingDecisionItem> next = cur.decisions.where((PendingDecisionItem d) {
        final bool matchId = targetId.isNotEmpty && d.id == targetId;
        final bool matchUid = targetUid.isNotEmpty && d.id == targetUid;
        return !matchId && !matchUid;
      }).toList();
      if (next.length != cur.decisions.length) {
        replaceState(cur.copyWith(decisions: next));
      }
      return null;
    }

    if (event == 'decision_created' || event == 'decision_updated') {
      final Map<String, Object?> nested = _asStringMap(payload['decision']);
      final Map<String, Object?> row = nested.isNotEmpty ? nested : payload;
      final String status =
          (row['status'] ?? payload['status'] ?? '').toString().trim().toUpperCase();
      final PendingDecisionItem? parsed = parsePendingDecisionItem(
        row,
        fallbackProjId: activeProjId ?? 0,
      );
      if (parsed == null) {
        return null;
      }
      if (status == 'ANSWERED' ||
          status == 'CLOSED' ||
          status == 'EXPIRED' ||
          parsed.isAnswered) {
        replaceState(
          cur.copyWith(
            decisions: cur.decisions
                .where((PendingDecisionItem d) => d.id != parsed.id)
                .toList(),
          ),
        );
        return null;
      }
      final String altUid =
          (row['decision_uid'] ?? row['decisionUid'] ?? '').toString().trim();
      final int existingIdx = cur.decisions.indexWhere(
        (PendingDecisionItem d) =>
            d.id == parsed.id || (altUid.isNotEmpty && d.id == altUid),
      );
      if (existingIdx >= 0) {
        final List<PendingDecisionItem> next =
            List<PendingDecisionItem>.from(cur.decisions);
        next[existingIdx] = parsed;
        replaceState(cur.copyWith(decisions: next));
        return null;
      }
      replaceState(
        cur.copyWith(decisions: <PendingDecisionItem>[parsed, ...cur.decisions]),
      );
      if (parsed.isAnswered) {
        return null;
      }
      return CrossDeviceAlertEvent(
        kind: 'decision',
        refId: parsed.id,
        projId: parsed.projId,
        title: parsed.title,
        subtitle: parsed.prompt.isNotEmpty ? parsed.prompt : parsed.botName,
        createdAtMs: nowMs ?? DateTime.now().millisecondsSinceEpoch,
      );
    }

    if (_taskRefreshEvents.contains(event)) {
      final Map<String, Object?> nested = _asStringMap(payload['task']);
      final Map<String, Object?> row = nested.isNotEmpty ? nested : payload;
      final int taskId = _parsePushInt(row['task_id'] ?? row['id']) ?? 0;
      final int projId =
          _parsePushInt(row['proj_id'] ?? row['projId'] ?? payload['proj_id']) ??
              (activeProjId ?? 0);

      if (taskId > 0) {
        final bool isPauseEv = event == 'pause_changed' ||
            event == 'task_paused' ||
            event == 'task_resumed';
        final bool? pausedVal = isPauseEv
            ? (row['paused'] is bool
                ? row['paused']! as bool
                : (payload['paused'] is bool
                    ? payload['paused']! as bool
                    : event != 'task_resumed'))
            : (row['paused'] is bool ? row['paused']! as bool : null);
        final PortableTaskStatus? nextStatus = row['status'] != null
            ? parsePortableTaskStatus(row['status']?.toString())
            : switch (event) {
                'task_submitted' => PortableTaskStatus.blocked,
                'task_accepted' => PortableTaskStatus.done,
                'task_rejected' => PortableTaskStatus.inProgress,
                _ => null,
              };
        final String? nextTitle =
            (row['title'] is String && (row['title']! as String).trim().isNotEmpty)
                ? (row['title']! as String).trim()
                : null;
        final String? nextReason = (row['reject_reason'] ?? row['pause_reason'] ?? row['reason'])
            ?.toString()
            .trim();
        final int idx =
            cur.tasks.indexWhere((PortableTaskItem t) => t.id == taskId);
        if (idx >= 0) {
          final List<PortableTaskItem> nextTasks =
              List<PortableTaskItem>.from(cur.tasks);
          nextTasks[idx] = nextTasks[idx].copyWith(
            title: nextTitle,
            status: nextStatus,
            paused: pausedVal,
            rejectReason: nextReason,
          );
          replaceState(
            cur.copyWith(
              tasks: nextTasks,
              taskMutationEpoch: cur.taskMutationEpoch + 1,
            ),
          );
        } else if (nextTitle != null && projId > 0) {
          final int assigneeId =
              _parsePushInt(row['assignee_bot_id'] ?? row['bot_id']) ?? 0;
          final PortableTaskItem created = PortableTaskItem(
            id: taskId,
            projId: projId,
            title: nextTitle,
            assigneeBot: (row['assignee_bot']?.toString().trim().isNotEmpty == true)
                ? row['assignee_bot'].toString().trim()
                : (assigneeId > 0 ? 'Bot #$assigneeId' : '管理 Bot'),
            botId: assigneeId,
            desc: (row['desc'] ?? '').toString(),
            status: nextStatus ?? PortableTaskStatus.pending,
            paused: pausedVal ?? false,
            rejectReason: nextReason ?? '',
          );
          replaceState(
            cur.copyWith(
              tasks: <PortableTaskItem>[created, ...cur.tasks],
              taskMutationEpoch: cur.taskMutationEpoch + 1,
            ),
          );
        } else {
          replaceState(
            cur.copyWith(taskMutationEpoch: cur.taskMutationEpoch + 1),
          );
        }
      } else {
        replaceState(
          cur.copyWith(taskMutationEpoch: cur.taskMutationEpoch + 1),
        );
      }

      if (projId > 0) {
        _taskRefreshTimers[this]?.cancel();
        _taskRefreshTimers[this] = Timer(throttleDuration, () {
          _taskRefreshTimers[this] = null;
          if (!mounted) {
            return;
          }
          unawaited(loadTasks(projId: projId));
        });
      }
    }

    return null;
  }

  /// Reconciles pending decisions (`task.decision.list(6153)`) concurrently across
  /// all non-archived project IDs (deduplicated, capped at 16).
  /// Replaces only projects whose RPC succeeded; prunes orphan `projId <= 0`
  /// decisions when every queried project succeeded (`BF-652`, `R1220-104556`).
  Future<void> refreshDecisionsForProjects(Iterable<int> projIds) async {
    final List<int> uniqueProjIds = <int>[];
    final Set<int> seen = <int>{};
    for (final int pid in projIds) {
      if (pid > 0 && seen.add(pid)) {
        uniqueProjIds.add(pid);
        if (uniqueProjIds.length >= 16) {
          break;
        }
      }
    }
    if (uniqueProjIds.isEmpty || !mounted) {
      return;
    }

    final List<({int projId, bool ok, List<PendingDecisionItem> items})>
        results = await Future.wait(
      uniqueProjIds.map((int pid) async {
        try {
          final Map<String, Object?> decResp = await rpcClient.call(
            'task.decision.list',
            <String, Object?>{'proj_id': pid},
            linkId: BfRpcIds.taskDecisionList,
          );
          if (!_isRpcOk(decResp)) {
            return (projId: pid, ok: false, items: const <PendingDecisionItem>[]);
          }
          final Object? raw = decResp['items'] ?? decResp['decisions'];
          if (raw is! List<Object?>) {
            return (projId: pid, ok: false, items: const <PendingDecisionItem>[]);
          }
          final List<PendingDecisionItem> parsedList = <PendingDecisionItem>[];
          for (final Object? entry in raw) {
            final Map<String, Object?> row = _asStringMap(entry);
            if (row.isEmpty) continue;
            final String status =
                (row['status'] ?? 'OPEN').toString().trim().toUpperCase();
            if (status == 'ANSWERED' ||
                status == 'CLOSED' ||
                status == 'EXPIRED') {
              continue;
            }
            final PendingDecisionItem? parsed =
                parsePendingDecisionItem(row, fallbackProjId: pid);
            if (parsed != null && !parsed.isAnswered) {
              parsedList.add(parsed);
            }
          }
          return (projId: pid, ok: true, items: parsedList);
        } on Object {
          return (projId: pid, ok: false, items: const <PendingDecisionItem>[]);
        }
      }),
    );

    if (!mounted) {
      return;
    }
    final Set<int> succeededProjIds = <int>{
      for (final r in results)
        if (r.ok) r.projId,
    };
    if (succeededProjIds.isEmpty) {
      return;
    }
    final bool allSucceeded = succeededProjIds.length == uniqueProjIds.length;
    final List<PendingDecisionItem> merged = <PendingDecisionItem>[];
    final Set<String> seenIds = <String>{};

    for (final r in results) {
      if (!r.ok) continue;
      for (final PendingDecisionItem item in r.items) {
        if (seenIds.add(item.id)) {
          merged.add(item);
        }
      }
    }
    for (final PendingDecisionItem existing in snapshotState.decisions) {
      if (existing.isAnswered) continue;
      if (succeededProjIds.contains(existing.projId)) continue;
      if (allSucceeded && existing.projId <= 0) continue;
      if (seenIds.add(existing.id)) {
        merged.add(existing);
      }
    }
    replaceState(snapshotState.copyWith(decisions: merged));
  }

  /// Reconciles pending approval todos (`sec.todo.list(4609)`) and cross-device
  /// decisions (`task.decision.list(6153)`) after reconnect / replay-gap / `sync_applied`.
  Future<void> refreshPendingTodosAndDecisions({
    int? projId,
    Iterable<int>? projIds,
    Map<int, String> botNamesById = const <int, String>{},
  }) async {
    try {
      final Map<String, Object?> todoResp = await rpcClient.call(
        'sec.todo.list',
        const <String, Object?>{'status': 'pending'},
        linkId: BfRpcIds.secTodoList,
      );
      if (mounted && _isRpcOk(todoResp) && todoResp['items'] is List<Object?>) {
        final List<ApprovalTodoItem> parsedTodos = <ApprovalTodoItem>[];
        for (final Object? entry in todoResp['items']! as List<Object?>) {
          final Map<String, Object?> row = _asStringMap(entry);
          if (row.isEmpty) continue;
          final String status =
              (row['status'] ?? 'pending').toString().trim().toLowerCase();
          if (status.isNotEmpty && status != 'pending') continue;
          final String id = (row['todo_id'] ?? row['id'] ?? '').toString().trim();
          if (id.isEmpty) continue;
          parsedTodos.add(
            ApprovalTodoItem.fromWireMap(row, botNamesById: botNamesById),
          );
        }
        final Set<String> liveIds = <String>{
          for (final ApprovalTodoItem t in parsedTodos) t.todoId,
        };
        final TodosTasksState cur = snapshotState;
        replaceState(
          cur.copyWith(
            todos: parsedTodos,
            selectedTodoIds:
                cur.selectedTodoIds.where(liveIds.contains).toSet(),
          ),
        );
      }
    } on Object {
      // Non-fatal: keep existing todos if transient reconnect RPC fails.
    }

    final List<int> targets = <int>[
      if (projIds != null) ...projIds,
      if (projId != null && projId > 0) projId,
    ];
    if (targets.isNotEmpty && mounted) {
      await refreshDecisionsForProjects(targets);
    }
  }
}

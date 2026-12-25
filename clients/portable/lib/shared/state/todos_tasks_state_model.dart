import 'todos_decision_parser.dart';
import 'todos_tasks_models.dart';

/// Authoritative SQL-backed task counters from `task.list(6145)` Board Mode
/// (invariant across paginated `loadMoreDone` / flat `status` pages).
class TaskScopeSummary {
  const TaskScopeSummary({
    required this.totalCount,
    required this.activeCount,
    required this.doneTotalCount,
    this.countsByStatus = const <String, int>{},
    this.hasMoreDone = false,
  });

  final int totalCount;
  final int activeCount;
  final int doneTotalCount;
  final Map<String, int> countsByStatus;
  final bool hasMoreDone;
}

/// Isolated per-bot formal task plan fetched via
/// `task.list({ proj_id, assignee_bot_id, compact: true, done_limit: 20 })`.
class BotFormalTaskPlan {
  const BotFormalTaskPlan({
    required this.projId,
    required this.botId,
    required this.items,
    required this.summary,
    this.mutationEpoch = 0,
  });

  final int projId;
  final int botId;
  final List<PortableTaskItem> items;
  final TaskScopeSummary summary;
  final int mutationEpoch;
}

int? parseNonNegWireCount(Object? value) {
  final int? count = value is int
      ? value
      : (value is String ? int.tryParse(value.trim()) : null);
  return count != null && count >= 0 ? count : null;
}

/// Parses `task.list(6145)` wire items supporting both canonical `assignee_bot_id`
/// and legacy `bot_id`.
List<PortableTaskItem> parseTaskListWireItems(
  List<Object?> rawItems, {
  required int projId,
  Map<int, String> botNamesById = const <int, String>{},
}) {
  final List<PortableTaskItem> parsed = <PortableTaskItem>[];
  for (final Object? entry in rawItems) {
    if (entry is Map<Object?, Object?>) {
      final int id = readWireInt(entry['id'] ?? entry['task_id']) ?? 0;
      if (id <= 0) continue;
      final int assigneeId =
          readWireInt(entry['assignee_bot_id'] ?? entry['bot_id']) ?? 0;
      final String assigneeLabel =
          (entry['assignee_bot']?.toString().trim().isNotEmpty == true)
              ? entry['assignee_bot'].toString().trim()
              : (botNamesById[assigneeId] ??
                  (assigneeId > 0 ? 'Bot #$assigneeId' : '管理 Bot'));
      parsed.add(
        PortableTaskItem(
          id: id,
          projId: readWireInt(entry['proj_id']) ?? projId,
          title: (entry['title'] ?? '').toString(),
          assigneeBot: assigneeLabel,
          botId: assigneeId,
          desc: (entry['desc'] ?? '').toString(),
          status: parsePortableTaskStatus(entry['status']?.toString()),
          paused: entry['paused'] == true,
          rejectReason:
              (entry['reject_reason'] ?? entry['pause_reason'] ?? '').toString(),
        ),
      );
    }
  }
  return parsed;
}

/// Parses authoritative SQL totals (`done_total_count`, `active_count`, `total_count`,
/// `counts_by_status`, `has_more_done`) from a Board Mode `task.list(6145)` response.
TaskScopeSummary parseTaskScopeSummary(
  Map<String, Object?> resp,
  List<PortableTaskItem> parsed,
) {
  final Map<String, int> parsedCounts = <String, int>{};
  final Object? rawCounts = resp['counts_by_status'];
  if (rawCounts is Map<Object?, Object?> && rawCounts.isNotEmpty) {
    rawCounts.forEach((Object? k, Object? v) {
      final String key = (k ?? '').toString().trim();
      final int? val = parseNonNegWireCount(v);
      if (key.isNotEmpty && val != null) parsedCounts[key] = val;
    });
  } else {
    for (final PortableTaskItem t in parsed) {
      final String k = t.status.name;
      parsedCounts[k] = (parsedCounts[k] ?? 0) + 1;
    }
  }
  final int localDone =
      parsed.where((PortableTaskItem t) => t.status == PortableTaskStatus.done).length;
  final int localActive = parsed.length - localDone;
  final int? rawDoneFromMap = rawCounts is Map<Object?, Object?>
      ? (parseNonNegWireCount(rawCounts['done']) ??
          parseNonNegWireCount(rawCounts['DONE']))
      : null;
  // Only a server count can outrank the legacy total on a clipped board.
  final int doneTotal = parseNonNegWireCount(resp['done_total_count']) ??
      rawDoneFromMap ??
      parseNonNegWireCount(resp['done_total']) ??
      localDone;

  int? activeFromCounts;
  if (rawCounts is Map<Object?, Object?> && rawCounts.isNotEmpty) {
    int sumActive = 0;
    bool sawNonDone = false;
    rawCounts.forEach((Object? k, Object? v) {
      final String lower = (k ?? '').toString().trim().toLowerCase();
      final int? val = parseNonNegWireCount(v);
      if (val != null && lower.isNotEmpty && lower != 'done' && lower != 'accepted') {
        sumActive += val;
        sawNonDone = true;
      }
    });
    if (sawNonDone) activeFromCounts = sumActive;
  }
  final int activeCount = parseNonNegWireCount(resp['active_count']) ??
      activeFromCounts ??
      localActive;
  final int rawTotal = parseNonNegWireCount(resp['total_count']) ??
      (activeCount + doneTotal);
  final int totalCount = rawTotal < doneTotal ? doneTotal : rawTotal;

  return TaskScopeSummary(
    totalCount: totalCount,
    activeCount: activeCount,
    doneTotalCount: doneTotal,
    countsByStatus: Map<String, int>.unmodifiable(parsedCounts),
    hasMoreDone: resp['has_more_done'] == true,
  );
}

/// Immutable approval todos, tasks, schedules, vault metadata & usage state.
class TodosTasksState {
  const TodosTasksState({
    required this.todos,
    required this.tasks,
    required this.schedules,
    required this.vaultItems,
    required this.usageBuckets,
    this.todayUsageBuckets,
    this.decisions = const <PendingDecisionItem>[],
    this.usageTrendByRange = const <String, List<UsageTrendPoint>>{},
    this.selectedUsageRange = '7d',
    this.selectedTodoIds = const <String>{},
    this.doneTotalByProj = const <int, int>{},
    this.hasMoreDoneByProj = const <int, bool>{},
    this.hasMoreByProj = const <int, bool>{},
    this.countsByStatusByProj = const <int, Map<String, int>>{},
    this.projectSummaryByProj = const <int, TaskScopeSummary>{},
    this.botTaskPlanByKey = const <String, BotFormalTaskPlan>{},
    this.taskMutationEpoch = 0,
  });

  const TodosTasksState.empty()
      : todos = const <ApprovalTodoItem>[],
        tasks = const <PortableTaskItem>[],
        schedules = const <PortableScheduleItem>[],
        vaultItems = const <VaultMetadataItem>[],
        usageBuckets = const <UsageBucketSummary>[],
        todayUsageBuckets = null,
        decisions = const <PendingDecisionItem>[],
        usageTrendByRange = const <String, List<UsageTrendPoint>>{},
        selectedUsageRange = '7d',
        selectedTodoIds = const <String>{},
        doneTotalByProj = const <int, int>{},
        hasMoreDoneByProj = const <int, bool>{},
        hasMoreByProj = const <int, bool>{},
        countsByStatusByProj = const <int, Map<String, int>>{},
        projectSummaryByProj = const <int, TaskScopeSummary>{},
        botTaskPlanByKey = const <String, BotFormalTaskPlan>{},
        taskMutationEpoch = 0;

  static String botPlanKey(int projId, int botId) => '${projId}_$botId';

  final List<ApprovalTodoItem> todos;
  final List<PortableTaskItem> tasks;
  final List<PortableScheduleItem> schedules;
  final List<VaultMetadataItem> vaultItems;
  final List<UsageBucketSummary> usageBuckets;
  final List<UsageBucketSummary>? todayUsageBuckets;
  final List<PendingDecisionItem> decisions;
  final Map<String, List<UsageTrendPoint>> usageTrendByRange;
  final String selectedUsageRange;
  final Set<String> selectedTodoIds;
  final Map<int, int> doneTotalByProj;
  final Map<int, bool> hasMoreDoneByProj;
  final Map<int, bool> hasMoreByProj;
  final Map<int, Map<String, int>> countsByStatusByProj;
  final Map<int, TaskScopeSummary> projectSummaryByProj;
  final Map<String, BotFormalTaskPlan> botTaskPlanByKey;
  final int taskMutationEpoch;

  TaskScopeSummary? projectSummaryFor(int projId) => projectSummaryByProj[projId];

  BotFormalTaskPlan? botTaskPlanFor(int projId, int botId) =>
      botTaskPlanByKey[botPlanKey(projId, botId)];

  List<UsageTrendPoint> get activeUsageTrend =>
      usageTrendByRange[selectedUsageRange] ?? const <UsageTrendPoint>[];

  int get totalTodayTokens {
    final List<UsageBucketSummary> source = todayUsageBuckets ?? usageBuckets;
    int sum = 0;
    for (final UsageBucketSummary u in source) {
      sum += u.totalTokens;
    }
    return sum;
  }

  ApprovalTodoItem? todoById(String todoId) {
    for (final ApprovalTodoItem t in todos) {
      if (t.todoId == todoId) {
        return t;
      }
    }
    return null;
  }

  List<ApprovalTodoItem> todosForScope({
    required int projId,
    required int convId,
  }) {
    return todos
        .where((ApprovalTodoItem t) => t.projId == projId && t.convId == convId)
        .toList();
  }

  TodosTasksState copyWith({
    List<ApprovalTodoItem>? todos,
    List<PortableTaskItem>? tasks,
    List<PortableScheduleItem>? schedules,
    List<VaultMetadataItem>? vaultItems,
    List<UsageBucketSummary>? usageBuckets,
    List<UsageBucketSummary>? todayUsageBuckets,
    List<PendingDecisionItem>? decisions,
    Map<String, List<UsageTrendPoint>>? usageTrendByRange,
    String? selectedUsageRange,
    Set<String>? selectedTodoIds,
    Map<int, int>? doneTotalByProj,
    Map<int, bool>? hasMoreDoneByProj,
    Map<int, bool>? hasMoreByProj,
    Map<int, Map<String, int>>? countsByStatusByProj,
    Map<int, TaskScopeSummary>? projectSummaryByProj,
    Map<String, BotFormalTaskPlan>? botTaskPlanByKey,
    int? taskMutationEpoch,
  }) {
    return TodosTasksState(
      todos: todos ?? this.todos,
      tasks: tasks ?? this.tasks,
      schedules: schedules ?? this.schedules,
      vaultItems: vaultItems ?? this.vaultItems,
      usageBuckets: usageBuckets ?? this.usageBuckets,
      todayUsageBuckets: todayUsageBuckets ?? this.todayUsageBuckets,
      decisions: decisions ?? this.decisions,
      usageTrendByRange: usageTrendByRange ?? this.usageTrendByRange,
      selectedUsageRange: selectedUsageRange ?? this.selectedUsageRange,
      selectedTodoIds: selectedTodoIds ?? this.selectedTodoIds,
      doneTotalByProj: doneTotalByProj ?? this.doneTotalByProj,
      hasMoreDoneByProj: hasMoreDoneByProj ?? this.hasMoreDoneByProj,
      hasMoreByProj: hasMoreByProj ?? this.hasMoreByProj,
      countsByStatusByProj: countsByStatusByProj ?? this.countsByStatusByProj,
      projectSummaryByProj: projectSummaryByProj ?? this.projectSummaryByProj,
      botTaskPlanByKey: botTaskPlanByKey ?? this.botTaskPlanByKey,
      taskMutationEpoch: taskMutationEpoch ?? this.taskMutationEpoch,
    );
  }
}

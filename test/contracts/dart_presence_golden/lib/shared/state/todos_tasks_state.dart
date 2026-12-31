import 'dart:typed_data';

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/primary_connector.dart';
import 'approvals_state.dart';
import 'bot_plan_state.dart';
import 'tasks_schedule_state.dart';
import 'todos_tasks_models.dart';
import 'todos_tasks_push_helpers.dart';
import 'todos_tasks_state_model.dart';
import 'todos_tasks_usage_ops.dart';
import 'usage_state.dart';

export 'approvals_state.dart';
export 'bot_plan_state.dart';
export 'cross_device_alert_provider.dart';
export 'tasks_schedule_state.dart';
export 'todos_decision_parser.dart';
export 'todos_tasks_models.dart';
export 'todos_tasks_push_helpers.dart';
export 'todos_tasks_state_model.dart';
export 'todos_tasks_usage_ops.dart';
export 'usage_state.dart';

/// Pure zero-shadow facade composing the 4 authoritative subdomain notifiers
/// (`ApprovalsNotifier`, `TasksScheduleNotifier`, `UsageNotifier`, `BotPlanNotifier`) (`BF-717`).
class TodosTasksNotifier extends StateNotifier<TodosTasksState> {
  TodosTasksNotifier(
    TodosTasksState initial, {
    required PortableRpcClient rpc,
    ApprovalsNotifier? approvals,
    TasksScheduleNotifier? tasksSchedule,
    UsageNotifier? usage,
    BotPlanNotifier? botPlan,
  })  : _rpc = rpc,
        approvals = approvals ??
            ApprovalsNotifier(
              ApprovalsState(
                todos: initial.todos,
                decisions: initial.decisions,
                vaultItems: initial.vaultItems,
                selectedTodoIds: initial.selectedTodoIds,
              ),
              rpc: rpc,
            ),
        tasksSchedule = tasksSchedule ??
            TasksScheduleNotifier(
              TasksScheduleState(
                tasks: initial.tasks,
                schedules: initial.schedules,
                doneTotalByProj: initial.doneTotalByProj,
                hasMoreDoneByProj: initial.hasMoreDoneByProj,
                hasMoreByProj: initial.hasMoreByProj,
                countsByStatusByProj: initial.countsByStatusByProj,
                projectSummaryByProj: initial.projectSummaryByProj,
                taskMutationEpoch: initial.taskMutationEpoch,
              ),
              rpc: rpc,
            ),
        usage = usage ??
            UsageNotifier(
              UsageState(
                usageBuckets: initial.usageBuckets,
                todayUsageBuckets: initial.todayUsageBuckets,
                usageTrendByRange: initial.usageTrendByRange,
                selectedUsageRange: initial.selectedUsageRange,
              ),
              rpc: rpc,
            ),
        botPlan = botPlan ??
            BotPlanNotifier(
              BotPlanState(botTaskPlanByKey: initial.botTaskPlanByKey),
              rpc: rpc,
              readTaskMutationEpoch: () => 0,
            ),
        super(initial) {
    if (botPlan == null) {
      // Re-bind live epoch reader onto the authoritative TasksScheduleNotifier.
      this.botPlan.dispose();
      _ownedBotPlan = BotPlanNotifier(
        BotPlanState(botTaskPlanByKey: initial.botTaskPlanByKey),
        rpc: rpc,
        readTaskMutationEpoch: () => this.tasksSchedule.state.taskMutationEpoch,
      );
    } else {
      _ownedBotPlan = botPlan;
    }
    _unsubApprovals = this.approvals.addListener((_) => _syncProjection(), fireImmediately: false);
    _unsubTasks = this.tasksSchedule.addListener((_) => _syncProjection(), fireImmediately: false);
    _unsubUsage = this.usage.addListener((_) => _syncProjection(), fireImmediately: false);
    _unsubBotPlan = _ownedBotPlan.addListener((_) => _syncProjection(), fireImmediately: false);
  }

  final PortableRpcClient _rpc;
  final ApprovalsNotifier approvals;
  final TasksScheduleNotifier tasksSchedule;
  final UsageNotifier usage;
  final BotPlanNotifier botPlan;
  late final BotPlanNotifier _ownedBotPlan;
  late final void Function() _unsubApprovals;
  late final void Function() _unsubTasks;
  late final void Function() _unsubUsage;
  late final void Function() _unsubBotPlan;
  bool _batching = false;

  BotPlanNotifier get activeBotPlan => _ownedBotPlan;
  PortableRpcClient get rpcClient => _rpc;
  TodosTasksState get snapshotState => state;

  TodosTasksState _projectState() {
    final ApprovalsState a = approvals.state;
    final TasksScheduleState t = tasksSchedule.state;
    final UsageState u = usage.state;
    final BotPlanState b = _ownedBotPlan.state;
    return TodosTasksState(
      todos: a.todos,
      tasks: t.tasks,
      schedules: t.schedules,
      vaultItems: a.vaultItems,
      usageBuckets: u.usageBuckets,
      todayUsageBuckets: u.todayUsageBuckets,
      decisions: a.decisions,
      usageTrendByRange: u.usageTrendByRange,
      selectedUsageRange: u.selectedUsageRange,
      selectedTodoIds: a.selectedTodoIds,
      doneTotalByProj: t.doneTotalByProj,
      hasMoreDoneByProj: t.hasMoreDoneByProj,
      hasMoreByProj: t.hasMoreByProj,
      countsByStatusByProj: t.countsByStatusByProj,
      projectSummaryByProj: t.projectSummaryByProj,
      botTaskPlanByKey: b.botTaskPlanByKey,
      taskMutationEpoch: t.taskMutationEpoch,
    );
  }

  void _syncProjection() {
    if (_batching || !mounted) return;
    super.state = _projectState();
  }

  @override
  set state(TodosTasksState value) {
    if (_batching) {
      super.state = value;
      return;
    }
    replaceState(value);
  }

  /// Distributes changes ONLY to subdomain notifiers whose slice actually changed
  /// so unrelated domain watchers receive zero rebuilds.
  void replaceState(TodosTasksState next) {
    if (!mounted) return;
    _batching = true;
    try {
      final ApprovalsState curA = approvals.state;
      if (!identical(curA.todos, next.todos) ||
          !identical(curA.decisions, next.decisions) ||
          !identical(curA.vaultItems, next.vaultItems) ||
          !identical(curA.selectedTodoIds, next.selectedTodoIds)) {
        approvals.replaceState(
          ApprovalsState(
            todos: next.todos,
            decisions: next.decisions,
            vaultItems: next.vaultItems,
            selectedTodoIds: next.selectedTodoIds,
          ),
        );
      }
      final TasksScheduleState curT = tasksSchedule.state;
      if (!identical(curT.tasks, next.tasks) ||
          !identical(curT.schedules, next.schedules) ||
          !identical(curT.doneTotalByProj, next.doneTotalByProj) ||
          !identical(curT.hasMoreDoneByProj, next.hasMoreDoneByProj) ||
          !identical(curT.hasMoreByProj, next.hasMoreByProj) ||
          !identical(curT.countsByStatusByProj, next.countsByStatusByProj) ||
          !identical(curT.projectSummaryByProj, next.projectSummaryByProj) ||
          curT.taskMutationEpoch != next.taskMutationEpoch) {
        tasksSchedule.replaceState(
          TasksScheduleState(
            tasks: next.tasks,
            schedules: next.schedules,
            doneTotalByProj: next.doneTotalByProj,
            hasMoreDoneByProj: next.hasMoreDoneByProj,
            hasMoreByProj: next.hasMoreByProj,
            countsByStatusByProj: next.countsByStatusByProj,
            projectSummaryByProj: next.projectSummaryByProj,
            taskMutationEpoch: next.taskMutationEpoch,
          ),
        );
      }
      final UsageState curU = usage.state;
      if (!identical(curU.usageBuckets, next.usageBuckets) ||
          !identical(curU.todayUsageBuckets, next.todayUsageBuckets) ||
          !identical(curU.usageTrendByRange, next.usageTrendByRange) ||
          curU.selectedUsageRange != next.selectedUsageRange) {
        usage.replaceState(
          curU.copyWith(
            usageBuckets: next.usageBuckets,
            todayUsageBuckets: next.todayUsageBuckets,
            usageTrendByRange: next.usageTrendByRange,
            selectedUsageRange: next.selectedUsageRange,
          ),
        );
      }
      final BotPlanState curB = _ownedBotPlan.state;
      if (!identical(curB.botTaskPlanByKey, next.botTaskPlanByKey)) {
        _ownedBotPlan.replaceState(
          BotPlanState(botTaskPlanByKey: next.botTaskPlanByKey),
        );
      }
    } finally {
      _batching = false;
    }
    super.state = _projectState();
  }

  @override
  void dispose() {
    cancelTaskPushRefreshTimer(this);
    _unsubApprovals();
    _unsubTasks();
    _unsubUsage();
    _unsubBotPlan();
    approvals.dispose();
    tasksSchedule.dispose();
    usage.dispose();
    _ownedBotPlan.dispose();
    super.dispose();
  }

  static int usageSinceMsForRange(String range, {DateTime? now, int? nowMs}) =>
      computeUsageSinceMsForRange(range, now: now, nowMs: nowMs);

  // --- Approvals / Decisions / Vault forwards ---
  Future<bool> answerTodo({
    required String todoId,
    required String action,
    String? reason,
    String? answerJson,
  }) =>
      approvals.answerTodo(
        todoId: todoId,
        action: action,
        reason: reason,
        answerJson: answerJson,
      );

  void toggleSelectTodo(String todoId) => approvals.toggleSelectTodo(todoId);
  void selectAllBatchableTodos() => approvals.selectAllBatchableTodos();
  void clearSelectedTodos() => approvals.clearSelectedTodos();
  Future<int> batchApproveSelected() => approvals.batchApproveSelected();
  Future<void> refreshDecisions({required int projId}) =>
      approvals.refreshDecisions(projId: projId);
  Future<bool> answerDecision({
    required String decisionId,
    required String option,
    String note = '',
    String? decisionUid,
    String? todoId,
  }) =>
      approvals.answerDecision(
        decisionId: decisionId,
        option: option,
        note: note,
        decisionUid: decisionUid,
        todoId: todoId,
      );
  Future<bool> submitVaultSecret({
    required String label,
    required String scope,
    required Uint8List secretBytes,
    String? resolveTodoId,
  }) =>
      approvals.submitVaultSecret(
        label: label,
        scope: scope,
        secretBytes: secretBytes,
        resolveTodoId: resolveTodoId,
      );
  Future<bool> deleteVaultMetadata(String id) =>
      approvals.deleteVaultMetadata(id);

  // --- Tasks & Schedules forwards ---
  Future<void> loadTasks({
    required int projId,
    String? status,
    int? botId,
    int doneLimit = 20,
    bool? includeDone,
    int? limit,
    int? offset,
    bool append = false,
    Map<int, String> botNamesById = const <int, String>{},
  }) =>
      tasksSchedule.loadTasks(
        projId: projId,
        status: status,
        botId: botId,
        doneLimit: doneLimit,
        includeDone: includeDone,
        limit: limit,
        offset: offset,
        append: append,
        botNamesById: botNamesById,
      );

  Future<PortableTaskItem?> createTask({
    required int projId,
    required int botId,
    required String title,
    String desc = '',
    String assigneeBot = '',
  }) =>
      tasksSchedule.createTask(
        projId: projId,
        botId: botId,
        title: title,
        desc: desc,
        assigneeBot: assigneeBot,
      );

  Future<bool> updateTask({
    required int taskId,
    String? title,
    String? status,
    int? upstreamId,
  }) =>
      tasksSchedule.updateTask(
        taskId: taskId,
        title: title,
        status: status,
        upstreamId: upstreamId,
      );

  Future<bool> submitTask({required int taskId, String? note}) =>
      tasksSchedule.submitTask(taskId: taskId, note: note);

  Future<bool> acceptTask(int taskId) => tasksSchedule.acceptTask(taskId);

  Future<bool> rejectTask({required int taskId, required String reason}) =>
      tasksSchedule.rejectTask(taskId: taskId, reason: reason);

  Future<bool> upsertSchedule({
    int? id,
    int projId = 1,
    int botId = 101,
    required String name,
    required String cronExpr,
    required String botName,
    bool enabled = true,
  }) =>
      tasksSchedule.upsertSchedule(
        id: id,
        projId: projId,
        botId: botId,
        name: name,
        cronExpr: cronExpr,
        botName: botName,
        enabled: enabled,
      );

  Future<bool> deleteSchedule(int scheduleId) =>
      tasksSchedule.deleteSchedule(scheduleId);

  // --- Per-bot plan forward ---
  Future<BotFormalTaskPlan?> loadBotTaskPlan({
    required int projId,
    required int botId,
    int doneLimit = 20,
    bool force = false,
    Map<int, String> botNamesById = const <int, String>{},
  }) =>
      _ownedBotPlan.loadBotTaskPlan(
        projId: projId,
        botId: botId,
        doneLimit: doneLimit,
        force: force,
        botNamesById: botNamesById,
      );

  // --- Usage & Budget forward ---
  Future<void> selectUsageRange(
    String range, {
    int projId = 0,
    DateTime? now,
    int? nowMs,
  }) =>
      usage.selectUsageRange(range, projId: projId, now: now, nowMs: nowMs);
}

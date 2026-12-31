import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'todos_decision_parser.dart';
import 'todos_tasks_models.dart';
import 'todos_tasks_state_model.dart';

bool _isTasksRpcSuccess(Map<String, Object?> resp) {
  if (resp['ok'] == false) return false;
  final Object? errCode = resp['error_code'];
  if (errCode is int && errCode != 0) return false;
  return resp['ok'] == true ||
      resp.containsKey('id') ||
      resp.containsKey('items') ||
      resp.containsKey('task_id') ||
      resp.containsKey('schedule_id');
}

/// Authoritative domain state for project tasks & cron schedules (`BF-717`).
class TasksScheduleState {
  const TasksScheduleState({
    this.tasks = const <PortableTaskItem>[],
    this.schedules = const <PortableScheduleItem>[],
    this.doneTotalByProj = const <int, int>{},
    this.hasMoreDoneByProj = const <int, bool>{},
    this.hasMoreByProj = const <int, bool>{},
    this.countsByStatusByProj = const <int, Map<String, int>>{},
    this.projectSummaryByProj = const <int, TaskScopeSummary>{},
    this.taskMutationEpoch = 0,
  });

  const TasksScheduleState.empty()
      : tasks = const <PortableTaskItem>[],
        schedules = const <PortableScheduleItem>[],
        doneTotalByProj = const <int, int>{},
        hasMoreDoneByProj = const <int, bool>{},
        hasMoreByProj = const <int, bool>{},
        countsByStatusByProj = const <int, Map<String, int>>{},
        projectSummaryByProj = const <int, TaskScopeSummary>{},
        taskMutationEpoch = 0;

  final List<PortableTaskItem> tasks;
  final List<PortableScheduleItem> schedules;
  final Map<int, int> doneTotalByProj;
  final Map<int, bool> hasMoreDoneByProj;
  final Map<int, bool> hasMoreByProj;
  final Map<int, Map<String, int>> countsByStatusByProj;
  final Map<int, TaskScopeSummary> projectSummaryByProj;
  final int taskMutationEpoch;

  TaskScopeSummary? projectSummaryFor(int projId) => projectSummaryByProj[projId];

  TasksScheduleState copyWith({
    List<PortableTaskItem>? tasks,
    List<PortableScheduleItem>? schedules,
    Map<int, int>? doneTotalByProj,
    Map<int, bool>? hasMoreDoneByProj,
    Map<int, bool>? hasMoreByProj,
    Map<int, Map<String, int>>? countsByStatusByProj,
    Map<int, TaskScopeSummary>? projectSummaryByProj,
    int? taskMutationEpoch,
  }) {
    return TasksScheduleState(
      tasks: tasks ?? this.tasks,
      schedules: schedules ?? this.schedules,
      doneTotalByProj: doneTotalByProj ?? this.doneTotalByProj,
      hasMoreDoneByProj: hasMoreDoneByProj ?? this.hasMoreDoneByProj,
      hasMoreByProj: hasMoreByProj ?? this.hasMoreByProj,
      countsByStatusByProj: countsByStatusByProj ?? this.countsByStatusByProj,
      projectSummaryByProj: projectSummaryByProj ?? this.projectSummaryByProj,
      taskMutationEpoch: taskMutationEpoch ?? this.taskMutationEpoch,
    );
  }
}

class TasksScheduleNotifier extends StateNotifier<TasksScheduleState> {
  TasksScheduleNotifier(super.initial, {required PortableRpcClient rpc})
      : _rpc = rpc;

  final PortableRpcClient _rpc;
  int _localTaskSeq = 50;
  int _localScheduleSeq = 50;
  bool _disposed = false;

  void replaceState(TasksScheduleState next) {
    if (!mounted) return;
    state = next;
  }

  @override
  void dispose() {
    if (_disposed) return;
    _disposed = true;
    super.dispose();
  }

  /// Loads and normalizes tasks from C11 `task.list(6145)` strictly obeying BE Rev2
  /// 3-mode mutual exclusion (`BF-684`).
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
  }) async {
    final String trimmedStatus = (status ?? '').trim();
    final bool isFlatMode =
        trimmedStatus.isNotEmpty || limit != null || offset != null;
    final Map<String, Object?> params = <String, Object?>{
      'proj_id': projId,
      'compact': true,
      if (botId != null && botId > 0) 'bot_id': botId,
      if (isFlatMode) ...<String, Object?>{
        if (trimmedStatus.isNotEmpty) 'status': trimmedStatus,
        'limit': limit ?? 50,
        'offset': offset ?? 0,
      } else if (includeDone == false)
        'include_done': false
      else
        'done_limit': doneLimit,
    };
    final Map<String, Object?> resp = await _rpc.call(
      'task.list',
      params,
      linkId: BfRpcIds.taskList,
    );
    if (!mounted || !_isTasksRpcSuccess(resp)) return;
    final Object? rawItems = resp['items'];
    if (rawItems is! List<Object?>) return;
    final List<PortableTaskItem> parsed = parseTaskListWireItems(
      rawItems,
      projId: projId,
      botNamesById: botNamesById,
    );
    final List<PortableTaskItem> otherProjects =
        state.tasks.where((PortableTaskItem t) => t.projId != projId).toList();
    final List<PortableTaskItem> nextProjTasks;
    if (append) {
      final List<PortableTaskItem> existingProj =
          state.tasks.where((PortableTaskItem t) => t.projId == projId).toList();
      final Map<int, PortableTaskItem> byId = <int, PortableTaskItem>{
        for (final PortableTaskItem t in existingProj) t.id: t,
      };
      for (final PortableTaskItem t in parsed) {
        byId[t.id] = t;
      }
      nextProjTasks = byId.values.toList();
    } else {
      nextProjTasks = parsed;
    }

    if (!isFlatMode) {
      final TaskScopeSummary summary = parseTaskScopeSummary(resp, parsed);
      state = state.copyWith(
        tasks: <PortableTaskItem>[...nextProjTasks, ...otherProjects],
        doneTotalByProj: Map<int, int>.unmodifiable(
          Map<int, int>.from(state.doneTotalByProj)..[projId] = summary.doneTotalCount,
        ),
        hasMoreDoneByProj: Map<int, bool>.unmodifiable(
          Map<int, bool>.from(state.hasMoreDoneByProj)..[projId] = summary.hasMoreDone,
        ),
        countsByStatusByProj: Map<int, Map<String, int>>.unmodifiable(
          Map<int, Map<String, int>>.from(state.countsByStatusByProj)
            ..[projId] = summary.countsByStatus,
        ),
        projectSummaryByProj: Map<int, TaskScopeSummary>.unmodifiable(
          Map<int, TaskScopeSummary>.from(state.projectSummaryByProj)
            ..[projId] = summary,
        ),
      );
      return;
    }

    final String upperStatus = trimmedStatus.toUpperCase();
    final bool hasMore = resp['has_more'] == true;
    Map<int, bool>? nextHasMoreDone;
    if (upperStatus == 'ACCEPTED' || upperStatus == 'DONE') {
      final bool more = resp.containsKey('has_more_done')
          ? resp['has_more_done'] == true
          : hasMore;
      nextHasMoreDone = Map<int, bool>.unmodifiable(
        Map<int, bool>.from(state.hasMoreDoneByProj)..[projId] = more,
      );
    }
    state = state.copyWith(
      tasks: <PortableTaskItem>[...nextProjTasks, ...otherProjects],
      hasMoreDoneByProj: nextHasMoreDone,
      hasMoreByProj: Map<int, bool>.unmodifiable(
        Map<int, bool>.from(state.hasMoreByProj)..[projId] = hasMore,
      ),
    );
  }

  Future<PortableTaskItem?> createTask({
    required int projId,
    required int botId,
    required String title,
    String desc = '',
    String assigneeBot = '',
  }) async {
    final String trimmed = title.trim();
    if (trimmed.isEmpty || botId <= 0) return null;
    final Map<String, Object?> resp = await _rpc.call(
      'task.create',
      <String, Object?>{
        'proj_id': projId,
        'bot_id': botId,
        'title': trimmed,
        'desc': desc.trim(),
      },
      linkId: BfRpcIds.taskCreate,
    );
    if (!mounted || !_isTasksRpcSuccess(resp)) return null;
    final int id = readWireInt(resp['id'] ?? resp['task_id']) ?? ++_localTaskSeq;
    final PortableTaskItem item = PortableTaskItem(
      id: id,
      projId: projId,
      title: trimmed,
      assigneeBot: assigneeBot.trim().isEmpty ? 'Bot #$botId' : assigneeBot.trim(),
      botId: botId,
      desc: desc.trim(),
      status: parsePortableTaskStatus(resp['status']?.toString()),
    );
    state = state.copyWith(
      tasks: <PortableTaskItem>[item, ...state.tasks],
      taskMutationEpoch: state.taskMutationEpoch + 1,
    );
    return item;
  }

  Future<bool> updateTask({
    required int taskId,
    String? title,
    String? status,
    int? upstreamId,
  }) async {
    if (taskId <= 0) return false;
    final Map<String, Object?> resp = await _rpc.call(
      'task.update',
      <String, Object?>{
        'id': taskId,
        if (title != null && title.trim().isNotEmpty) 'title': title.trim(),
        if (status != null && status.trim().isNotEmpty) 'status': status.trim(),
        if (upstreamId != null) 'upstream_id': upstreamId,
      },
      linkId: BfRpcIds.taskUpdate,
    );
    if (!mounted || !_isTasksRpcSuccess(resp)) return false;
    state = state.copyWith(
      tasks: state.tasks
          .map(
            (PortableTaskItem t) => t.id == taskId
                ? t.copyWith(
                    title: title?.trim().isNotEmpty == true ? title!.trim() : null,
                    status: status != null ? parsePortableTaskStatus(status) : null,
                  )
                : t,
          )
          .toList(),
      taskMutationEpoch: state.taskMutationEpoch + 1,
    );
    return true;
  }

  Future<bool> submitTask({
    required int taskId,
    String? note,
  }) async {
    if (taskId <= 0) return false;
    final Map<String, Object?> resp = await _rpc.call(
      'task.submit',
      <String, Object?>{
        'id': taskId,
        if (note != null && note.trim().isNotEmpty) 'note': note.trim(),
      },
      linkId: BfRpcIds.taskSubmit,
    );
    if (!mounted || !_isTasksRpcSuccess(resp)) return false;
    state = state.copyWith(
      tasks: state.tasks
          .map(
            (PortableTaskItem t) => t.id == taskId
                ? t.copyWith(status: PortableTaskStatus.blocked)
                : t,
          )
          .toList(),
      taskMutationEpoch: state.taskMutationEpoch + 1,
    );
    return true;
  }

  Future<bool> acceptTask(int taskId) async {
    if (taskId <= 0) return false;
    final Map<String, Object?> resp = await _rpc.call(
      'task.accept',
      <String, Object?>{'id': taskId},
      linkId: BfRpcIds.taskAccept,
    );
    if (!mounted || !_isTasksRpcSuccess(resp)) return false;
    state = state.copyWith(
      tasks: state.tasks
          .map(
            (PortableTaskItem t) => t.id == taskId
                ? t.copyWith(status: PortableTaskStatus.done, rejectReason: '')
                : t,
          )
          .toList(),
      taskMutationEpoch: state.taskMutationEpoch + 1,
    );
    return true;
  }

  Future<bool> rejectTask({
    required int taskId,
    required String reason,
  }) async {
    final String trimmed = reason.trim();
    if (taskId <= 0 || trimmed.isEmpty) return false;
    final Map<String, Object?> resp = await _rpc.call(
      'task.reject',
      <String, Object?>{'id': taskId, 'reason': trimmed},
      linkId: BfRpcIds.taskReject,
    );
    if (!mounted || !_isTasksRpcSuccess(resp)) return false;
    state = state.copyWith(
      tasks: state.tasks
          .map(
            (PortableTaskItem t) => t.id == taskId
                ? t.copyWith(
                    status: PortableTaskStatus.inProgress,
                    rejectReason: trimmed,
                  )
                : t,
          )
          .toList(),
      taskMutationEpoch: state.taskMutationEpoch + 1,
    );
    return true;
  }

  Future<bool> upsertSchedule({
    int? id,
    int projId = 1,
    int botId = 101,
    required String name,
    required String cronExpr,
    required String botName,
    bool enabled = true,
  }) async {
    final String trimmedName = name.trim();
    final String trimmedCron = cronExpr.trim();
    if (trimmedName.isEmpty || trimmedCron.isEmpty) return false;
    final Map<String, Object?> resp = await _rpc.call(
      'task.schedule.upsert',
      <String, Object?>{
        if (id != null) 'id': id,
        'proj_id': projId,
        'bot_id': botId,
        'expr': trimmedCron,
        'prompt': trimmedName,
        'enabled': enabled,
      },
      linkId: BfRpcIds.taskScheduleUpsert,
    );
    if (!mounted || !_isTasksRpcSuccess(resp)) return false;
    final int resolvedId = id ??
        (readWireInt(resp['id'] ?? resp['schedule_id']) ?? ++_localScheduleSeq);
    final PortableScheduleItem nextItem = PortableScheduleItem(
      id: resolvedId,
      name: trimmedName,
      cronExpr: trimmedCron,
      botName: botName,
      enabled: enabled,
      projId: projId,
      botId: botId,
    );
    final bool exists =
        state.schedules.any((PortableScheduleItem s) => s.id == resolvedId);
    final List<PortableScheduleItem> nextList = exists
        ? state.schedules
            .map((PortableScheduleItem s) => s.id == resolvedId ? nextItem : s)
            .toList()
        : <PortableScheduleItem>[nextItem, ...state.schedules];
    state = state.copyWith(schedules: nextList);
    return true;
  }

  Future<bool> deleteSchedule(int scheduleId) async {
    final Map<String, Object?> resp = await _rpc.call(
      'task.schedule.delete',
      <String, Object?>{'id': scheduleId},
      linkId: BfRpcIds.taskScheduleDelete,
    );
    if (!mounted || !_isTasksRpcSuccess(resp)) return false;
    state = state.copyWith(
      schedules: state.schedules
          .where((PortableScheduleItem s) => s.id != scheduleId)
          .toList(),
    );
    return true;
  }
}

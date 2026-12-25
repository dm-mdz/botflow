import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/bot_dynamic_memory_view.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';

import 'support/test_fixtures.dart';

class _SpyTaskTotalsRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  Future<Map<String, Object?>> Function(Map<String, Object?> params)? onTaskList;

  List<Map<String, Object?>> taskListCallsForBot(int botId) => calls
      .where(
        (Map<String, Object?> c) =>
            c['method'] == 'task.list' &&
            (c['params'] as Map<String, Object?>)['assignee_bot_id'] == botId,
      )
      .toList();

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'params': Map<String, Object?>.from(params),
      'linkId': linkId,
    });
    if (method == 'task.list' && onTaskList != null) {
      return onTaskList!(params);
    }
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      const <String, Object?>{'ok': true};
}

Map<String, Object?> _projectBoardResp() => <String, Object?>{
      'ok': true,
      'total_count': 993,
      'active_count': 61,
      'done_total_count': 932,
      'done_returned': 20,
      'has_more_done': true,
      'counts_by_status': <String, int>{
        'todo': 10,
        'doing': 20,
        'review': 15,
        'blocked': 16,
        'done': 932,
      },
      'items': <Object?>[
        // Capped board slice contains only 2 done + 5 active tasks for bot 102 (2/7 if truncated).
        for (int i = 1; i <= 5; i += 1)
          <String, Object?>{
            'id': 1000 + i,
            'proj_id': 1,
            'assignee_bot_id': 102,
            'title': 'Bot102 Active #$i',
            'status': 'IN_PROGRESS',
          },
        for (int i = 1; i <= 2; i += 1)
          <String, Object?>{
            'id': 2000 + i,
            'proj_id': 1,
            'assignee_bot_id': 102,
            'title': 'Bot102 Done #$i',
            'status': 'ACCEPTED',
          },
        <String, Object?>{
          'id': 3001,
          'proj_id': 1,
          'assignee_bot_id': 101,
          'title': 'Director Project Task',
          'status': 'TODO',
        },
      ],
    };

Map<String, Object?> _loadMoreDonePageResp() => <String, Object?>{
      'ok': true,
      'has_more': true,
      'has_more_done': true,
      'items': <Object?>[
        for (int i = 3; i <= 10; i += 1)
          <String, Object?>{
            'id': 2000 + i,
            'proj_id': 1,
            'assignee_bot_id': 102,
            'title': 'Bot102 Done #$i',
            'status': 'ACCEPTED',
          },
      ],
    };

Map<String, Object?> _bot102PlanResp({int done = 144, int total = 149}) =>
    <String, Object?>{
      'ok': true,
      'total_count': total,
      'active_count': total - done,
      'done_total_count': done,
      'done_returned': 20,
      'has_more_done': true,
      'counts_by_status': <String, int>{
        'doing': total - done,
        'done': done,
      },
      'items': <Object?>[
        <String, Object?>{
          'id': 1001,
          'proj_id': 1,
          'assignee_bot_id': 102,
          'title': 'Bot102 Active #1',
          'status': 'IN_PROGRESS',
        },
        <String, Object?>{
          'id': 2001,
          'proj_id': 1,
          'assignee_bot_id': 102,
          'title': 'Bot102 Done #1',
          'status': 'ACCEPTED',
        },
      ],
    };

void main() {
  group('[Train-3 R2 Mobile Parity] BotDynamicMemoryView authoritative SQL task totals', () {
    test('loadBotTaskPlan is single-flight and isolates per-bot cache from project tasks & projectSummary', () async {
      final Completer<Map<String, Object?>> gate = Completer<Map<String, Object?>>();
      final _SpyTaskTotalsRpc rpc = _SpyTaskTotalsRpc()
        ..onTaskList = (Map<String, Object?> params) async {
          if (params['assignee_bot_id'] == 102) {
            return gate.future;
          }
          return _projectBoardResp();
        };
      final TodosTasksNotifier notifier =
          TodosTasksNotifier(const TodosTasksState.empty(), rpc: rpc);
      addTearDown(notifier.dispose);

      await notifier.loadTasks(projId: 1);
      final int initialTaskCount = notifier.state.tasks.length;
      expect(notifier.state.projectSummaryFor(1)?.doneTotalCount, equals(932));
      expect(notifier.state.projectSummaryFor(1)?.totalCount, equals(993));

      // Fire two concurrent per-bot fetches -> single-flight coalesces to 1 RPC.
      final Future<BotFormalTaskPlan?> f1 =
          notifier.loadBotTaskPlan(projId: 1, botId: 102);
      final Future<BotFormalTaskPlan?> f2 =
          notifier.loadBotTaskPlan(projId: 1, botId: 102);
      expect(rpc.taskListCallsForBot(102), hasLength(1));
      final Map<String, Object?> req =
          rpc.taskListCallsForBot(102).first['params']! as Map<String, Object?>;
      expect(req['proj_id'], equals(1));
      expect(req['assignee_bot_id'], equals(102));
      expect(req['compact'], isTrue);
      expect(req['done_limit'], equals(20));
      expect(rpc.taskListCallsForBot(102).first['linkId'], equals(BfRpcIds.taskList));

      gate.complete(_bot102PlanResp());
      final List<BotFormalTaskPlan?> res = await Future.wait(<Future<BotFormalTaskPlan?>>[f1, f2]);
      expect(res[0]?.summary.doneTotalCount, equals(144));
      expect(res[0]?.summary.totalCount, equals(149));
      expect(res[1]?.summary.doneTotalCount, equals(144));

      // Per-bot fetch MUST NOT overwrite project-wide tasks or projectSummary.
      expect(notifier.state.tasks.length, equals(initialTaskCount));
      expect(notifier.state.projectSummaryFor(1)?.doneTotalCount, equals(932));
      expect(notifier.state.projectSummaryFor(1)?.totalCount, equals(993));
      expect(notifier.state.doneTotalByProj[1], equals(932));
    });

    test('loadBotTaskPlan(force: true) bypasses stale in-flight Future and late older response never overwrites newer forced response', () async {
      final Completer<Map<String, Object?>> staleReq = Completer<Map<String, Object?>>();
      final Completer<Map<String, Object?>> forcedReq = Completer<Map<String, Object?>>();
      int botCalls = 0;
      final _SpyTaskTotalsRpc rpc = _SpyTaskTotalsRpc()
        ..onTaskList = (Map<String, Object?> params) async {
          if (params['assignee_bot_id'] == 102) {
            botCalls += 1;
            return botCalls == 1 ? staleReq.future : forcedReq.future;
          }
          return _projectBoardResp();
        };
      final TodosTasksNotifier notifier =
          TodosTasksNotifier(const TodosTasksState.empty(), rpc: rpc);
      addTearDown(notifier.dispose);

      // Start first (stale) request, then immediately call force: true while first is still in flight.
      final Future<BotFormalTaskPlan?> fStale =
          notifier.loadBotTaskPlan(projId: 1, botId: 102);
      final Future<BotFormalTaskPlan?> fForced =
          notifier.loadBotTaskPlan(projId: 1, botId: 102, force: true);
      expect(rpc.taskListCallsForBot(102), hasLength(2));

      // Non-forced coalesced call during forced in-flight MUST reuse forced Future (still 2 calls).
      final Future<BotFormalTaskPlan?> fCoalesced =
          notifier.loadBotTaskPlan(projId: 1, botId: 102);
      expect(rpc.taskListCallsForBot(102), hasLength(2));

      // Newer forced response resolves FIRST (145/149).
      forcedReq.complete(_bot102PlanResp(done: 145, total: 149));
      final BotFormalTaskPlan? forcedRes = await fForced;
      final BotFormalTaskPlan? coalescedRes = await fCoalesced;
      expect(forcedRes?.summary.doneTotalCount, equals(145));
      expect(coalescedRes?.summary.doneTotalCount, equals(145));
      expect(notifier.state.botTaskPlanFor(1, 102)?.summary.doneTotalCount, equals(145));

      // Older stale response resolves LATE (140/149) -> MUST be dropped and NEVER overwrite 145/149.
      staleReq.complete(_bot102PlanResp(done: 140, total: 149));
      await fStale;
      expect(notifier.state.botTaskPlanFor(1, 102)?.summary.doneTotalCount, equals(145));
      expect(notifier.state.botTaskPlanFor(1, 102)?.summary.totalCount, equals(149));
    });

    test('loadBotTaskPlan starts fresh RPC when taskMutationEpoch advances while earlier request is in flight', () async {
      final Completer<Map<String, Object?>> oldEpochReq = Completer<Map<String, Object?>>();
      final Completer<Map<String, Object?>> newEpochReq = Completer<Map<String, Object?>>();
      int botCalls = 0;
      final _SpyTaskTotalsRpc rpc = _SpyTaskTotalsRpc()
        ..onTaskList = (Map<String, Object?> params) async {
          if (params['assignee_bot_id'] == 102) {
            botCalls += 1;
            return botCalls == 1 ? oldEpochReq.future : newEpochReq.future;
          }
          return _projectBoardResp();
        };
      final TodosTasksNotifier notifier =
          TodosTasksNotifier(const TodosTasksState.empty(), rpc: rpc);
      addTearDown(notifier.dispose);

      final Future<BotFormalTaskPlan?> fOld =
          notifier.loadBotTaskPlan(projId: 1, botId: 102);
      expect(rpc.taskListCallsForBot(102), hasLength(1));

      // Real task mutation bumps taskMutationEpoch while fOld is still in flight.
      await notifier.acceptTask(1001);
      final Future<BotFormalTaskPlan?> fNew =
          notifier.loadBotTaskPlan(projId: 1, botId: 102);
      expect(rpc.taskListCallsForBot(102), hasLength(2));

      // Resolve old request first -> must NOT clear newer in-flight slot or clobber state.
      oldEpochReq.complete(_bot102PlanResp(done: 144, total: 149));
      await fOld;
      expect(notifier.state.botTaskPlanFor(1, 102), isNull);

      // Another non-forced call at new epoch still coalesces onto the preserved fNew slot!
      final Future<BotFormalTaskPlan?> fNewDup =
          notifier.loadBotTaskPlan(projId: 1, botId: 102);
      expect(rpc.taskListCallsForBot(102), hasLength(2));

      newEpochReq.complete(_bot102PlanResp(done: 145, total: 149));
      await Future.wait(<Future<BotFormalTaskPlan?>>[fNew, fNewDup]);
      expect(notifier.state.botTaskPlanFor(1, 102)?.summary.doneTotalCount, equals(145));
    });

    testWidgets(
      'non-Director displays exact per-bot 144/149 invariant across Home loadMoreDone and refreshes on real task mutation',
      (WidgetTester tester) async {
        int botDone = 144;
        final _SpyTaskTotalsRpc rpc = _SpyTaskTotalsRpc()
          ..onTaskList = (Map<String, Object?> params) async {
            if (params['assignee_bot_id'] == 102) {
              return _bot102PlanResp(done: botDone, total: 149);
            }
            if (params['status'] == 'ACCEPTED') {
              return _loadMoreDonePageResp();
            }
            return _projectBoardResp();
          };

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        await container.read(todosTasksProvider.notifier).loadTasks(projId: 1);
        final BotItem workerBot = container.read(workspaceProvider).botById(102)!;

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(body: BotDynamicMemoryView(bot: workerBot)),
            ),
          ),
        );
        await tester.pumpAndSettle();

        expect(find.text('正式任务计划 (144/149)'), findsOneWidget);
        expect(find.text('正式任务计划 (2/7)'), findsNothing);
        expect(rpc.taskListCallsForBot(102), hasLength(1));

        // Simulate Home Done Load More appending 8 more bot-102 done items (would drift 2/7 -> 10/15 if buggy).
        await container.read(todosTasksProvider.notifier).loadTasks(
              projId: 1,
              status: 'ACCEPTED',
              limit: 20,
              offset: 20,
              append: true,
            );
        await tester.pumpAndSettle();

        expect(find.text('正式任务计划 (144/149)'), findsOneWidget);
        expect(find.text('正式任务计划 (10/15)'), findsNothing);
        expect(rpc.taskListCallsForBot(102), hasLength(1));
        expect(
          container.read(todosTasksProvider).projectSummaryFor(1)?.doneTotalCount,
          equals(932),
        );
        expect(
          container.read(todosTasksProvider).projectSummaryFor(1)?.totalCount,
          equals(993),
        );

        // Real task mutation (acceptTask) MUST trigger fresh per-bot fetch and update totals.
        botDone = 145;
        await container.read(todosTasksProvider.notifier).acceptTask(1001);
        await tester.pumpAndSettle();

        expect(rpc.taskListCallsForBot(102), hasLength(2));
        expect(find.text('正式任务计划 (145/149)'), findsOneWidget);
      },
    );

    testWidgets(
      'Director displays authoritative projectSummary 932/993 invariant across Home loadMoreDone without per-bot RPC',
      (WidgetTester tester) async {
        final _SpyTaskTotalsRpc rpc = _SpyTaskTotalsRpc()
          ..onTaskList = (Map<String, Object?> params) async {
            if (params['status'] == 'ACCEPTED') {
              return _loadMoreDonePageResp();
            }
            return _projectBoardResp();
          };

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        await container.read(todosTasksProvider.notifier).loadTasks(projId: 1);
        final BotItem directorBot = container.read(workspaceProvider).botById(101)!;
        expect(directorBot.isManager, isTrue);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(body: BotDynamicMemoryView(bot: directorBot)),
            ),
          ),
        );
        await tester.pumpAndSettle();

        expect(find.text('正式任务计划 (932/993)'), findsOneWidget);
        expect(rpc.taskListCallsForBot(101), isEmpty);

        // Home Done Load More MUST NOT drift Director totals from 932/993.
        await container.read(todosTasksProvider.notifier).loadTasks(
              projId: 1,
              status: 'ACCEPTED',
              limit: 20,
              offset: 20,
              append: true,
            );
        await tester.pumpAndSettle();

        expect(find.text('正式任务计划 (932/993)'), findsOneWidget);
        expect(rpc.taskListCallsForBot(101), isEmpty);
      },
    );

    testWidgets(
      'non-Director with per-bot total < 2 falls back to authoritative projectSummary 932/993',
      (WidgetTester tester) async {
        final _SpyTaskTotalsRpc rpc = _SpyTaskTotalsRpc()
          ..onTaskList = (Map<String, Object?> params) async {
            if (params['assignee_bot_id'] == 103) {
              return const <String, Object?>{
                'ok': true,
                'total_count': 1,
                'active_count': 1,
                'done_total_count': 0,
                'items': <Object?>[
                  <String, Object?>{
                    'id': 4001,
                    'proj_id': 1,
                    'assignee_bot_id': 103,
                    'title': 'Single QA Task',
                    'status': 'TODO',
                  },
                ],
              };
            }
            return _projectBoardResp();
          };

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        await container.read(todosTasksProvider.notifier).loadTasks(projId: 1);
        final BotItem qaBot = container.read(workspaceProvider).botById(103)!;

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(body: BotDynamicMemoryView(bot: qaBot)),
            ),
          ),
        );
        await tester.pumpAndSettle();

        expect(rpc.taskListCallsForBot(103), hasLength(1));
        expect(find.text('正式任务计划 (932/993)'), findsOneWidget);
      },
    );
  });
}

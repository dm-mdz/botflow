// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/usage_trend_sub_view.dart';
import 'support/test_fixtures.dart';

class _T4d2UsageAndDomainRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  Future<Map<String, Object?>> Function(Map<String, Object?> params)? onUsage;
  Future<Map<String, Object?>> Function(Map<String, Object?> params)? onBudget;
  Future<Map<String, Object?>> Function(Map<String, Object?> params)? onTaskList;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'linkId': linkId,
      'params': Map<String, Object?>.from(params),
    });
    if (method == 'acct.usage.query' && onUsage != null) {
      return onUsage!(params);
    }
    if (method == 'acct.budget.get' && onBudget != null) {
      return onBudget!(params);
    }
    if (method == 'task.list' && onTaskList != null) {
      return onTaskList!(params);
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      <String, Object?>{'ok': true};
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-717: Portable 4-subdomain split (SSOT, zero cross-domain rebuilds)', () {
    testWidgets('mutating usage/approvals/tasks/botPlan triggers 0 cross-domain rebuilds',
        (WidgetTester tester) async {
      final _T4d2UsageAndDomainRpc rpc = _T4d2UsageAndDomainRpc();
      rpc.onUsage = (_) async => <String, Object?>{
            'by_vendor': <Object?>[
              <String, Object?>{
                'vendor': 'claude',
                'input_tokens': 5000,
                'output_tokens': 2500,
                'cache_read_tokens': 15000,
                'cost_usd': 1.25,
              },
            ],
            'daily_buckets': <Object?>[
              <String, Object?>{
                'date': '2026-12-23',
                'input_tokens': 5000,
                'output_tokens': 2500,
                'cache_read_tokens': 15000,
                'cost_usd': 1.25,
                'turns': 3,
              },
            ],
          };
      rpc.onBudget = (_) async => <String, Object?>{
            'ok': true,
            'enabled': true,
            'warn_usd': 10.0,
            'block_usd': 20.0,
          };
      rpc.onTaskList = (Map<String, Object?> params) async => <String, Object?>{
            'ok': true,
            'items': <Object?>[
              <String, Object?>{
                'id': params.containsKey('assignee_bot_id') ? 901 : 801,
                'proj_id': 1,
                'assignee_bot_id': 101,
                'title': 'Domain Split Verification',
                'status': 'IN_PROGRESS',
              },
            ],
            'total_count': 1,
            'active_count': 1,
            'done_total_count': 0,
          };

      const TodosTasksState seed = TodosTasksState(
        todos: <ApprovalTodoItem>[
          ApprovalTodoItem(
            todoId: 'todo-iso-1',
            projId: 1,
            convId: 101,
            botName: '研发',
            kind: 'tool_exec',
            title: 'Run tests',
            detail: 'flutter test',
            createdAtLabel: '刚刚',
          ),
        ],
        tasks: <PortableTaskItem>[],
        schedules: <PortableScheduleItem>[],
        vaultItems: <VaultMetadataItem>[],
        usageBuckets: <UsageBucketSummary>[],
      );

      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          ...buildTestFixtureOverrides(rpcClient: rpc),
          todosTasksProvider.overrideWith((Ref ref) => TodosTasksNotifier(seed, rpc: rpc)),
        ],
      );
      addTearDown(container.dispose);

      int approvalsBuilds = 0;
      int tasksBuilds = 0;
      int usageBuilds = 0;
      int botPlanBuilds = 0;

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: Column(
                children: <Widget>[
                  Consumer(
                    builder: (_, WidgetRef ref, __) {
                      approvalsBuilds += 1;
                      final ApprovalsState a = ref.watch(approvalsProvider);
                      return Text('A:${a.todos.length}:${a.selectedTodoIds.length}');
                    },
                  ),
                  Consumer(
                    builder: (_, WidgetRef ref, __) {
                      tasksBuilds += 1;
                      final TasksScheduleState t = ref.watch(tasksScheduleProvider);
                      return Text('T:${t.tasks.length}');
                    },
                  ),
                  Consumer(
                    builder: (_, WidgetRef ref, __) {
                      usageBuilds += 1;
                      final UsageState u = ref.watch(usageProvider);
                      return Text('U:${u.selectedUsageRange}:${u.totalRangeTokens}');
                    },
                  ),
                  Consumer(
                    builder: (_, WidgetRef ref, __) {
                      botPlanBuilds += 1;
                      final BotPlanState b = ref.watch(botPlanProvider);
                      return Text('B:${b.botTaskPlanByKey.length}');
                    },
                  ),
                ],
              ),
            ),
          ),
        ),
      );
      expect(approvalsBuilds, equals(1));
      expect(tasksBuilds, equals(1));
      expect(usageBuilds, equals(1));
      expect(botPlanBuilds, equals(1));

      // 1. Mutate usageProvider ONLY -> 0 rebuilds on approvals, tasks, botPlan!
      await container.read(usageProvider.notifier).selectUsageRange('30d');
      await tester.pump();
      expect(usageBuilds, greaterThan(1));
      expect(approvalsBuilds, equals(1));
      expect(tasksBuilds, equals(1));
      expect(botPlanBuilds, equals(1));
      expect(container.read(todosTasksProvider).selectedUsageRange, equals('30d'));

      // 2. Mutate approvalsProvider ONLY -> 0 rebuilds on tasks, usage, botPlan!
      final int usageAfterStep1 = usageBuilds;
      container.read(approvalsProvider.notifier).toggleSelectTodo('todo-iso-1');
      await tester.pump();
      expect(approvalsBuilds, equals(2));
      expect(tasksBuilds, equals(1));
      expect(usageBuilds, equals(usageAfterStep1));
      expect(botPlanBuilds, equals(1));
      expect(container.read(todosTasksProvider).selectedTodoIds, contains('todo-iso-1'));

      // 3. Mutate tasksScheduleProvider ONLY -> 0 rebuilds on approvals, usage, botPlan!
      await container.read(tasksScheduleProvider.notifier).loadTasks(projId: 1);
      await tester.pump();
      expect(tasksBuilds, equals(2));
      expect(approvalsBuilds, equals(2));
      expect(usageBuilds, equals(usageAfterStep1));
      expect(botPlanBuilds, equals(1));
      expect(container.read(todosTasksProvider).tasks.length, equals(1));

      // 4. Mutate botPlanProvider ONLY -> 0 rebuilds on approvals, tasks, usage!
      await container.read(botPlanProvider.notifier).loadBotTaskPlan(projId: 1, botId: 101);
      await tester.pump();
      expect(botPlanBuilds, equals(2));
      expect(approvalsBuilds, equals(2));
      expect(tasksBuilds, equals(2));
      expect(usageBuilds, equals(usageAfterStep1));
      expect(container.read(todosTasksProvider).botTaskPlanFor(1, 101), isNotNull);
    });
  });

  group('BF-702: Real 4876 budget, zero fake cost*2/\$20, 4 rankings, sampled badge & 24h hourly', () {
    test('parseUsageRangeDetailed never synthesizes fake cost*2 or \$20 dailyBudgetUsd and computes 24h + 4 rankings', () {
      final DateTime now = DateTime(2026, 12, 23, 15, 0);
      final int hour9Ms = DateTime(2026, 12, 23, 9, 15).millisecondsSinceEpoch;
      final int hour14Ms = DateTime(2026, 12, 23, 14, 30).millisecondsSinceEpoch;

      final parsed = parseUsageRangeDetailed(
        <String, Object?>{
          'summary': <String, Object?>{
            'row_count': 750,
            'input_tokens': 100000,
            'output_tokens': 50000,
            'cache_read_tokens': 400000,
            'cost_usd': 12.5,
          },
          'by_vendor': <Object?>[
            <String, Object?>{
              'vendor': 'claude',
              'input_tokens': 100000,
              'output_tokens': 50000,
              'cache_read_tokens': 400000,
              'cost_usd': 12.5,
            },
          ],
          'daily_buckets': <Object?>[
            <String, Object?>{
              'date': '2026-12-23',
              'input_tokens': 100000,
              'output_tokens': 50000,
              'cache_read_tokens': 400000,
              'cost_usd': 12.5,
              'turns': 750,
            },
          ],
          'turns': <Object?>[
            <String, Object?>{
              'proj_id': 1,
              'bot_id': 101,
              'vendor': 'claude',
              'model': 'claude-sonnet-4-5',
              'input_tokens': 60000,
              'output_tokens': 30000,
              'cache_read_tokens': 300000,
              'cost_usd': 8.0,
              'created_ms': hour9Ms,
            },
            <String, Object?>{
              'proj_id': 2,
              'bot_id': 102,
              'vendor': 'codex',
              'model': 'gpt-5.4',
              'input_tokens': 40000,
              'output_tokens': 20000,
              'cache_read_tokens': 100000,
              'cost_usd': 4.5,
              'created_ms': hour14Ms,
            },
          ],
        },
        range: '1d',
        now: now,
      );

      expect(parsed, isNotNull);
      // Zero fake cost*2 or $20 budget synthesis!
      for (final UsageBucketSummary b in parsed!.buckets) {
        expect(b.dailyBudgetUsd, equals(0.0));
      }
      expect(parsed.isSampled, isTrue);
      expect(parsed.totalTurnCount, equals(750));
      expect(parsed.sampledTurnCount, equals(2));
      expect(parsed.hourlyPoints.length, equals(24));
      expect(parsed.hourlyPoints[9].tokens, equals(390000));
      expect(parsed.hourlyPoints[14].tokens, equals(160000));

      final List<UsageDestinationRankItem> projRanks = buildDestinationRankings(
        dim: 'project',
        vendorBuckets: parsed.buckets,
        turns: parsed.turns,
        projectNames: const <int, String>{1: '主工程', 2: '伴侣端'},
      );
      expect(projRanks.first.label, equals('主工程'));
      expect(projRanks.length, equals(2));

      final List<UsageDestinationRankItem> botRanks = buildDestinationRankings(
        dim: 'bot',
        vendorBuckets: parsed.buckets,
        turns: parsed.turns,
        botNames: const <int, String>{101: '架构师', 102: '研发'},
      );
      expect(botRanks.first.label, equals('架构师'));

      final List<UsageDestinationRankItem> modelRanks = buildDestinationRankings(
        dim: 'model',
        vendorBuckets: parsed.buckets,
        turns: parsed.turns,
      );
      expect(modelRanks.first.label, equals('claude-sonnet-4-5'));
    });

    testWidgets(
      'UsageTrendSubView renders 4876 enabled, disabled, RPC error+retry, 4 rankings, sampled badge & 1d 24h hourly',
      (WidgetTester tester) async {
        final _T4d2UsageAndDomainRpc rpc = _T4d2UsageAndDomainRpc();
        final DateTime now = DateTime.now();
        final String todayIso =
            '${now.year.toString().padLeft(4, '0')}-${now.month.toString().padLeft(2, '0')}-${now.day.toString().padLeft(2, '0')}';
        final int todayHourMs =
            DateTime(now.year, now.month, now.day, 10, 15).millisecondsSinceEpoch;

        bool failBudget = false;
        bool budgetEnabled = true;

        rpc.onBudget = (_) async {
          if (failBudget) {
            return <String, Object?>{'ok': false, 'error': 'budget_timeout'};
          }
          if (!budgetEnabled) {
            return <String, Object?>{'ok': true, 'enabled': false, 'warn_usd': 0.0, 'block_usd': 0.0};
          }
          return <String, Object?>{
            'ok': true,
            'scope_type': 'global',
            'period': 'daily',
            'warn_usd': 10.0,
            'block_usd': 25.0,
            'enabled': true,
          };
        };

        rpc.onUsage = (_) async => <String, Object?>{
              'summary': <String, Object?>{
                'row_count': 620,
                'input_tokens': 200000,
                'output_tokens': 100000,
                'cache_read_tokens': 1700000,
                'cost_usd': 5.0,
              },
              'by_vendor': <Object?>[
                <String, Object?>{
                  'vendor': 'claude',
                  'input_tokens': 200000,
                  'output_tokens': 100000,
                  'cache_read_tokens': 1700000,
                  'cost_usd': 5.0,
                },
              ],
              'daily_buckets': <Object?>[
                <String, Object?>{
                  'date': todayIso,
                  'input_tokens': 200000,
                  'output_tokens': 100000,
                  'cache_read_tokens': 1700000,
                  'cost_usd': 5.0,
                  'turns': 620,
                },
              ],
              'turns': <Object?>[
                <String, Object?>{
                  'proj_id': 1,
                  'bot_id': 101,
                  'vendor': 'claude',
                  'model': 'claude-opus-4',
                  'input_tokens': 200000,
                  'output_tokens': 100000,
                  'cache_read_tokens': 1700000,
                  'cost_usd': 5.0,
                  'created_ms': todayHourMs,
                },
              ],
            };

        const WorkspaceState ws = WorkspaceState(
          projects: <ProjectItem>[
            ProjectItem(id: 1, name: 'BotFlow 核心', managerBotId: 101, stages: <ProjectStage>[]),
          ],
          groups: <BotGroupItem>[],
          bots: <BotItem>[
            BotItem(
              id: 101,
              projId: 1,
              groupId: 1,
              name: '便携研发',
              roleTitle: '研发',
              vendorId: 'claude',
              modelId: 'claude-opus-4',
              permMode: 'default',
              execDeviceId: 'dev-mac',
              bindEpoch: 1,
            ),
          ],
          conversations: <ConversationItem>[],
          selectedProjectId: 1,
          selectedBotId: 101,
          selectedConvId: 101,
        );

        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            ...buildTestFixtureOverrides(rpcClient: rpc),
            workspaceProvider.overrideWith((Ref ref) => WorkspaceNotifier(ws, rpc: rpc)),
            todosTasksProvider.overrideWith((Ref ref) => TodosTasksNotifier(const TodosTasksState.empty(), rpc: rpc)),
          ],
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(home: Scaffold(body: UsageTrendSubView())),
          ),
        );
        await tester.pumpAndSettle();

        // 1. Enabled 4876 budget bar + Hero KPI
        expect(rpc.calls.any((c) => c['method'] == 'acct.budget.get' && c['linkId'] == BfRpcIds.acctBudgetGet), isTrue);
        expect(find.byKey(const Key('usage_budget_progress_text')), findsOneWidget);
        expect(find.textContaining('\$25.00'), findsOneWidget);
        expect(find.byKey(const Key('usage_hero_total_tokens')), findsOneWidget);

        // 2. Switch leaderboard to Project -> sampled badge appears ('基于最近 500 轮明细') + real project name!
        await tester.ensureVisible(find.byKey(const Key('usage_rank_tab_project')));
        await tester.tap(find.byKey(const Key('usage_rank_tab_project')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('usage_sampled_badge')), findsOneWidget);
        expect(find.text('基于最近 500 轮明细'), findsOneWidget);
        expect(find.text('BotFlow 核心'), findsOneWidget);

        await tester.tap(find.byKey(const Key('usage_rank_tab_bot')));
        await tester.pumpAndSettle();
        expect(find.text('便携研发'), findsOneWidget);

        await tester.tap(find.byKey(const Key('usage_rank_tab_model')));
        await tester.pumpAndSettle();
        expect(find.text('claude-opus-4'), findsOneWidget);

        // 3. Switch to 1d -> 24h hourly horizontal bar chart + budget disabled state
        budgetEnabled = false;
        await tester.scrollUntilVisible(
          find.text('1 天'),
          -200,
          scrollable: find.byType(Scrollable).first,
        );
        await tester.tap(find.text('1 天'));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('usage_budget_disabled_label')), findsOneWidget);
        expect(find.text('未启用日预算预警'), findsOneWidget);
        expect(find.byKey(const Key('usage_trend_hscroll')), findsOneWidget);
        await tester.scrollUntilVisible(
          find.byKey(const Key('usage_bar_10:00')),
          200,
          scrollable: find.descendant(
            of: find.byKey(const Key('usage_trend_hscroll')),
            matching: find.byType(Scrollable),
          ),
        );
        expect(find.byKey(const Key('usage_bar_10:00')), findsOneWidget);

        // 4. Budget RPC error -> renders usage_rpc_error + retry recovers!
        failBudget = true;
        await tester.tap(find.text('30 天'));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('usage_rpc_error')), findsOneWidget);

        failBudget = false;
        budgetEnabled = true;
        await tester.tap(find.byKey(const Key('usage_rpc_retry_btn')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('usage_rpc_error')), findsNothing);
        expect(find.byKey(const Key('usage_budget_progress_text')), findsOneWidget);
        expect(tester.takeException(), isNull);
      },
    );
  });
}

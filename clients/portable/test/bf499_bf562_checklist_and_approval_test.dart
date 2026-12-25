import 'dart:convert';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/interaction_registry.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/approval_library_widgets.dart';
import 'package:botflow_portable/shared/widgets/interaction_host.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

class _Bf499SpyRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int timeoutMs = 8000,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'linkId': linkId,
      'params': Map<String, Object?>.from(params),
    });
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

void main() {
  group('BF-499: Portable review_checklist card & answerTodo answer_json passthrough', () {
    test('InteractionKinds normalizes review_checklist aliases and registers handler', () {
      expect(InteractionKinds.normalize('review_checklist'), equals(InteractionKinds.reviewChecklist));
      expect(InteractionKinds.normalize('checklist'), equals(InteractionKinds.reviewChecklist));
      expect(InteractionKinds.normalize('review_table'), equals(InteractionKinds.reviewChecklist));
      expect(InteractionKinds.normalize('review_list'), equals(InteractionKinds.reviewChecklist));
      final InteractionRegistry reg = registerBuiltinPortableInteractions(InteractionRegistry());
      expect(reg.hasHandler('review_checklist'), isTrue);
      expect(reg.hasHandler('review_table'), isTrue);
    });

    testWidgets('renders checklist card in InteractionHost, validates required items, and passes answer_json through sec.todo.answer(4610)', (WidgetTester tester) async {
      final _Bf499SpyRpc rpc = _Bf499SpyRpc();
      final ApprovalTodoItem checklistTodo = ApprovalTodoItem.fromWireMap(<String, Object?>{
        'todo_id': 'todo_chk_1',
        'proj_id': 1,
        'conv_id': 10,
        'bot_id': 2,
        'bot_name': '架构Bot',
        'kind': 'review_checklist',
        'title': 'W5 架构设计评审清单',
        'payload': <String, Object?>{
          'summary': '请逐项勾选并补充修改意见',
          'sections': <Map<String, Object?>>[
            <String, Object?>{'id': 'sec_core', 'title': '核心契约'},
          ],
          'items': <Map<String, Object?>>[
            <String, Object?>{'id': 'c1', 'section_id': 'sec_core', 'title': 'M4 防绕过核对', 'badge': 'P0', 'required': true, 'checked': false},
            <String, Object?>{'id': 'c2', 'section_id': 'sec_core', 'title': '队列四态视觉齐口', 'badge': 'P1', 'checked': false},
            <String, Object?>{'id': 'c3', 'title': '便携端 0 emoji 检查', 'checked': true},
          ],
        },
      });

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            todosTasksProvider.overrideWith(
              (Ref ref) => TodosTasksNotifier(
                TodosTasksState(
                  todos: <ApprovalTodoItem>[checklistTodo],
                  tasks: const <PortableTaskItem>[],
                  schedules: const <PortableScheduleItem>[],
                  vaultItems: const <VaultMetadataItem>[],
                  usageBuckets: const <UsageBucketSummary>[],
                ),
                rpc: rpc,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      container.read(activeInteractionOverlayProvider.notifier).state =
          InteractionRequest.fromApprovalTodo(checklistTodo);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: const Scaffold(
              body: InteractionHost(child: Center(child: Text('HOST'))),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('interaction_card_review_checklist_todo_chk_1')), findsOneWidget);
      expect(find.text('已选 1/3'), findsOneWidget);
      expect(find.byKey(const Key('checklist_required_hint_todo_chk_1')), findsOneWidget);

      // Required item c1 unchecked -> tapping submit does not fire RPC
      await tester.tap(find.byKey(const Key('checklist_submit_todo_chk_1')));
      await tester.pumpAndSettle();
      expect(rpc.calls, isEmpty);

      // Check required item c1 & add note on c2 + global note
      await tester.tap(find.byKey(const Key('checklist_check_todo_chk_1_c1')));
      await tester.pumpAndSettle();
      expect(find.text('已选 2/3'), findsOneWidget);
      expect(find.byKey(const Key('checklist_required_hint_todo_chk_1')), findsNothing);

      await tester.tap(find.byKey(const Key('checklist_note_toggle_todo_chk_1_c2')));
      await tester.pumpAndSettle();
      await tester.enterText(find.byKey(const Key('checklist_note_input_todo_chk_1_c2')), '需补充边界测试');
      await tester.enterText(find.byKey(const Key('checklist_global_note_todo_chk_1')), '核心项已确认');
      await tester.pumpAndSettle();

      // Submit once (and verify single RPC with structured answer_json)
      await tester.tap(find.byKey(const Key('checklist_submit_todo_chk_1')));
      await tester.pumpAndSettle();

      expect(rpc.calls.length, equals(1));
      final Map<String, Object?> call = rpc.calls.single;
      expect(call['method'], equals('sec.todo.answer'));
      expect(call['linkId'], equals(BfRpcIds.secTodoAnswer));
      final Map<String, Object?> params = call['params']! as Map<String, Object?>;
      expect(params['todo_id'], equals('todo_chk_1'));
      expect(params['action'], equals('allow_once'));
      expect(params['is_human'], isTrue);
      expect(params['note'], equals('核心项已确认'));
      final Map<String, Object?> receipt =
          jsonDecode(params['answer_json']! as String) as Map<String, Object?>;
      expect(receipt['kind'], equals('review_checklist'));
      expect(receipt['decision'], equals('changes_requested'));
      expect(receipt['checked_ids'], equals(<String>['c1', 'c3']));
      expect(receipt['unchecked_ids'], equals(<String>['c2']));
      expect(receipt['checked_count'], equals(2));
      expect(receipt['total_count'], equals(3));
      expect(receipt['global_note'], equals('核心项已确认'));
      final List<Object?> items = receipt['items']! as List<Object?>;
      expect((items[1]! as Map<String, Object?>)['note'], equals('需补充边界测试'));
      expect(container.read(todosTasksProvider).todos, isEmpty);
      expect(container.read(activeInteractionOverlayProvider), isNull);
    });

    testWidgets('malformed checklist payload gracefully degrades without crashing', (WidgetTester tester) async {
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(),
      );
      addTearDown(container.dispose);

      container.read(activeInteractionOverlayProvider.notifier).state =
          const InteractionRequest(
        id: 'bad_chk',
        kind: 'review_checklist',
        title: '畸形清单测试',
        detail: '{not-valid-json',
      );

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: InteractionHost(child: SizedBox())),
          ),
        ),
      );
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('checklist_fallback_bad_chk')), findsOneWidget);
      expect(tester.takeException(), isNull);
    });
  });

  group('BF-562: Portable high-risk MCP admin approval disables allow_always & batch select', () {
    test('fromWireMap parses dangerous / allow_always_disabled / admin_op: into isHighRisk & allowAlwaysGrant=false', () {
      final ApprovalTodoItem dissolve = ApprovalTodoItem.fromWireMap(<String, Object?>{
        'todo_id': 'admin_1',
        'proj_id': 1,
        'conv_id': 10,
        'kind': 'mcp_tool',
        'title': '高危管理审批：解散群聊「研发讨论群」',
        'scope_pattern': 'admin_op:botflow_chat_conv_dissolve',
        'options_json': jsonEncode(<String, Object?>{
          'dangerous': true,
          'allow_always_disabled': true,
          'danger_level': 'high',
          'summary': '解散后保留历史只读',
        }),
      });
      expect(dissolve.isHighRisk, isTrue);
      expect(dissolve.allowAlwaysDisabled, isTrue);
      expect(dissolve.allowAlwaysGrant, isFalse);
      expect(dissolve.dangerSummary, equals('解散后保留历史只读'));

      final ApprovalTodoItem normal = ApprovalTodoItem.fromWireMap(<String, Object?>{
        'todo_id': 'norm_1',
        'proj_id': 1,
        'conv_id': 10,
        'kind': 'tool_exec',
        'title': '常规工具读取',
      });
      expect(normal.isHighRisk, isFalse);
      expect(normal.allowAlwaysGrant, isTrue);
    });

    testWidgets('ApprovalInboxList & TodosTasksNotifier block allow_always and batch selection on high-risk admin todos', (WidgetTester tester) async {
      final _Bf499SpyRpc rpc = _Bf499SpyRpc();
      final ApprovalTodoItem adminTodo = ApprovalTodoItem.fromWireMap(<String, Object?>{
        'todo_id': 'admin_del_bot',
        'proj_id': 1,
        'conv_id': 10,
        'bot_name': '主控Bot',
        'kind': 'mcp_tool',
        'title': '高危管理审批：删除临时 Bot「临时调研员」',
        'options_json': jsonEncode(<String, Object?>{
          'dangerous': true,
          'allow_always_disabled': true,
          'summary': '删除后将移除该临时 Bot 实例',
        }),
      });
      final ApprovalTodoItem routineTodo = ApprovalTodoItem.fromWireMap(<String, Object?>{
        'todo_id': 'routine_1',
        'proj_id': 1,
        'conv_id': 10,
        'bot_name': '研发Bot',
        'kind': 'tool_exec',
        'title': '查看日志',
      });

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            todosTasksProvider.overrideWith(
              (Ref ref) => TodosTasksNotifier(
                TodosTasksState(
                  todos: <ApprovalTodoItem>[adminTodo, routineTodo],
                  tasks: const <PortableTaskItem>[],
                  schedules: const <PortableScheduleItem>[],
                  vaultItems: const <VaultMetadataItem>[],
                  usageBuckets: const <UsageBucketSummary>[],
                ),
                rpc: rpc,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      // Notifier strictly blocks allow_always and excludes high-risk todo from batch selection.
      final TodosTasksNotifier notifier = container.read(todosTasksProvider.notifier);
      expect(await notifier.answerTodo(todoId: 'admin_del_bot', action: 'allow_always'), isFalse);
      expect(rpc.calls, isEmpty);
      notifier.selectAllBatchableTodos();
      expect(container.read(todosTasksProvider).selectedTodoIds, equals(<String>{'routine_1'}));
      notifier.toggleSelectTodo('admin_del_bot');
      expect(container.read(todosTasksProvider).selectedTodoIds.contains('admin_del_bot'), isFalse);
      notifier.clearSelectedTodos();

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: const Scaffold(body: ApprovalInboxList()),
          ),
        ),
      );
      await tester.pumpAndSettle();

      // High-risk todo hides 总是允许 and shows explicit single-confirm hint; routine todo keeps 总是允许.
      expect(find.byKey(const Key('todo_allow_always_admin_del_bot')), findsNothing);
      expect(find.byKey(const Key('todo_highrisk_hint_admin_del_bot')), findsOneWidget);
      expect(find.byKey(const Key('todo_allow_once_admin_del_bot')), findsOneWidget);
      expect(find.byKey(const Key('todo_allow_always_routine_1')), findsOneWidget);
    });
  });
}

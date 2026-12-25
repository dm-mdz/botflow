import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/interaction_registry.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/theme/bf_theme_tokens.dart';
import 'package:botflow_portable/shared/widgets/desktop_modal_frame.dart';
import 'package:botflow_portable/shared/widgets/interaction_host.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

class _Bf746R2SpyRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  bool vaultSubmitOk = true;
  bool throwOnVaultSubmit = false;
  bool decisionAnswerOk = true;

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
    if (method == 'sec.vault.submit') {
      if (throwOnVaultSubmit) {
        throw StateError('PrimaryConnector not connected');
      }
      return <String, Object?>{'ok': vaultSubmitOk, 'vault_id': 9102};
    }
    if (method == 'task.decision.answer') {
      return <String, Object?>{'ok': decisionAnswerOk};
    }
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

ProviderContainer _makeR2Container({
  required _Bf746R2SpyRpc rpc,
  List<ApprovalTodoItem> initialTodos = const <ApprovalTodoItem>[],
}) {
  final TodosTasksNotifier tt = TodosTasksNotifier(
    buildInitialTodosTasksState().copyWith(todos: initialTodos),
    rpc: rpc,
  );
  return ProviderContainer(
    overrides: <Override>[
      ...buildTestFixtureOverrides(),
      todosTasksProvider.overrideWith((Ref ref) => tt),
      approvalsProvider.overrideWith((Ref ref) => tt.approvals),
      tasksScheduleProvider.overrideWith((Ref ref) => tt.tasksSchedule),
      usageProvider.overrideWith((Ref ref) => tt.usage),
      botPlanProvider.overrideWith((Ref ref) => tt.activeBotPlan),
    ],
  );
}

void main() {
  group('BF-746 R2 P1.1: Open vault modal live expiry/invalidation guard', () {
    testWidgets('remote todo eviction clears typed secret, shows inline error, disables submit, and sends 0 RPCs', (WidgetTester tester) async {
      final _Bf746R2SpyRpc rpc = _Bf746R2SpyRpc();
      final ProviderContainer container = _makeR2Container(rpc: rpc);
      addTearDown(container.dispose);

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

      // Push live secure_input todo and open modal.
      container.read(todosTasksProvider.notifier).applyTodoPush(<String, Object?>{
        'todo_id': 'todo_live_exp',
        'proj_id': 1,
        'conv_id': 101,
        'kind': 'secure_input',
        'title': '输入即将过期凭据',
        'status': 'pending',
      });
      await tester.pumpAndSettle();
      await tester.tap(find.byKey(const Key('interaction_secure_open_todo_live_exp')));
      await tester.pumpAndSettle();

      final Finder fieldFinder = find.byKey(const Key('interaction_secure_field_todo_live_exp'));
      await tester.enterText(fieldFinder, 'secret-before-expire');
      await tester.pumpAndSettle();
      expect(tester.widget<TextField>(fieldFinder).controller?.text, equals('secret-before-expire'));

      // Cross-device answered push evicts todo while modal is open.
      container.read(todosTasksProvider.notifier).applyTodoPush(<String, Object?>{
        'todo_id': 'todo_live_exp',
        'proj_id': 1,
        'conv_id': 101,
        'status': 'answered',
      });
      await tester.pumpAndSettle();

      // Secret field cleared, inline error shown, submit disabled, 0 sec.vault.submit calls.
      expect(tester.widget<TextField>(fieldFinder).controller?.text, isEmpty);
      expect(tester.widget<TextField>(fieldFinder).enabled, isFalse);
      expect(find.byKey(const Key('interaction_secure_error_todo_live_exp')), findsOneWidget);
      final BfModalButton submitBtn = tester.widget<BfModalButton>(
        find.byKey(const Key('interaction_secure_submit_todo_live_exp')),
      );
      expect(submitBtn.onPressed, isNull);

      await tester.tap(find.byKey(const Key('interaction_secure_submit_todo_live_exp')));
      await tester.pumpAndSettle();
      expect(rpc.calls, isEmpty);
      expect(tester.takeException(), isNull);
    });

    testWidgets('explicit test override modal without live store todo remains submittable', (WidgetTester tester) async {
      final _Bf746R2SpyRpc rpc = _Bf746R2SpyRpc();
      final ProviderContainer container = _makeR2Container(rpc: rpc);
      addTearDown(container.dispose);

      container.read(activeInteractionOverlayProvider.notifier).state =
          const InteractionRequest(
        id: 'explicit_only_vault',
        kind: InteractionKinds.secureInput,
        title: '显式弹窗测试',
      );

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
      await tester.tap(find.byKey(const Key('interaction_secure_open_explicit_only_vault')));
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('interaction_secure_error_explicit_only_vault')), findsNothing);
      await tester.enterText(
        find.byKey(const Key('interaction_secure_field_explicit_only_vault')),
        'explicit-secret',
      );
      await tester.tap(find.byKey(const Key('interaction_secure_submit_explicit_only_vault')));
      await tester.pumpAndSettle();

      expect(rpc.calls.length, equals(1));
      expect(rpc.calls.single['method'], equals('sec.vault.submit'));
      expect(find.byKey(const Key('interaction_secure_modal_explicit_only_vault')), findsNothing);
      expect(container.read(activeInteractionOverlayProvider), isNull);
    });
  });

  group('BF-746 R2 P1.2: Future<bool> vault submit keeps modal open on ok=false and disconnected StateError', () {
    testWidgets('handles ok=false and thrown StateError with 0 uncaught exceptions, then closes on ok=true retry', (WidgetTester tester) async {
      final _Bf746R2SpyRpc rpc = _Bf746R2SpyRpc();
      final ProviderContainer container = _makeR2Container(rpc: rpc);
      addTearDown(container.dispose);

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

      container.read(todosTasksProvider.notifier).applyTodoPush(<String, Object?>{
        'todo_id': 'todo_net_err',
        'proj_id': 1,
        'conv_id': 101,
        'kind': 'secure_input',
        'title': '断连重连测试',
        'status': 'pending',
      });
      await tester.pumpAndSettle();
      await tester.tap(find.byKey(const Key('interaction_secure_open_todo_net_err')));
      await tester.pumpAndSettle();

      // Case 1: ok=false keeps modal open with inline error.
      rpc.vaultSubmitOk = false;
      await tester.enterText(
        find.byKey(const Key('interaction_secure_field_todo_net_err')),
        'pw-fail-1',
      );
      await tester.tap(find.byKey(const Key('interaction_secure_submit_todo_net_err')));
      await tester.pumpAndSettle();
      expect(tester.takeException(), isNull);
      expect(find.byKey(const Key('interaction_secure_modal_todo_net_err')), findsOneWidget);
      expect(find.byKey(const Key('interaction_secure_error_todo_net_err')), findsOneWidget);

      // Case 2: Disconnected PrimaryConnector throws StateError -> caught cleanly, modal stays open.
      rpc.throwOnVaultSubmit = true;
      await tester.enterText(
        find.byKey(const Key('interaction_secure_field_todo_net_err')),
        'pw-throw-2',
      );
      await tester.tap(find.byKey(const Key('interaction_secure_submit_todo_net_err')));
      await tester.pumpAndSettle();
      expect(tester.takeException(), isNull);
      expect(find.byKey(const Key('interaction_secure_modal_todo_net_err')), findsOneWidget);
      expect(find.byKey(const Key('interaction_secure_error_todo_net_err')), findsOneWidget);

      // Case 3: Reconnected ok=true -> pops modal and clears live overlay cleanly.
      rpc.throwOnVaultSubmit = false;
      rpc.vaultSubmitOk = true;
      await tester.enterText(
        find.byKey(const Key('interaction_secure_field_todo_net_err')),
        'pw-ok-3',
      );
      await tester.tap(find.byKey(const Key('interaction_secure_submit_todo_net_err')));
      await tester.pumpAndSettle();
      expect(tester.takeException(), isNull);
      expect(find.byKey(const Key('interaction_secure_modal_todo_net_err')), findsNothing);
      expect(find.byKey(const Key('interaction_card_secure_input_todo_net_err')), findsNothing);
      expect(container.read(approvalsProvider).todos, isEmpty);
    });
  });

  group('BF-746 R2 P1.3: task_decision detail_json options & C11 decision_uid passthrough', () {
    test('ApprovalTodoItem & InteractionRequest parse decision_uid, context, and object/array options', () {
      final ApprovalTodoItem wireTodo = ApprovalTodoItem.fromWireMap(<String, Object?>{
        'todo_id': 'todo_42_abcdef01',
        'proj_id': 1,
        'conv_id': 101,
        'kind': 'task_decision',
        'title': '发布渠道决策',
        'detail_json': '{"decision_uid":"dec_abc123","context":"选择发布渠道","options":["立刻发布","延后一天"]}',
      });
      expect(wireTodo.detail, equals('选择发布渠道'));
      expect(wireTodo.payload['decision_uid'], equals('dec_abc123'));

      final InteractionRequest req = InteractionRequest.fromApprovalTodo(wireTodo);
      expect(req.decisionUid, equals('dec_abc123'));
      expect(req.options, equals(<String>['立刻发布', '延后一天']));

      final ApprovalTodoItem mapOptsTodo = ApprovalTodoItem.fromWireMap(<String, Object?>{
        'todo_id': 'todo_99_xyz',
        'kind': 'decision',
        'title': '对象选项解析',
        'options_json': '[{"label":"选项甲"},{"title":"选项乙"},{"value":"选项丙"}]',
      });
      expect(
        InteractionRequest.fromApprovalTodo(mapOptsTodo).options,
        equals(<String>['选项甲', '选项乙', '选项丙']),
      );

      final InteractionRequest fromPending = InteractionRequest.fromPendingDecision(
        const PendingDecisionItem(
          id: 'dec_uid_only',
          projId: 1,
          title: '待确认',
          prompt: '内容',
          options: <String>['A', 'B'],
          botName: '管理 Bot',
        ),
      );
      expect(fromPending.decisionUid, equals('dec_uid_only'));
    });

    testWidgets('C11 wire task_decision renders real options, sends decision_uid with NO bogus numeric id, and evicts cleanly', (WidgetTester tester) async {
      final _Bf746R2SpyRpc rpc = _Bf746R2SpyRpc();
      final ProviderContainer container = _makeR2Container(rpc: rpc);
      addTearDown(container.dispose);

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

      container.read(todosTasksProvider.notifier).applyTodoPush(<String, Object?>{
        'todo_id': 'todo_42_abcdef01',
        'proj_id': 1,
        'conv_id': 101,
        'bot_name': '发布 Bot',
        'kind': 'task_decision',
        'title': '发布渠道决策',
        'detail_json': '{"decision_uid":"dec_abc123","context":"选择发布渠道","options":["立刻发布","延后一天"]}',
        'status': 'pending',
      });
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('interaction_card_task_decision_todo_42_abcdef01')), findsOneWidget);
      expect(find.text('选择发布渠道'), findsOneWidget);
      expect(find.text('立刻发布'), findsOneWidget);
      expect(find.text('延后一天'), findsOneWidget);
      expect(find.text('确认推进'), findsNothing);
      expect(find.text('暂缓'), findsNothing);

      await tester.tap(find.text('延后一天'));
      await tester.pumpAndSettle();

      expect(rpc.calls.length, equals(1));
      final Map<String, Object?> call = rpc.calls.single;
      expect(call['method'], equals('task.decision.answer'));
      expect(call['linkId'], equals(BfRpcIds.taskDecisionAnswer));
      final Map<String, Object?> params = call['params']! as Map<String, Object?>;
      expect(params['decision_uid'], equals('dec_abc123'));
      expect(params['opt'], equals('延后一天'));
      expect(params.containsKey('id'), isFalse);

      expect(container.read(approvalsProvider).todos, isEmpty);
      expect(find.byKey(const Key('interaction_card_task_decision_todo_42_abcdef01')), findsNothing);
      expect(tester.takeException(), isNull);
    });
  });
}

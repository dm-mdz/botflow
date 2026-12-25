import 'package:botflow_portable/layouts/adaptive_shell.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/interaction_overlay_selector.dart';
import 'package:botflow_portable/shared/state/interaction_registry.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/theme/bf_theme_tokens.dart';
import 'package:botflow_portable/shared/widgets/interaction_host.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

class _Bf746SpyRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  bool vaultSubmitOk = true;
  List<Map<String, Object?>> todoListRows = <Map<String, Object?>>[];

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
      return <String, Object?>{'ok': vaultSubmitOk, 'vault_id': 9001};
    }
    if (method == 'sec.todo.list') {
      return <String, Object?>{'ok': true, 'items': todoListRows};
    }
    if (method == 'task.decision.list') {
      return <String, Object?>{'ok': true, 'decisions': const <Object?>[]};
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

ApprovalTodoItem _todo({
  required String id,
  required String kind,
  int convId = 101,
  String title = '测试待办',
  String detail = '测试详情',
}) {
  return ApprovalTodoItem(
    todoId: id,
    projId: 1,
    convId: convId,
    botName: '助手 Bot',
    kind: kind,
    title: title,
    detail: detail,
    createdAtLabel: '刚刚',
  );
}

ProviderContainer _makeContainer({
  required _Bf746SpyRpc rpc,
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
  group('BF-746: ApprovalTodoItem.isSecureStore & selectPendingInteractionOverlay', () {
    test('isSecureStore matches secure_store, secure_input, and vault_input case-insensitively', () {
      for (final String k in const <String>[
        'secure_store',
        'secure_input',
        'vault_input',
        ' SECURE_INPUT ',
        'Vault_Input',
      ]) {
        final ApprovalTodoItem item = _todo(id: 'id_$k', kind: k);
        expect(item.isSecureStore, isTrue, reason: 'kind=$k');
        expect(item.allowDirectApprove, isFalse, reason: 'kind=$k');
        expect(item.allowAlwaysGrant, isFalse, reason: 'kind=$k');
      }
      final ApprovalTodoItem normal = _todo(id: 'id_tool', kind: 'tool_exec');
      expect(normal.isSecureStore, isFalse);
      expect(normal.allowDirectApprove, isTrue);
    });

    test('selectPendingInteractionOverlay enforces priority, conv tie-break, suppression, and skip rules', () {
      final InteractionRegistry registry =
          registerBuiltinPortableInteractions(InteractionRegistry());

      final ApprovalsState mixed = ApprovalsState(
        todos: <ApprovalTodoItem>[
          _todo(id: 't_empty_kind', kind: ''),
          _todo(id: '', kind: 'secure_input'),
          _todo(id: 't_unknown', kind: 'unknown_future_kind'),
          _todo(id: 't_perm', kind: 'tool_exec', convId: 101),
          _todo(id: 't_takeover', kind: 'takeover', convId: 101),
          _todo(id: 't_sec_other', kind: 'secure_input', convId: 202),
          _todo(id: 't_sec_conv', kind: 'secure_input', convId: 101),
        ],
      );

      // secure_input (100) beats takeover (95) and acp_perm (85); conv tie-break picks conv 101.
      final InteractionRequest? top = selectPendingInteractionOverlay(
        approvals: mixed,
        registry: registry,
        dismissedIds: const <String>{},
        activeTabIndex: 0,
        fullScreenConvId: 101,
      );
      expect(top?.id, equals('t_sec_conv'));
      expect(top?.kind, equals(InteractionKinds.secureInput));

      // Dismissing both secure_input todos surfaces takeover (95) before tool_exec (85).
      final InteractionRequest? next = selectPendingInteractionOverlay(
        approvals: mixed,
        registry: registry,
        dismissedIds: const <String>{'t_sec_conv', 't_sec_other'},
        activeTabIndex: 0,
        fullScreenConvId: 101,
      );
      expect(next?.id, equals('t_takeover'));

      // Approvals tab (tab==1) suppresses overlay when not inside fullscreen chat.
      expect(
        selectPendingInteractionOverlay(
          approvals: mixed,
          registry: registry,
          dismissedIds: const <String>{},
          activeTabIndex: 1,
          fullScreenConvId: null,
        ),
        isNull,
      );

      // Inside fullscreen chat even when underlying tab index is 1, overlay still surfaces.
      expect(
        selectPendingInteractionOverlay(
          approvals: mixed,
          registry: registry,
          dismissedIds: const <String>{},
          activeTabIndex: 1,
          fullScreenConvId: 101,
        )?.id,
        equals('t_sec_conv'),
      );

      // Remote takeover active suppresses floating overlay.
      expect(
        selectPendingInteractionOverlay(
          approvals: mixed,
          registry: registry,
          dismissedIds: const <String>{},
          activeTabIndex: 0,
          fullScreenConvId: 101,
          remoteTakeoverActive: true,
        ),
        isNull,
      );

      // Only unregistered / empty kinds yield null.
      expect(
        selectPendingInteractionOverlay(
          approvals: ApprovalsState(
            todos: <ApprovalTodoItem>[
              _todo(id: 'u1', kind: 'unknown_future_kind'),
              _todo(id: 'u2', kind: '   '),
              _todo(id: '   ', kind: 'secure_input'),
            ],
          ),
          registry: registry,
          dismissedIds: const <String>{},
          activeTabIndex: 0,
          fullScreenConvId: null,
        ),
        isNull,
      );
    });
  });

  group('BF-746: InteractionHost live TOPIC_TODO overlay E2E', () {
    testWidgets('live TOPIC_TODO secure_input pops over phone chat, submits via modal, and auto-clears on ok==true (stays on ok==false)', (WidgetTester tester) async {
      tester.view.physicalSize = const Size(390 * 3, 844 * 3);
      tester.view.devicePixelRatio = 3.0;
      addTearDown(tester.view.reset);

      final _Bf746SpyRpc rpc = _Bf746SpyRpc();
      final ProviderContainer container = _makeContainer(rpc: rpc);
      addTearDown(container.dispose);

      container.read(phoneFullScreenConvIdProvider.notifier).state = 101;

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: const AdaptiveShell(),
          ),
        ),
      );
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_secure_input_todo_sec_live')), findsNothing);

      // Simulate live TOPIC_TODO push with kind=secure_input.
      container.read(todosTasksProvider.notifier).applyTodoPush(<String, Object?>{
        'todo_id': 'todo_sec_live',
        'proj_id': 1,
        'conv_id': 101,
        'bot_name': '部署 Bot',
        'kind': 'secure_input',
        'title': '录入生产 API Token',
        'detail': '仅通过 0x04 加密提交',
        'status': 'pending',
      });
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('interaction_card_secure_input_todo_sec_live')), findsOneWidget);
      expect(find.byKey(const Key('interaction_overlay_dismiss_todo_sec_live')), findsOneWidget);
      expect(tester.takeException(), isNull);

      // First try with RPC failure (ok=false): modal stays open w/ inline error and overlay remains.
      rpc.vaultSubmitOk = false;
      await tester.tap(find.byKey(const Key('interaction_secure_open_todo_sec_live')));
      await tester.pumpAndSettle();
      await tester.enterText(
        find.byKey(const Key('interaction_secure_field_todo_sec_live')),
        's3cr3t-retry',
      );
      await tester.tap(find.byKey(const Key('interaction_secure_submit_todo_sec_live')));
      await tester.pumpAndSettle();

      expect(rpc.calls.last['method'], equals('sec.vault.submit'));
      expect(
        (rpc.calls.last['params']! as Map<String, Object?>)['todo_id'],
        equals('todo_sec_live'),
      );
      expect(find.byKey(const Key('interaction_secure_modal_todo_sec_live')), findsOneWidget);
      expect(find.byKey(const Key('interaction_secure_error_todo_sec_live')), findsOneWidget);
      expect(find.byKey(const Key('interaction_card_secure_input_todo_sec_live')), findsOneWidget);

      // Retry with ok=true right inside the still-open modal: submits and closes + clears overlay.
      rpc.vaultSubmitOk = true;
      await tester.enterText(
        find.byKey(const Key('interaction_secure_field_todo_sec_live')),
        's3cr3t-final',
      );
      await tester.tap(find.byKey(const Key('interaction_secure_submit_todo_sec_live')));
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('interaction_secure_modal_todo_sec_live')), findsNothing);
      expect(container.read(approvalsProvider).todos, isEmpty);
      expect(find.byKey(const Key('interaction_card_secure_input_todo_sec_live')), findsNothing);
      expect(tester.takeException(), isNull);
    });

    testWidgets('dismiss suppresses same ID across sec.todo.list refresh while a new todo ID still pops', (WidgetTester tester) async {
      final _Bf746SpyRpc rpc = _Bf746SpyRpc();
      final ProviderContainer container = _makeContainer(
        rpc: rpc,
        initialTodos: <ApprovalTodoItem>[
          _todo(id: 'todo_sec_a', kind: 'secure_input', title: '录入凭据 A'),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: const Scaffold(
              body: InteractionHost(child: Center(child: Text('BODY'))),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_secure_input_todo_sec_a')), findsOneWidget);

      // Tap dismiss button -> hides overlay without resolving backend todo.
      await tester.tap(find.byKey(const Key('interaction_overlay_dismiss_todo_sec_a')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_secure_input_todo_sec_a')), findsNothing);
      expect(container.read(approvalsProvider).todoById('todo_sec_a'), isNotNull);
      expect(container.read(dismissedInteractionOverlayIdsProvider), contains('todo_sec_a'));

      // Refresh returning same todo_sec_a stays suppressed.
      rpc.todoListRows = <Map<String, Object?>>[
        <String, Object?>{
          'todo_id': 'todo_sec_a',
          'proj_id': 1,
          'conv_id': 101,
          'kind': 'secure_input',
          'title': '录入凭据 A',
        },
      ];
      await container.read(todosTasksProvider.notifier).refreshPendingTodosAndDecisions(
            projIds: const <int>[1],
          );
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_secure_input_todo_sec_a')), findsNothing);

      // New todo_sec_b arrives -> pops immediately.
      container.read(todosTasksProvider.notifier).applyTodoPush(<String, Object?>{
        'todo_id': 'todo_sec_b',
        'proj_id': 1,
        'conv_id': 101,
        'kind': 'secure_input',
        'title': '录入凭据 B',
        'status': 'pending',
      });
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_secure_input_todo_sec_b')), findsOneWidget);
    });

    testWidgets('cross-device resolution auto-clears overlay; Approvals tab & explicit override rules hold', (WidgetTester tester) async {
      final _Bf746SpyRpc rpc = _Bf746SpyRpc();
      final ProviderContainer container = _makeContainer(
        rpc: rpc,
        initialTodos: <ApprovalTodoItem>[
          _todo(id: 'todo_cross_1', kind: 'secure_input', title: '跨端待办'),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: const Scaffold(
              body: InteractionHost(child: Center(child: Text('BODY'))),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_secure_input_todo_cross_1')), findsOneWidget);

      // Switching to Approvals tab (index 1) without fullscreen chat hides derived overlay.
      container.read(phoneTabIndexProvider.notifier).state = 1;
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_secure_input_todo_cross_1')), findsNothing);

      // Explicit activeInteractionOverlayProvider takes precedence even on Approvals tab.
      container.read(activeInteractionOverlayProvider.notifier).state =
          const InteractionRequest(
        id: 'explicit_1',
        kind: InteractionKinds.acpPerm,
        title: '显式覆盖卡片',
        detail: '手动注入优先',
      );
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_acp_perm_explicit_1')), findsOneWidget);

      // Clearing explicit override and returning to tab 0 restores derived overlay.
      container.read(activeInteractionOverlayProvider.notifier).state = null;
      container.read(phoneTabIndexProvider.notifier).state = 0;
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_secure_input_todo_cross_1')), findsOneWidget);

      // Active fullscreen remote takeover session suppresses the derived overlay.
      container.read(activeRemoteSessionProvider.notifier).state =
          const ActiveRemoteSession(deviceId: 'dev-1', deviceName: 'Mac');
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_secure_input_todo_cross_1')), findsNothing);
      container.read(activeRemoteSessionProvider.notifier).state = null;
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_secure_input_todo_cross_1')), findsOneWidget);

      // Keyboard viewInsets.bottom lifts the floating overlay cleanly above the keyboard.
      final double normalBottom = tester
          .getRect(find.byKey(const Key('interaction_card_secure_input_todo_cross_1')))
          .bottom;
      tester.view.viewInsets = const FakeViewPadding(bottom: 240.0);
      addTearDown(tester.view.resetViewInsets);
      await tester.pumpAndSettle();
      final double liftedBottom = tester
          .getRect(find.byKey(const Key('interaction_card_secure_input_todo_cross_1')))
          .bottom;
      expect(liftedBottom, lessThan(normalBottom - 70.0));
      tester.view.resetViewInsets();
      await tester.pumpAndSettle();

      // Cross-device answered push auto-clears the overlay cleanly.
      container.read(todosTasksProvider.notifier).applyTodoPush(<String, Object?>{
        'todo_id': 'todo_cross_1',
        'proj_id': 1,
        'conv_id': 101,
        'status': 'answered',
      });
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('interaction_card_secure_input_todo_cross_1')), findsNothing);
      expect(tester.takeException(), isNull);
    });
  });
}

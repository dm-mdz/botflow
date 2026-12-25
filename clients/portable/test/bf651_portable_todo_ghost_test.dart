import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_approval_activity_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_chrome.dart';
import 'package:botflow_portable/layouts/phone/phone_master_stage.dart';
import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';

import 'support/test_fixtures.dart';

class _ScriptedRpcClient implements PortableRpcClient {
  _ScriptedRpcClient(this.handler);

  final Future<Map<String, Object?>> Function(
    String method,
    Map<String, Object?> params,
    int? linkId,
  ) handler;

  final List<({String method, Map<String, Object?> params, int? linkId})> calls =
      <({String method, Map<String, Object?> params, int? linkId})>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) async {
    calls.add((
      method: method,
      params: Map<String, Object?>.from(params),
      linkId: linkId,
    ));
    return handler(method, params, linkId);
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

class _StubPushTransport implements PrimaryTransport {
  _StubPushTransport({
    required this.connectionId,
    required this.endpoint,
    required this.onRpc,
  });

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  final Map<String, Object?> Function(int, String, Map<String, Object?>) onRpc;
  bool _closed = false;

  @override
  String get peerSpkiFingerprint => endpoint.spkiFingerprint;
  @override
  bool get isClosed => _closed;
  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {}
  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) async =>
      onRpc(linkId, method, params);
  @override
  Future<void> closeGracefully() async => _closed = true;
}

ApprovalTodoItem _makeTodo(
  String id, {
  int projId = 1,
  Map<String, Object?> payload = const <String, Object?>{},
}) =>
    ApprovalTodoItem(
      todoId: id,
      projId: projId,
      convId: 101,
      botName: '便携端研发',
      kind: 'tool_exec',
      title: '审批 $id',
      detail: '执行命令',
      createdAtLabel: '刚刚',
      payload: payload,
    );

PendingDecisionItem _makeDecision(String id, {required int projId}) =>
    PendingDecisionItem(
      id: id,
      projId: projId,
      title: '决策 $id',
      prompt: '请选择方案',
      options: const <String>['方案 A', '方案 B'],
      botName: '主控 Bot',
    );

void main() {
  group('[BF-651] Portable Todo/Decision Ghost Badge Root Fix', () {
    test('T1: applyTodoPush unshadows action independently from non-empty event & handles canceled/todo_removed', () {
      final _ScriptedRpcClient rpc = _ScriptedRpcClient(
        (_, __, ___) async => const <String, Object?>{'ok': true},
      );
      final TodosTasksNotifier notifier = TodosTasksNotifier(
        TodosTasksState(
          todos: <ApprovalTodoItem>[
            _makeTodo('t_cancel'),
            _makeTodo('t_canceled'),
            _makeTodo('t_removed'),
          ],
          tasks: const <PortableTaskItem>[],
          schedules: const <PortableScheduleItem>[],
          vaultItems: const <VaultMetadataItem>[],
          usageBuckets: const <UsageBucketSummary>[],
          selectedTodoIds: const <String>{'t_cancel', 't_canceled', 't_removed'},
        ),
        rpc: rpc,
      );
      addTearDown(notifier.dispose);

      // Non-empty event 'todo_updated' previously shadowed payload['action'] via `??`!
      notifier.applyTodoPush(<String, Object?>{
        'event': 'todo_updated',
        'todo_id': 't_cancel',
        'status': 'pending',
        'action': 'cancel',
      });
      expect(notifier.state.todoById('t_cancel'), isNull);
      expect(notifier.state.selectedTodoIds.contains('t_cancel'), isFalse);

      // Variant spelling 'canceled' & event 'todo_removed'.
      notifier.applyTodoPush(<String, Object?>{
        'event': 'todo_state',
        'todo_id': 't_canceled',
        'status': 'canceled',
      });
      notifier.applyTodoPush(<String, Object?>{
        'event': 'todo_removed',
        'todo_id': 't_removed',
        'status': 'pending',
      });
      expect(notifier.state.todos, isEmpty);
      expect(notifier.state.selectedTodoIds, isEmpty);
    });

    test('T2: refreshDecisions clears projId-scoped ghost decisions on authoritative empty list without harming other projects', () async {
      final _ScriptedRpcClient rpc = _ScriptedRpcClient(
        (String method, Map<String, Object?> params, int? linkId) async {
          if (method == 'task.decision.list' && params['proj_id'] == 1) {
            return const <String, Object?>{'ok': true, 'items': <Object?>[]};
          }
          return const <String, Object?>{'ok': true, 'items': <Object?>[]};
        },
      );
      final TodosTasksNotifier notifier = TodosTasksNotifier(
        TodosTasksState(
          todos: const <ApprovalTodoItem>[],
          tasks: const <PortableTaskItem>[],
          schedules: const <PortableScheduleItem>[],
          vaultItems: const <VaultMetadataItem>[],
          usageBuckets: const <UsageBucketSummary>[],
          decisions: <PendingDecisionItem>[
            _makeDecision('d_p1_ghost', projId: 1),
            _makeDecision('d_p2_keep', projId: 2),
          ],
        ),
        rpc: rpc,
      );
      addTearDown(notifier.dispose);

      await notifier.refreshDecisions(projId: 1);

      expect(notifier.state.decisions.map((PendingDecisionItem d) => d.id).toList(),
          equals(<String>['d_p2_keep']));
    });

    test('T3: answerTodo self-evicts ghost on -202003/-202002/-100003/DM_NOT_FOUND but preserves on transient error', () async {
      int nextCode = BfErrors.bfSecETodoGone;
      final _ScriptedRpcClient rpc = _ScriptedRpcClient(
        (_, __, ___) async => <String, Object?>{
          'ok': false,
          'error_code': nextCode,
        },
      );
      final TodosTasksNotifier notifier = TodosTasksNotifier(
        TodosTasksState(
          todos: <ApprovalTodoItem>[
            _makeTodo('t_gone'),
            _makeTodo('t_used'),
            _makeTodo('t_dm_nf'),
            _makeTodo('t_net_err'),
          ],
          tasks: const <PortableTaskItem>[],
          schedules: const <PortableScheduleItem>[],
          vaultItems: const <VaultMetadataItem>[],
          usageBuckets: const <UsageBucketSummary>[],
          selectedTodoIds: const <String>{'t_gone', 't_used', 't_dm_nf', 't_net_err'},
        ),
        rpc: rpc,
      );
      addTearDown(notifier.dispose);

      nextCode = BfErrors.bfSecETodoGone; // -202003
      expect(await notifier.answerTodo(todoId: 't_gone', action: 'allow_once'), isFalse);
      expect(notifier.state.todoById('t_gone'), isNull);

      nextCode = BfErrors.bfSecETicketUsed; // -202002
      expect(await notifier.answerTodo(todoId: 't_used', action: 'allow_once'), isFalse);
      expect(notifier.state.todoById('t_used'), isNull);

      nextCode = kDmNotFoundErrorCode; // -100003
      expect(await notifier.answerTodo(todoId: 't_dm_nf', action: 'allow_once'), isFalse);
      expect(notifier.state.todoById('t_dm_nf'), isNull);

      nextCode = -1001; // transient network error -> MUST preserve
      expect(await notifier.answerTodo(todoId: 't_net_err', action: 'allow_once'), isFalse);
      expect(notifier.state.todoById('t_net_err'), isNotNull);
    });

    test('T4: answerDecision self-evicts ghost & twin todo on -208006/-208001/-100003 but preserves on transient error', () async {
      int nextCode = BfErrors.bfTaskEDecisionClosed;
      final _ScriptedRpcClient rpc = _ScriptedRpcClient(
        (_, __, ___) async => <String, Object?>{
          'ok': false,
          'error_code': nextCode,
        },
      );
      final TodosTasksNotifier notifier = TodosTasksNotifier(
        TodosTasksState(
          todos: <ApprovalTodoItem>[
            _makeTodo('twin_42', payload: const <String, Object?>{'decision_id': '42'}),
          ],
          tasks: const <PortableTaskItem>[],
          schedules: const <PortableScheduleItem>[],
          vaultItems: const <VaultMetadataItem>[],
          usageBuckets: const <UsageBucketSummary>[],
          decisions: <PendingDecisionItem>[
            _makeDecision('42', projId: 1),
            _makeDecision('43', projId: 1),
            _makeDecision('44', projId: 1),
            _makeDecision('45', projId: 1),
          ],
        ),
        rpc: rpc,
      );
      addTearDown(notifier.dispose);

      nextCode = BfErrors.bfTaskEDecisionClosed; // -208006
      expect(await notifier.answerDecision(decisionId: '42', option: '方案 A'), isFalse);
      expect(notifier.state.decisions.any((PendingDecisionItem d) => d.id == '42'), isFalse);
      expect(notifier.state.todoById('twin_42'), isNull);

      nextCode = BfErrors.bfTaskENotFound; // -208001
      expect(await notifier.answerDecision(decisionId: '43', option: '方案 A'), isFalse);
      expect(notifier.state.decisions.any((PendingDecisionItem d) => d.id == '43'), isFalse);

      nextCode = kDmNotFoundErrorCode; // -100003
      expect(await notifier.answerDecision(decisionId: '44', option: '方案 A'), isFalse);
      expect(notifier.state.decisions.any((PendingDecisionItem d) => d.id == '44'), isFalse);

      nextCode = -1001; // transient error -> MUST preserve
      expect(await notifier.answerDecision(decisionId: '45', option: '方案 A'), isFalse);
      expect(notifier.state.decisions.any((PendingDecisionItem d) => d.id == '45'), isTrue);
    });

    test('T5: P1-BF651-1 task.decision.list filters answered/closed decisions & answerDecision evicts immediately', () async {
      final _ScriptedRpcClient rpc = _ScriptedRpcClient(
        (String method, Map<String, Object?> params, int? linkId) async {
          if (method == 'task.decision.list') {
            return const <String, Object?>{
              'ok': true,
              'items': <Object?>[
                <String, Object?>{
                  'id': 901,
                  'proj_id': 1,
                  'title': '已拍板项（answered_option 非空）',
                  'status': 'OPEN',
                  'answered_option': 'A',
                },
                <String, Object?>{
                  'id': 902,
                  'proj_id': 1,
                  'title': '已拍板项（status=ANSWERED）',
                  'status': 'ANSWERED',
                },
                <String, Object?>{
                  'id': 903,
                  'proj_id': 1,
                  'title': '已关闭项（status=CLOSED）',
                  'status': 'CLOSED',
                },
                <String, Object?>{
                  'id': 904,
                  'proj_id': 1,
                  'title': '已过期项（status=EXPIRED）',
                  'status': 'EXPIRED',
                },
              ],
            };
          }
          return const <String, Object?>{'ok': true};
        },
      );
      final TodosTasksNotifier notifier = TodosTasksNotifier(
        TodosTasksState(
          todos: <ApprovalTodoItem>[
            _makeTodo('twin_999', payload: const <String, Object?>{'decision_id': '999'}),
          ],
          tasks: const <PortableTaskItem>[],
          schedules: const <PortableScheduleItem>[],
          vaultItems: const <VaultMetadataItem>[],
          usageBuckets: const <UsageBucketSummary>[],
          decisions: <PendingDecisionItem>[
            _makeDecision('999', projId: 2),
          ],
        ),
        rpc: rpc,
      );
      addTearDown(notifier.dispose);

      // Refresh projId=1: all 4 returned items are answered/closed/expired -> 0 added.
      await notifier.refreshDecisions(projId: 1);
      expect(
        notifier.state.decisions.where((PendingDecisionItem d) => d.projId == 1),
        isEmpty,
      );

      // Answering pending decision 999 succeeds -> immediately evicted along with twin todo.
      expect(await notifier.answerDecision(decisionId: '999', option: '方案 A'), isTrue);
      expect(notifier.state.decisions, isEmpty);
      expect(notifier.state.todoById('twin_999'), isNull);
    });

    testWidgets(
      'T6: P1-BF651-1 answered decisions never inflate red badges across PhoneShell, PhoneMasterStage & PhoneApprovalActivityTab',
      (WidgetTester tester) async {
        final _ScriptedRpcClient rpc = _ScriptedRpcClient(
          (_, __, ___) async => const <String, Object?>{'ok': true, 'items': <Object?>[]},
        );
        final TodosTasksNotifier notifier = TodosTasksNotifier(
          const TodosTasksState(
            todos: <ApprovalTodoItem>[],
            tasks: <PortableTaskItem>[],
            schedules: <PortableScheduleItem>[],
            vaultItems: <VaultMetadataItem>[],
            usageBuckets: <UsageBucketSummary>[],
            decisions: <PendingDecisionItem>[
              PendingDecisionItem(
                id: '888',
                projId: 1,
                title: '已拍板决策',
                prompt: '请选择方案',
                options: <String>['A', 'B'],
                botName: '主控 Bot',
                answeredOption: 'A',
              ),
            ],
          ),
          rpc: rpc,
        );
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              todosTasksProvider.overrideWith((_) => notifier),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: Column(
                  children: <Widget>[
                    Expanded(
                      child: PhoneMasterStage(
                        onOpenBotChat: (_) {},
                        onOpenGroupChat: (_) {},
                        onOpenBotSpace: (_) {},
                        onSwitchTab: (_) {},
                      ),
                    ),
                    Expanded(
                      child: PhoneApprovalActivityTab(
                        onEnterTakeover: (_) {},
                      ),
                    ),
                  ],
                ),
              ),
            ),
          ),
        );
        await tester.pump(const Duration(milliseconds: 200));

        // Master stage MUST NOT show red pending approval banner for answered decisions.
        expect(find.byKey(const Key('master_stage_approval_banner')), findsNothing);
        expect(find.textContaining('待审批 1'), findsNothing);
        // Approval subtab pill MUST show plain '跨机决策' (0 pending), NOT '跨机决策 (1)'.
        expect(find.text('跨机决策'), findsOneWidget);
        expect(find.text('跨机决策 (1)'), findsNothing);

        // PhoneShell bottom-nav approval badge MUST also stay 0 (no badge '1').
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(home: PhoneShell()),
          ),
        );
        await tester.pump(const Duration(milliseconds: 200));
        expect(find.byKey(const Key('master_stage_approval_banner')), findsNothing);
        expect(find.textContaining('待审批 1'), findsNothing);
        final PhoneFloatingBottomDock dock = tester.widget<PhoneFloatingBottomDock>(
          find.byType(PhoneFloatingBottomDock),
        );
        expect(dock.todoCount, 0);
        final PhoneTopBar topBar = tester.widget<PhoneTopBar>(
          find.byType(PhoneTopBar),
        );
        expect(topBar.todoCount, 0);
      },
    );

    test('T7: P1-BF651-2 applyTodoPush blocks sync/id=0/decision_todo_open/empty-shell stubs & evicts decision_todo_closed/expired', () {
      final _ScriptedRpcClient rpc = _ScriptedRpcClient(
        (_, __, ___) async => const <String, Object?>{'ok': true},
      );
      final TodosTasksNotifier notifier = TodosTasksNotifier(
        TodosTasksState(
          todos: <ApprovalTodoItem>[
            _makeTodo('m4_dec_1', payload: const <String, Object?>{'decision_id': '701'}),
            _makeTodo('m4_dec_2', payload: const <String, Object?>{'decision_id': '702'}),
          ],
          tasks: const <PortableTaskItem>[],
          schedules: const <PortableScheduleItem>[],
          vaultItems: const <VaultMetadataItem>[],
          usageBuckets: const <UsageBucketSummary>[],
          selectedTodoIds: const <String>{'m4_dec_1', 'm4_dec_2'},
        ),
        rpc: rpc,
      );
      addTearDown(notifier.dispose);

      // 1) C11 M3 sync broadcast on TOPIC_TODO: {"event":"sync","kind":"sync","id":0,"proj_id":0}
      expect(
        notifier.applyTodoPush(const <String, Object?>{
          'event': 'sync',
          'kind': 'sync',
          'id': 0,
          'proj_id': 0,
        }),
        isNull,
      );
      expect(notifier.state.todoById('0'), isNull);
      expect(notifier.state.todos.length, 2);

      // 2) decision_todo_open mirror event MUST NOT create a duplicate ghost todo
      expect(
        notifier.applyTodoPush(const <String, Object?>{
          'event': 'decision_todo_open',
          'id': 703,
          'decision_id': 703,
          'todo_id': 'm4_dec_703',
          'kind': 'decision',
          'status': 'pending',
          'proj_id': 1,
          'title': '架构拍板',
        }),
        isNull,
      );
      expect(notifier.state.todoById('m4_dec_703'), isNull);
      expect(notifier.state.todos.length, 2);

      // 3) non-positive id (0 / -1) and content-less stub MUST be rejected
      expect(
        notifier.applyTodoPush(const <String, Object?>{
          'id': 0,
          'proj_id': 1,
          'title': '零号伪造项',
        }),
        isNull,
      );
      expect(
        notifier.applyTodoPush(const <String, Object?>{
          'todo_id': '-1',
          'proj_id': 1,
          'title': '负号伪造项',
        }),
        isNull,
      );
      expect(
        notifier.applyTodoPush(const <String, Object?>{
          'todo_id': 'empty_stub_99',
          'proj_id': 1,
          'status': 'pending',
        }),
        isNull,
      );
      expect(notifier.state.todos.length, 2);

      // 4) decision_todo_closed & decision_todo_expired MUST evict matching todos
      notifier.applyTodoPush(const <String, Object?>{
        'event': 'decision_todo_closed',
        'id': 701,
        'decision_id': 701,
        'todo_id': 'm4_dec_1',
      });
      expect(notifier.state.todoById('m4_dec_1'), isNull);
      expect(notifier.state.selectedTodoIds.contains('m4_dec_1'), isFalse);

      notifier.applyTodoPush(const <String, Object?>{
        'event': 'decision_todo_expired',
        'id': 702,
        'decision_id': 702,
        'todo_id': '',
      });
      expect(notifier.state.todoById('m4_dec_2'), isNull);
      expect(notifier.state.todos, isEmpty);
      expect(notifier.state.selectedTodoIds, isEmpty);

      // 5) applyTaskPush ignores sync & parsePendingDecisionItem rejects id=0
      expect(
        notifier.applyTaskPush(const <String, Object?>{
          'event': 'sync',
          'kind': 'sync',
          'id': 0,
          'proj_id': 0,
        }),
        isNull,
      );
      expect(
        parsePendingDecisionItem(const <String, Object?>{'id': 0, 'title': 'zero'}),
        isNull,
      );
    });

    test('T8: P1-BF651-2 PrimaryPushBridge routes TOPIC_TODO & TOPIC_TASK sync payloads to refreshPendingTodosAndDecisions with 0 ghost todos', () async {
      int todoListCalls = 0;
      int decisionListCalls = 0;
      const PrimaryEndpoint ep = PrimaryEndpoint(
        deviceId: 'dev-primary',
        host: '127.0.0.1',
        spkiFingerprint: 'aa:bb:cc',
      );
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint target, int connId) async =>
            _StubPushTransport(
          connectionId: connId,
          endpoint: target,
          onRpc: (int linkId, String method, Map<String, Object?> params) {
            if (method == 'sec.todo.list') {
              todoListCalls += 1;
              return const <String, Object?>{'ok': true, 'items': <Object?>[]};
            }
            if (method == 'task.decision.list') {
              decisionListCalls += 1;
              return const <String, Object?>{
                'ok': true,
                'items': <Object?>[
                  <String, Object?>{
                    'id': 1,
                    'proj_id': 1,
                    'title': '已拍板旧决策',
                    'status': 'ANSWERED',
                    'answered_option': 'A',
                  },
                ],
              };
            }
            return const <String, Object?>{'ok': true};
          },
        ),
        ed25519Verifier: ({
          required Uint8List publicKey,
          required Uint8List message,
          required String signatureHex,
        }) =>
            true,
        trustedGroupPublicKey: Uint8List(32),
      );
      addTearDown(connector.dispose);
      expect(await connector.connect(ep, isTablet: false, epoch: 1), isTrue);

      final WorkspaceNotifier ws = WorkspaceNotifier(
        const WorkspaceState(
          projects: <ProjectItem>[
            ProjectItem(id: 1, name: 'BotFlow', managerBotId: 100, stages: <ProjectStage>[]),
          ],
          groups: <BotGroupItem>[],
          bots: <BotItem>[],
          selectedProjectId: 1,
          selectedBotId: 100,
        ),
        rpc: connector,
      );
      final ChatNotifier chat = ChatNotifier(const ChatState.empty(), rpc: connector);
      final PresenceNotifier presence = PresenceNotifier(const PresenceState.empty());
      final TodosTasksNotifier todos = TodosTasksNotifier(
        TodosTasksState(
          todos: <ApprovalTodoItem>[_makeTodo('stale_before_sync')],
          tasks: const <PortableTaskItem>[],
          schedules: const <PortableScheduleItem>[],
          vaultItems: const <VaultMetadataItem>[],
          usageBuckets: const <UsageBucketSummary>[],
        ),
        rpc: connector,
      );
      addTearDown(todos.dispose);

      final List<CrossDeviceAlertEvent> alerts = <CrossDeviceAlertEvent>[];
      final void Function() unbind = bindPrimaryConnectorPushBridge(
        connector: connector,
        chatNotifier: chat,
        workspaceNotifier: ws,
        presenceNotifier: presence,
        todosTasksNotifier: todos,
        onCrossDeviceAlert: alerts.add,
      );
      addTearDown(unbind);

      // Dispatch back-to-back C11 TOPIC_TODO + TOPIC_TASK sync broadcasts ->
      // coalesced into a single throttled reconcile & leaves 0 ghost todos/decisions/alerts.
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTodo,
        seq: 1,
        payload: const <String, Object?>{
          'event': 'sync',
          'kind': 'sync',
          'id': 0,
          'proj_id': 0,
        },
      );
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTask,
        seq: 1,
        payload: const <String, Object?>{
          'event': 'sync',
          'kind': 'sync',
          'id': 0,
          'proj_id': 0,
        },
      );
      await Future<void>.delayed(const Duration(milliseconds: 280));
      expect(todoListCalls, 1);
      expect(decisionListCalls, 1);
      expect(todos.snapshotState.todos, isEmpty);
      expect(todos.snapshotState.decisions, isEmpty);
      expect(alerts, isEmpty);
    });
  });

  group('[P1-2] PhoneShell _botSpaceBotId MuseSpace visibility pause/resume guard', () {
    testWidgets(
      'entering MuseSpace sets chatForegroundVisible=false & clears live streams; returning resumes 5929 for open fullScreenConvId',
      (WidgetTester tester) async {
        final _ScriptedRpcClient rpc = _ScriptedRpcClient(
          (String method, Map<String, Object?> params, int? linkId) async {
            if (method == 'chat.stream.resume') {
              return const <String, Object?>{'ok': true, 'active_streams': <Object?>[]};
            }
            return const <String, Object?>{'ok': true, 'items': <Object?>[]};
          },
        );
        final ChatVisibilityGate gate = ChatVisibilityGate();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              chatVisibilityGateProvider.overrideWithValue(gate),
            ],
          ),
        );
        addTearDown(container.dispose);

        final WorkspaceState ws = container.read(workspaceProvider);
        final BotItem bot = ws.bots.first;
        final int convId = ws.findDirectConvIdForBot(bot) ?? ws.conversations.first.id;
        container.read(phoneFullScreenConvIdProvider.notifier).state = convId;
        gate.setForegroundPerspective(
          visible: true,
          perspective: ChatPerspective.dialog,
          convId: convId,
        );
        // Seed an active stream to verify MuseSpace entry evicts off-screen streams.
        container.read(chatProvider.notifier).applyTurnStreamBatch(<Map<String, Object?>>[
          <String, Object?>{
            'conv_id': convId,
            'bot_id': bot.id,
            'turn_id': 88,
            'kind': 'delta',
            'delta': 'streaming_before_space',
          },
        ]);
        expect(container.read(chatProvider).streamsByConv.containsKey(convId), isTrue);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(home: PhoneShell()),
          ),
        );
        await tester.pump(const Duration(milliseconds: 250));

        // Tap center Bot avatar inside PhoneFullscreenChatView header to open MuseSpace.
        final Finder spaceBtn = find.byKey(const Key('chat_center_bot_avatar'));
        expect(spaceBtn, findsOneWidget);
        await tester.tap(spaceBtn);
        await tester.pump(const Duration(milliseconds: 250));
        await tester.pump(const Duration(milliseconds: 250));

        // MuseSpace is mounted -> chat foreground visibility MUST be paused while
        // BF-744 Track S preserves the active fullScreenConvId stream for timer continuity.
        expect(find.byKey(ValueKey<String>('phone_space_${bot.id}')), findsOneWidget);
        expect(gate.isChatForegroundVisible, isFalse);
        expect(container.read(chatProvider).streamsByConv.keys, equals(<int>[convId]));
        expect(container.read(phoneFullScreenConvIdProvider), equals(convId));

        // Return from MuseSpace to the open fullscreen chat -> resumes gate & triggers 5929.
        rpc.calls.clear();
        final Finder backBtn = find.byKey(const Key('muse_space_back_btn'));
        expect(backBtn, findsOneWidget);
        await tester.tap(backBtn);
        await tester.pump(const Duration(milliseconds: 250));
        await tester.pump(const Duration(milliseconds: 250));

        expect(find.byKey(ValueKey<String>('phone_chat_$convId')), findsOneWidget);
        expect(gate.isChatForegroundVisible, isTrue);
        expect(
          rpc.calls.any(
            (c) =>
                c.method == 'chat.stream.resume' &&
                c.params['conv_id'] == convId,
          ),
          isTrue,
        );
      },
    );
  });
}

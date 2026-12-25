import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/primary_push_bridge.dart';
import 'package:botflow_portable/shared/state/primary_session_hydrator.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_push_helpers.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/retired_worker_banner.dart';

class _RpcCallRec {
  const _RpcCallRec(this.linkId, this.method, this.params);
  final int linkId;
  final String method;
  final Map<String, Object?> params;
}

class _FakeSharedRpc implements PortableRpcClient {
  _FakeSharedRpc({this.responder});

  final List<_RpcCallRec> calls = <_RpcCallRec>[];
  Map<String, Object?> Function(int, String, Map<String, Object?>)? responder;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    final int resolved = linkId ?? PrimaryConnector.resolveLinkId(method);
    calls.add(_RpcCallRec(resolved, method, Map<String, Object?>.from(params)));
    return responder != null
        ? responder!(resolved, method, params)
        : const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

class _FakeBridgeTransport implements PrimaryTransport {
  _FakeBridgeTransport({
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

BotItem _sampleParentBot() => const BotItem(
      id: 101,
      projId: 1,
      groupId: 10,
      name: '核心研发',
      roleTitle: 'C11 研发',
      vendorId: 'claude',
      modelId: 'claude-sonnet-4-5',
      permMode: 'default',
      execDeviceId: 'dev-win-primary',
      bindEpoch: 3,
      accentColorValue: 0xFF2563EB,
      botUid: 'bot-uid-parent-101',
    );

void main() {
  group('BF-613 Elastic temporary workers protocol, models & state', () {
    test('PrimaryConnector registers exact link IDs 5933..5936', () {
      expect(PrimaryConnector.resolveLinkId('chat.bot.retired.list'), BfRpcIds.chatBotRetiredList);
      expect(PrimaryConnector.resolveLinkId('chat.bot.worker.spawn'), BfRpcIds.chatBotWorkerSpawn);
      expect(PrimaryConnector.resolveLinkId('chat.bot.worker.retire'), BfRpcIds.chatBotWorkerRetire);
      expect(PrimaryConnector.resolveLinkId('chat.bot.worker.wake'), BfRpcIds.chatBotWorkerWake);
    });

    test('parseBots and patchBotFromPushPayload parse 5 worker fields', () {
      final List<BotItem> bots = CoreHydrationMapper.parseBots(1, 100, const <String, Object?>{
        'items': <Object?>[
          <String, Object?>{
            'id': 201,
            'proj_id': 1,
            'name': '临时工 A',
            'vendor': 'claude',
            'bot_uid': 'uid-worker-201',
            'parent_bot_id': 101,
            'parent_bot_uid': 'bot-uid-parent-101',
            'ephemeral': true,
            'retired_ms': 0,
          },
          <String, Object?>{
            'id': 202,
            'proj_id': 1,
            'name': '临时工 B',
            'vendor': 'claude',
            'bot_uid': 'uid-worker-202',
            'parent_bot_id': 101,
            'parent_bot_uid': 'bot-uid-parent-101',
            'ephemeral': true,
            'retired_ms': 1700000123456,
          },
        ],
      });
      expect(bots.length, 2);
      expect(bots[0].botUid, 'uid-worker-201');
      expect(bots[0].parentBotId, 101);
      expect(bots[0].parentBotUid, 'bot-uid-parent-101');
      expect(bots[0].ephemeral, isTrue);
      expect(bots[0].isRetiredWorker, isFalse);
      expect(bots[1].isRetiredWorker, isTrue);

      final BotItem? patched = patchBotFromPushPayload(
        bots: bots,
        payload: const <String, Object?>{
          'bot_id': 201,
          'retired_ms': 1700000999000,
          'ephemeral': true,
          'parent_bot_uid': 'bot-uid-parent-101',
        },
      );
      expect(patched, isNotNull);
      expect(patched!.isRetiredWorker, isTrue);
      expect(patched.retiredMs, 1700000999000);
    });

    test('spawn / retire / listRetired / wake lifecycle & dynamic quota_max error mapping', () async {
      final BotItem parent = _sampleParentBot();
      final _FakeSharedRpc rpc = _FakeSharedRpc();
      final WorkspaceNotifier ws = WorkspaceNotifier(
        WorkspaceState(
          projects: const <ProjectItem>[
            ProjectItem(id: 1, name: 'BotFlow', managerBotId: 100, stages: <ProjectStage>[]),
          ],
          groups: const <BotGroupItem>[],
          bots: <BotItem>[parent],
          selectedProjectId: 1,
          selectedBotId: parent.id,
        ),
        rpc: rpc,
      );

      rpc.responder = (int linkId, String method, Map<String, Object?> params) {
        if (linkId == BfRpcIds.chatBotWorkerSpawn) {
          return const <String, Object?>{
            'bot': <String, Object?>{
              'id': 301,
              'proj_id': 1,
              'name': '临时工·编译',
              'bot_uid': 'uid-worker-301',
              'parent_bot_id': 101,
              'parent_bot_uid': 'bot-uid-parent-101',
              'ephemeral': true,
              'retired_ms': 0,
              'vendor': 'claude',
              'model': 'claude-sonnet-4-5',
            },
            'dm_conv_id': 301,
            'quota_max': 8,
          };
        }
        return const <String, Object?>{'ok': true};
      };

      final WorkerOpResult<BotItem> spawnRes = await ws.spawnWorker(
        parentBot: parent,
        label: '临时工·编译',
      );
      expect(spawnRes.ok, isTrue);
      expect(spawnRes.data?.id, 301);
      expect(ws.snapshotState.workerQuotaMax, 8);
      expect(rpc.calls.last.linkId, BfRpcIds.chatBotWorkerSpawn);
      expect(rpc.calls.last.params['parent_bot_uid'], 'bot-uid-parent-101');

      rpc.responder = (int linkId, String method, Map<String, Object?> params) =>
          const <String, Object?>{
            'ok': true,
            'bot_id': 301,
            'bot_uid': 'uid-worker-301',
            'parent_bot_uid': 'bot-uid-parent-101',
            'retired_ms': 1700000500000,
          };
      final WorkerOpResult<BotItem> retireRes = await ws.retireWorker(botId: 301, reason: 'done');
      expect(retireRes.ok, isTrue);
      expect(ws.snapshotState.botById(301), isNull);
      expect(ws.snapshotState.retiredBotById(301)?.isRetiredWorker, isTrue);
      expect(rpc.calls.last.linkId, BfRpcIds.chatBotWorkerRetire);
      expect(rpc.calls.last.params['bot_uid'], 'uid-worker-301');

      rpc.responder = (int linkId, String method, Map<String, Object?> params) =>
          const <String, Object?>{
            'items': <Object?>[
              <String, Object?>{
                'id': 301,
                'proj_id': 1,
                'name': '临时工·编译',
                'bot_uid': 'uid-worker-301',
                'parent_bot_id': 101,
                'parent_bot_uid': 'bot-uid-parent-101',
                'ephemeral': true,
                'retired_ms': 1700000500000,
              },
            ],
          };
      final WorkerOpResult<List<BotItem>> listRes = await ws.listRetiredWorkers(
        projId: 1,
        parentBotUid: 'bot-uid-parent-101',
        force: true,
      );
      expect(listRes.ok, isTrue);
      expect(listRes.data?.length, 1);
      expect(rpc.calls.last.linkId, BfRpcIds.chatBotRetiredList);

      rpc.responder = (int linkId, String method, Map<String, Object?> params) =>
          const <String, Object?>{
            'ok': false,
            'error_code': BfErrors.bfChatEWorkerQuota,
            'quota_max': 12,
          };
      final WorkerOpResult<BotItem> quotaFail = await ws.wakeWorker(botId: 301);
      expect(quotaFail.ok, isFalse);
      expect(quotaFail.errorCode, BfErrors.bfChatEWorkerQuota);
      expect(quotaFail.message, contains('12'));
      expect(quotaFail.message, isNot(contains('5 个')));
      expect(ws.snapshotState.botById(301), isNull);

      expect(mapWorkerErrorMessage(BfErrors.bfChatEWorkerQuota), isNot(contains('5')));
      expect(mapWorkerErrorMessage(BfErrors.bfChatEWorkerQuota, quotaMax: 9), contains('9 个'));
      expect(mapWorkerErrorMessage(BfErrors.bfChatEWorkerDepth), '临时分身不可再嵌套派生');
      expect(mapWorkerErrorMessage(BfErrors.bfChatEWorkerBusy), '该分身正在执行任务，请先停止再收缩');
      expect(mapWorkerErrorMessage(BfErrors.bfChatEWorkerRetired), '该分身已收缩归档，请先唤醒');
      expect(mapWorkerErrorMessage(BfErrors.bfChatEWorkerNotEphemeral), '常驻 Bot 不支持收缩');

      rpc.responder = (int linkId, String method, Map<String, Object?> params) =>
          const <String, Object?>{
            'ok': true,
            'bot': <String, Object?>{
              'id': 301,
              'proj_id': 1,
              'name': '临时工·编译',
              'bot_uid': 'uid-worker-301',
              'parent_bot_id': 101,
              'parent_bot_uid': 'bot-uid-parent-101',
              'ephemeral': true,
              'retired_ms': 0,
            },
            'quota_max': 12,
          };
      final WorkerOpResult<BotItem> wakeOk = await ws.wakeWorker(botId: 301);
      expect(wakeOk.ok, isTrue);
      expect(ws.snapshotState.botById(301)?.id, 301);
      expect(ws.snapshotState.retiredBotById(301), isNull);
    });
  });

  group('BF-614 Cluster RPC 6427/6429 bot_uid forwarding', () {
    test('switchBotExecDevice (6427) and setManagedDevice (6429) forward optional botUid', () async {
      final _FakeSharedRpc rpc = _FakeSharedRpc(
        responder: (int linkId, String method, Map<String, Object?> params) =>
            const <String, Object?>{'ok': true, 'bind_epoch': 4},
      );
      final ClusterNotifier cluster = ClusterNotifier(
        const ClusterState(
          clusterEpoch: 1,
          primaryDeviceId: 'dev-win',
          nodes: <ClusterNode>[
            ClusterNode(
              deviceId: 'dev-mac',
              displayName: 'Mac Mini',
              osLabel: 'macOS',
              nodeTier: 20,
              formFactor: DeviceFormFactor.desktop,
              online: true,
              rttMs: 12,
              harnessCaps: <String, HarnessCapEntry>{
                'claude': HarnessCapEntry(enabled: true),
              },
            ),
            ClusterNode(
              deviceId: 'dev-phone',
              displayName: 'iPhone',
              osLabel: 'iOS',
              nodeTier: RoleTier.portableCtrl,
              formFactor: DeviceFormFactor.phone,
              online: true,
              rttMs: 5,
            ),
          ],
          managedByBot: <int, Set<String>>{},
          auditEntries: <CrossDeviceAuditEntry>[],
        ),
        rpc: rpc,
      );

      final ExecSwitchResult switchRes = await cluster.switchBotExecDevice(
        botId: 101,
        botUid: 'bot-uid-101',
        vendorId: 'claude',
        targetDeviceId: 'dev-mac',
        expectedBindEpoch: 3,
        currentBindEpoch: 3,
        botIsBusy: false,
      );
      expect(switchRes.ok, isTrue);
      expect(switchRes.newBindEpoch, 4);
      expect(rpc.calls.last.linkId, BfRpcIds.botExecDeviceSwitch);
      expect(rpc.calls.last.params['bot_uid'], 'bot-uid-101');

      final bool managedOk = await cluster.setManagedDevice(
        botId: 101,
        botUid: 'bot-uid-101',
        targetDeviceId: 'dev-mac',
        enabled: true,
      );
      expect(managedOk, isTrue);
      expect(rpc.calls.last.linkId, BfRpcIds.botManagedDevicesSet);
      expect(rpc.calls.last.params['bot_uid'], 'bot-uid-101');

      expect(
        await cluster.setManagedDevice(
          botId: 101,
          botUid: 'bot-uid-101',
          targetDeviceId: 'dev-phone',
          enabled: true,
        ),
        isFalse,
      );
    });
  });

  group('BF-617 Primary push bridge Topic 7/8 & reconnect reconciliation', () {
    test('subscribes TOPIC_TODO(8), TOPIC_TASK(7), TOPIC_BOT worker events & refreshes on reconnect', () async {
      int todoListCalls = 0;
      int decisionListCalls = 0;
      int taskListCalls = 0;

      const PrimaryEndpoint ep = PrimaryEndpoint(
        deviceId: 'dev-primary',
        host: '127.0.0.1',
        spkiFingerprint: 'aa:bb:cc',
      );
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint target, int connId) async => _FakeBridgeTransport(
          connectionId: connId,
          endpoint: target,
          onRpc: (int linkId, String method, Map<String, Object?> params) {
            if (method == 'chat.snapshot') {
              return const <String, Object?>{
                'projects': <Object?>[
                  <String, Object?>{'id': 1, 'name': 'Demo', 'manager_bot_id': 100},
                ],
                'bots': <Object?>[
                  <String, Object?>{
                    'id': 101,
                    'proj_id': 1,
                    'name': '核心研发',
                    'vendor': 'claude',
                    'bot_uid': 'bot-uid-101',
                  },
                ],
              };
            }
            if (method == 'sec.todo.list') {
              todoListCalls += 1;
              return const <String, Object?>{
                'items': <Object?>[
                  <String, Object?>{
                    'todo_id': 'todo-reconnect-1',
                    'proj_id': 1,
                    'conv_id': 10,
                    'bot_id': 101,
                    'kind': 'tool_exec',
                    'status': 'pending',
                    'title': '重连恢复待办',
                  },
                ],
              };
            }
            if (method == 'task.decision.list') {
              decisionListCalls += 1;
              return const <String, Object?>{
                'items': <Object?>[
                  <String, Object?>{
                    'id': 501,
                    'proj_id': 1,
                    'title': '重连恢复决策',
                    'options': <Object?>['A', 'B'],
                    'status': 'OPEN',
                  },
                ],
              };
            }
            if (method == 'task.list') {
              taskListCalls += 1;
              return const <String, Object?>{'items': <Object?>[]};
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
        WorkspaceState(
          projects: const <ProjectItem>[
            ProjectItem(id: 1, name: 'Demo', managerBotId: 100, stages: <ProjectStage>[]),
          ],
          groups: const <BotGroupItem>[],
          bots: <BotItem>[_sampleParentBot()],
          selectedProjectId: 1,
          selectedBotId: 101,
        ),
        rpc: connector,
      );
      final ChatNotifier chat = ChatNotifier(const ChatState.empty(), rpc: connector);
      final PresenceNotifier presence = PresenceNotifier(const PresenceState.empty());
      final TodosTasksNotifier todos = TodosTasksNotifier(const TodosTasksState.empty(), rpc: connector);
      addTearDown(todos.dispose);

      final ProviderContainer container = ProviderContainer();
      addTearDown(container.dispose);

      final List<CrossDeviceAlertEvent> alerts = <CrossDeviceAlertEvent>[];
      final void Function() unbind = bindPrimaryConnectorPushBridge(
        connector: connector,
        chatNotifier: chat,
        workspaceNotifier: ws,
        presenceNotifier: presence,
        todosTasksNotifier: todos,
        onCrossDeviceAlert: (CrossDeviceAlertEvent ev) {
          alerts.add(ev);
          container.read(crossDeviceAlertProvider.notifier).state = ev;
        },
      );
      addTearDown(unbind);

      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTodo,
        seq: 1,
        payload: const <String, Object?>{
          'todo_id': 'todo-88',
          'proj_id': 1,
          'conv_id': 10,
          'bot_id': 101,
          'kind': 'tool_exec',
          'status': 'pending',
          'title': '允许执行命令',
        },
      );
      expect(todos.snapshotState.todos.length, 1);
      expect(alerts.length, 1);
      expect(alerts.last.kind, 'todo');
      expect(container.read(crossDeviceAlertProvider)?.refId, 'todo-88');

      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTodo,
        seq: 2,
        payload: const <String, Object?>{
          'todo_id': 'todo-88',
          'proj_id': 1,
          'conv_id': 10,
          'bot_id': 101,
          'kind': 'tool_exec',
          'status': 'pending',
          'title': '允许执行命令（更新）',
        },
      );
      expect(todos.snapshotState.todos.length, 1);
      expect(alerts.length, 1);

      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTodo,
        seq: 3,
        payload: const <String, Object?>{'todo_id': 'todo-88', 'status': 'answered'},
      );
      expect(todos.snapshotState.todos, isEmpty);

      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTask,
        seq: 1,
        payload: const <String, Object?>{
          'event': 'decision_created',
          'decision_id': 'dec-77',
          'proj_id': 1,
          'title': '选择构建方案',
          'options': <Object?>['方案 A', '方案 B'],
        },
      );
      expect(todos.snapshotState.decisions.length, 1);
      expect(alerts.length, 2);
      expect(alerts.last.kind, 'decision');

      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTask,
        seq: 2,
        payload: const <String, Object?>{'event': 'decision_answered', 'decision_id': 'dec-77'},
      );
      expect(todos.snapshotState.decisions, isEmpty);

      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTask,
        seq: 3,
        payload: const <String, Object?>{
          'event': 'task_created',
          'id': 901,
          'proj_id': 1,
          'title': '跨机编译',
          'status': 'IN_PROGRESS',
        },
      );
      expect(todos.snapshotState.tasks.any((PortableTaskItem t) => t.id == 901), isTrue);

      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTask,
        seq: 4,
        payload: const <String, Object?>{
          'event': 'pause_changed',
          'task_id': 901,
          'proj_id': 1,
          'paused': true,
        },
      );
      expect(todos.snapshotState.tasks.firstWhere((PortableTaskItem t) => t.id == 901).paused, isTrue);
      await Future<void>.delayed(const Duration(milliseconds: 320));
      expect(taskListCalls, greaterThanOrEqualTo(1));

      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicBot,
        seq: 1,
        payload: const <String, Object?>{
          'event': 'bot_woken',
          'bot_id': 401,
          'proj_id': 1,
          'name': '临时分身 X',
          'bot_uid': 'uid-401',
          'parent_bot_id': 101,
          'parent_bot_uid': 'bot-uid-parent-101',
          'ephemeral': true,
        },
      );
      expect(ws.snapshotState.botById(401), isNotNull);

      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicBot,
        seq: 2,
        payload: const <String, Object?>{
          'event': 'bot_retired',
          'bot_id': 401,
          'retired_ms': 1700000777000,
        },
      );
      expect(ws.snapshotState.botById(401), isNull);
      expect(ws.snapshotState.retiredBotById(401)?.isRetiredWorker, isTrue);

      await connector.recoverFromSnapshot(reason: 'reconnect');
      await Future<void>.delayed(const Duration(milliseconds: 40));
      expect(todoListCalls, greaterThanOrEqualTo(1));
      expect(decisionListCalls, greaterThanOrEqualTo(1));
      expect(todos.snapshotState.todos.any((ApprovalTodoItem t) => t.todoId == 'todo-reconnect-1'), isTrue);
      expect(todos.snapshotState.decisions.any((PendingDecisionItem d) => d.id == '501'), isTrue);
    });
  });

  group('BF-615/616/613 Theme tokens, zero-Ticker progress bar & RetiredWorkerBanner', () {
    test('BfPalette solid card & border tokens are fully opaque with zero glass fallback', () {
      expect(BfPalette.card(false), equals(const Color(0xFFFFFFFF)));
      expect(BfPalette.card(true), equals(const Color(0xFF141416)));
      expect((BfPalette.card(false).a * 255).round(), 255);
      expect((BfPalette.card(true).a * 255).round(), 255);
      expect(BfPalette.border(false), isA<Color>());
      expect(BfPalette.border(true), isA<Color>());
    });

    testWidgets('BfSegmentedProgressBar renders 5 static blocks with zero Tickers', (WidgetTester tester) async {
      expect(BfSegmentedProgressBar.litBlocksForPercent(0), 0);
      expect(BfSegmentedProgressBar.litBlocksForPercent(1), 1);
      expect(BfSegmentedProgressBar.litBlocksForPercent(45), 3);
      expect(BfSegmentedProgressBar.litBlocksForPercent(100), 5);
      expect(BfSegmentedProgressBar.litBlocksForStatus('running'), 3);
      expect(BfSegmentedProgressBar.litBlocksForStatus('blocked'), 2);
      expect(BfSegmentedProgressBar.litBlocksForStatus('idle'), 2);

      await tester.pumpWidget(
        const MaterialApp(
          home: Scaffold(
            body: Column(
              children: <Widget>[
                BfSegmentedProgressBar.percent(percent: 60),
                BfSegmentedProgressBar.indeterminate(status: 'running'),
                BfSegmentedProgressBar.indeterminate(status: 'blocked'),
                BfSegmentedProgressBar.indeterminate(status: 'idle'),
              ],
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();
      expect(find.byType(BfSegmentedProgressBar), findsNWidgets(4));
      expect(
        find.byWidgetPredicate((Widget w) => w is ProgressIndicator),
        findsNothing,
      );
      expect(tester.binding.hasScheduledFrame, isFalse);
      expect(tester.binding.transientCallbackCount, 0);
    });

    testWidgets('RetiredWorkerBanner shows desktop-aligned copy, dynamic error, and wake callback', (WidgetTester tester) async {
      const BotItem retired = BotItem(
        id: 505,
        projId: 1,
        groupId: 1,
        name: '临时工·测试',
        roleTitle: '临时工',
        vendorId: 'claude',
        modelId: 'claude-sonnet-4-5',
        permMode: 'default',
        execDeviceId: 'dev-win',
        bindEpoch: 1,
        accentColorValue: 0xFFF97316,
        botUid: 'uid-505',
        ephemeral: true,
        retiredMs: 1700000100000,
      );
      BotItem? wokenOut;
      bool shouldFail = true;

      await tester.pumpWidget(
        ProviderScope(
          child: MaterialApp(
            home: Scaffold(
              body: RetiredWorkerBanner(
                worker: retired,
                onWoken: (BotItem b) => wokenOut = b,
                onWakeOverride: (int botId) async {
                  if (shouldFail) {
                    return WorkerOpResult<BotItem>(
                      ok: false,
                      errorCode: BfErrors.bfChatEWorkerQuota,
                      message: mapWorkerErrorMessage(BfErrors.bfChatEWorkerQuota, quotaMax: 7),
                    );
                  }
                  return WorkerOpResult<BotItem>(
                    ok: true,
                    data: retired.copyWith(hidden: false, retiredMs: 0),
                  );
                },
              ),
            ),
          ),
        ),
      );

      expect(find.text(RetiredWorkerBanner.readOnlyCopy), findsOneWidget);
      expect(find.byKey(const Key('chat_retired_worker_wake_btn')), findsOneWidget);

      await tester.tap(find.byKey(const Key('chat_retired_worker_wake_btn')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('chat_retired_worker_error')), findsOneWidget);
      expect(find.textContaining('7 个'), findsOneWidget);
      expect(wokenOut, isNull);

      shouldFail = false;
      await tester.tap(find.byKey(const Key('chat_retired_worker_wake_btn')));
      await tester.pumpAndSettle();
      expect(wokenOut?.id, 505);
    });
  });
}

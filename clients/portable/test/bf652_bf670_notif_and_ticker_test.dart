import 'dart:async';
import 'dart:io';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/main.dart';
import 'package:botflow_portable/plat/notification_channel.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:botflow_portable/shared/widgets/live_phase_status_line.dart';

class _PostedNotif {
  const _PostedNotif({
    required this.tag,
    required this.channel,
    required this.title,
    required this.body,
    required this.routeKind,
    required this.convId,
    required this.projId,
    required this.highRisk,
  });

  final String tag;
  final String channel;
  final String title;
  final String body;
  final String routeKind;
  final int convId;
  final int projId;
  final bool highRisk;
}

class _FakeNotificationPlatform implements PortableNotificationPlatform {
  bool permissionGranted = true;
  int ensurePermissionCalls = 0;
  final List<_PostedNotif> posted = <_PostedNotif>[];
  final List<String> canceledTags = <String>[];
  final List<Set<String>> syncedApprovalTagSets = <Set<String>>[];
  PortableNotificationRoute? pendingLaunchRoute;
  void Function(PortableNotificationRoute route)? tapHandler;

  void simulateTap(PortableNotificationRoute route) {
    tapHandler?.call(route);
  }

  @override
  Future<bool> ensurePermission() async {
    ensurePermissionCalls += 1;
    return permissionGranted;
  }

  @override
  Future<bool> showNotification({
    required String tag,
    required String channel,
    required String title,
    required String body,
    required String routeKind,
    int convId = 0,
    int projId = 0,
    bool highRisk = false,
  }) async {
    posted.add(
      _PostedNotif(
        tag: tag,
        channel: channel,
        title: title,
        body: body,
        routeKind: routeKind,
        convId: convId,
        projId: projId,
        highRisk: highRisk,
      ),
    );
    return true;
  }

  @override
  Future<void> cancelNotification(String tag) async {
    canceledTags.add(tag);
  }

  @override
  Future<void> syncActiveApprovalTags(Set<String> activeTags) async {
    syncedApprovalTagSets.add(Set<String>.from(activeTags));
  }

  @override
  Future<PortableNotificationRoute?> consumePendingLaunchRoute() async {
    final PortableNotificationRoute? out = pendingLaunchRoute;
    pendingLaunchRoute = null;
    return out;
  }

  @override
  void setTapHandler(void Function(PortableNotificationRoute route)? onTap) {
    tapHandler = onTap;
  }
}

class _StubRpc implements PortableRpcClient {
  final List<({String method, Map<String, Object?> params})> calls =
      <({String method, Map<String, Object?> params})>[];
  FutureOr<Map<String, Object?>> Function(
    String method,
    Map<String, Object?> params,
  )? handler;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) async {
    calls.add((method: method, params: Map<String, Object?>.from(params)));
    if (handler != null) {
      return await handler!(method, params);
    }
    return const <String, Object?>{'ok': true};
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
  _FakeBridgeTransport(this.connectionId, this.endpoint, this.onRpc);

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  final Future<Map<String, Object?>> Function(
    String method,
    Map<String, Object?> params,
  ) onRpc;
  bool _closed = false;

  @override
  bool get isClosed => _closed;

  @override
  String get peerSpkiFingerprint => endpoint.spkiFingerprint;

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {}

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) =>
      onRpc(method, params);
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('PT-652-1: Portable Android Notifications & Cross-Device Badge Sync', () {
    test('decision_todo_answered immediately evicts pending todo by todo_id or decision_id', () {
      final _StubRpc rpc = _StubRpc();
      final TodosTasksNotifier tt = TodosTasksNotifier(
        const TodosTasksState(
          todos: <ApprovalTodoItem>[
            ApprovalTodoItem(
              todoId: 'td_101',
              projId: 10,
              convId: 20,
              botName: 'Worker',
              kind: 'decision',
              title: '选择部署方案',
              detail: '方案 A / B',
              createdAtLabel: '刚刚',
              payload: <String, Object?>{'decision_id': 'dec_99'},
            ),
            ApprovalTodoItem(
              todoId: 'td_102',
              projId: 10,
              convId: 20,
              botName: 'Worker',
              kind: 'decision',
              title: '确认发布节奏',
              detail: '今天 / 明天',
              createdAtLabel: '刚刚',
              payload: <String, Object?>{'decision_id': 'dec_100'},
            ),
          ],
          tasks: <PortableTaskItem>[],
          schedules: <PortableScheduleItem>[],
          vaultItems: <VaultMetadataItem>[],
          usageBuckets: <UsageBucketSummary>[],
        ),
        rpc: rpc,
      );
      addTearDown(tt.dispose);

      tt.applyTodoPush(<String, Object?>{
        'event': 'decision_todo_answered',
        'todo_id': 'td_101',
      });
      expect(tt.snapshotState.todos.map((ApprovalTodoItem t) => t.todoId), equals(<String>['td_102']));

      tt.applyTodoPush(<String, Object?>{
        'event': 'decision_todo_answered',
        'decision_uid': 'dec_100',
      });
      expect(tt.snapshotState.todos, isEmpty);
    });

    test('refreshDecisionsForProjects reconciles active projects, prunes projId<=0 on full success, preserves failed proj', () async {
      final _StubRpc rpc = _StubRpc();
      bool failProj2 = false;
      rpc.handler = (String method, Map<String, Object?> params) {
        if (method == 'task.decision.list') {
          final int pid = (params['proj_id'] as num?)?.toInt() ?? 0;
          if (pid == 1) {
            return <String, Object?>{
              'ok': true,
              'items': <Map<String, Object?>>[
                <String, Object?>{
                  'id': 'd_p1_open',
                  'proj_id': 1,
                  'title': 'P1 Open',
                  'status': 'OPEN',
                },
                <String, Object?>{
                  'id': 'd_p1_done',
                  'proj_id': 1,
                  'title': 'P1 Answered',
                  'status': 'ANSWERED',
                  'answered_option': 'A',
                },
              ],
            };
          }
          if (pid == 2) {
            if (failProj2) {
              return const <String, Object?>{'ok': false, 'error_code': -1};
            }
            return <String, Object?>{
              'ok': true,
              'items': <Map<String, Object?>>[
                <String, Object?>{
                  'id': 'd_p2_open',
                  'proj_id': 2,
                  'title': 'P2 Open',
                  'status': 'OPEN',
                },
              ],
            };
          }
        }
        return const <String, Object?>{'ok': true};
      };

      final TodosTasksNotifier tt = TodosTasksNotifier(
        const TodosTasksState(
          todos: <ApprovalTodoItem>[],
          tasks: <PortableTaskItem>[],
          schedules: <PortableScheduleItem>[],
          vaultItems: <VaultMetadataItem>[],
          usageBuckets: <UsageBucketSummary>[],
          decisions: <PendingDecisionItem>[
            PendingDecisionItem(
              id: 'd_orphan',
              projId: 0,
              title: 'Orphan',
              prompt: '',
              options: <String>['A'],
              botName: 'Bot',
            ),
            PendingDecisionItem(
              id: 'd_p2_prev',
              projId: 2,
              title: 'P2 Prev',
              prompt: '',
              options: <String>['A'],
              botName: 'Bot',
            ),
          ],
        ),
        rpc: rpc,
      );
      addTearDown(tt.dispose);

      // Partial failure on proj 2: replaces proj 1, keeps proj 2 & orphan intact.
      failProj2 = true;
      await tt.refreshDecisionsForProjects(<int>[1, 2, 1, 0]);
      expect(
        tt.snapshotState.decisions.map((PendingDecisionItem d) => d.id).toSet(),
        equals(<String>{'d_p1_open', 'd_p2_prev', 'd_orphan'}),
      );

      // All projects succeed: replaces proj 1 & proj 2 and prunes orphan projId <= 0.
      failProj2 = false;
      await tt.refreshDecisionsForProjects(<int>[1, 2]);
      expect(
        tt.snapshotState.decisions.map((PendingDecisionItem d) => d.id).toSet(),
        equals(<String>{'d_p1_open', 'd_p2_open'}),
      );
    });

    test('TOPIC_DEV sync_applied triggers multi-project reconcile & background TOPIC_MSG notifies with 0 loadHistory', () async {
      final List<({String method, Map<String, Object?> params})> rpcCalls =
          <({String method, Map<String, Object?> params})>[];
      const PrimaryEndpoint ep = PrimaryEndpoint(
        host: '127.0.0.1',
        port: 41689,
        spkiFingerprint: 'sha256:test',
        deviceId: 'dev_test_primary',
      );
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint e, int id) async => _FakeBridgeTransport(
          id,
          e,
          (String method, Map<String, Object?> params) async {
            rpcCalls.add((method: method, params: Map<String, Object?>.from(params)));
            if (method == 'sec.todo.list') {
              return const <String, Object?>{'ok': true, 'items': <Object?>[]};
            }
            if (method == 'task.decision.list') {
              return const <String, Object?>{'ok': true, 'items': <Object?>[]};
            }
            if (method == 'chat.snapshot') {
              return const <String, Object?>{'ok': true};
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
      expect(await connector.connect(ep, isTablet: false), isTrue);

      final WorkspaceNotifier ws = WorkspaceNotifier(
        const WorkspaceState(
          projects: <ProjectItem>[
            ProjectItem(id: 10, name: 'Active-1', managerBotId: 1, stages: <ProjectStage>[]),
            ProjectItem(id: 20, name: 'Active-2', managerBotId: 2, stages: <ProjectStage>[]),
            ProjectItem(id: 30, name: 'Archived', managerBotId: 3, stages: <ProjectStage>[], archived: true),
          ],
          groups: <BotGroupItem>[],
          bots: <BotItem>[
            BotItem(
              id: 1,
              projId: 10,
              groupId: 0,
              name: 'Alpha',
              roleTitle: 'Dev',
              vendorId: 'claude',
              modelId: 'sonnet',
              permMode: 'standard',
              execDeviceId: 'dev_test_primary',
              bindEpoch: 1,
            ),
          ],
          conversations: <ConversationItem>[
            ConversationItem(id: 100, projId: 10, title: 'Active Conv', isGroup: false, memberBotIds: <int>[1]),
            ConversationItem(id: 200, projId: 20, title: 'Bg Conv', isGroup: false, memberBotIds: <int>[2]),
          ],
          selectedProjectId: 10,
          selectedBotId: 1,
          selectedConvId: 100,
        ),
      );
      addTearDown(ws.dispose);
      final ChatNotifier chat = ChatNotifier(const ChatState.empty(), rpc: connector);
      addTearDown(chat.dispose);
      final PresenceNotifier presence = PresenceNotifier(const PresenceState.empty());
      addTearDown(presence.dispose);
      final TodosTasksNotifier tt = TodosTasksNotifier(const TodosTasksState.empty(), rpc: connector);
      addTearDown(tt.dispose);

      final ChatVisibilityGate gate = ChatVisibilityGate();
      gate.setForegroundPerspective(
        visible: true,
        perspective: ChatPerspective.dialog,
        convId: 100,
        botId: 1,
        visibleConvIds: const <int>{100},
      );

      final _FakeNotificationPlatform fakePlat = _FakeNotificationPlatform();
      final PortableNotificationService notifSvc =
          PortableNotificationService(platform: fakePlat);

      final void Function() unbind = bindPrimaryConnectorPushBridge(
        connector: connector,
        chatNotifier: chat,
        workspaceNotifier: ws,
        presenceNotifier: presence,
        todosTasksNotifier: tt,
        visibilityGate: gate,
        onIncomingMessagePush: (Map<String, Object?> payload, {required bool isForActiveConv}) {
          unawaited(
            notifSvc.notifyIncomingMessage(
              payload: payload,
              isForActiveConv: isForActiveConv,
              appBackgrounded: false,
              botDisplayName: 'Alpha',
              nowMs: 10000,
            ),
          );
        },
      );
      addTearDown(unbind);

      // 1) Background TOPIC_MSG on conv 200 triggers notification with 0 chat.msg.list loadHistory calls.
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicMsg,
        seq: 1,
        payload: const <String, Object?>{
          'event': 'msg_created',
          'conv_id': 200,
          'proj_id': 20,
          'sender_bot_id': 2,
          'body_text': '任务构建已完成，请验收',
        },
      );
      await Future<void>.delayed(const Duration(milliseconds: 20));
      expect(fakePlat.posted.length, equals(1));
      expect(fakePlat.posted.first.channel, equals(PortableNotificationService.channelMessages));
      expect(fakePlat.posted.first.tag, equals('msg:200'));
      expect(fakePlat.posted.first.convId, equals(200));
      expect(
        rpcCalls.where((c) => c.method == 'chat.msg.list'),
        isEmpty,
      );

      // 2) TOPIC_DEV sync_applied triggers debounced reconcile across non-archived projIds (10 & 20 only, NOT archived 30).
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicDev,
        seq: 1,
        payload: const <String, Object?>{
          'event': 'sync_applied',
        },
      );
      await Future<void>.delayed(const Duration(milliseconds: 280));
      final List<int> queriedDecisionProjs = rpcCalls
          .where((c) => c.method == 'task.decision.list')
          .map((c) => (c.params['proj_id'] as num?)?.toInt() ?? 0)
          .toList();
      expect(queriedDecisionProjs.toSet(), equals(<int>{10, 20}));
      expect(queriedDecisionProjs.contains(30), isFalse);
      expect(rpcCalls.any((c) => c.method == 'sec.todo.list'), isTrue);
    });

    testWidgets('syncAllFromCore cold-start queries decisions for all non-archived projects', (WidgetTester tester) async {
      final List<int> decisionProjIds = <int>[];
      final _StubRpc rpc = _StubRpc()
        ..handler = (String method, Map<String, Object?> params) {
          switch (method) {
            case 'chat.proj.list':
              return <String, Object?>{
                'ok': true,
                'items': <Map<String, Object?>>[
                  <String, Object?>{'id': 11, 'name': 'P11', 'archived': false},
                  <String, Object?>{'id': 22, 'name': 'P22', 'archived': false},
                  <String, Object?>{'id': 33, 'name': 'P33', 'archived': true},
                ],
              };
            case 'task.decision.list':
              final int pid = (params['proj_id'] as num?)?.toInt() ?? 0;
              decisionProjIds.add(pid);
              return <String, Object?>{
                'ok': true,
                'items': <Map<String, Object?>>[
                  <String, Object?>{
                    'id': 'dec_$pid',
                    'proj_id': pid,
                    'title': 'Decision $pid',
                    'status': 'OPEN',
                  },
                ],
              };
            default:
              return const <String, Object?>{'ok': true, 'items': <Object?>[]};
          }
        };

      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          primaryConnectorProvider.overrideWithValue(rpc),
        ],
      );
      addTearDown(container.dispose);

      await container.read(primarySessionControllerProvider).syncAllFromCore();
      expect(decisionProjIds.toSet(), equals(<int>{11, 22}));
      expect(decisionProjIds.contains(33), isFalse);
      expect(
        container.read(todosTasksProvider).decisions.map((PendingDecisionItem d) => d.id).toSet(),
        equals(<String>{'dec_11', 'dec_22'}),
      );
    });

    test('lockscreen redaction, secure_store generalization, 3s cooldown & stale toast clearance', () async {
      final _FakeNotificationPlatform fakePlat = _FakeNotificationPlatform();
      final PortableNotificationService svc =
          PortableNotificationService(platform: fakePlat);

      // 1) secure_store forces generic safe copy
      final String syntheticApiKey = <String>['sk', 'demoValue123456'].join('-');
      final String syntheticBearer = <String>['Bearer', 'demoJwtValue999'].join(' ');
      await svc.notifyCrossDeviceAlert(
        CrossDeviceAlertEvent(
          kind: 'todo',
          refId: 'td_sec_1',
          projId: 1,
          title: syntheticApiKey,
          subtitle: syntheticBearer,
          isHighRisk: true,
          createdAtMs: 1000,
        ),
        isSecureStore: true,
      );
      expect(fakePlat.posted.length, equals(1));
      expect(fakePlat.posted.first.body, equals(PortableNotificationService.secureStoreGenericBody));
      expect(fakePlat.posted.first.title.contains('demoValue'), isFalse);

      // 2) Token masking & 80-char truncation on normal messages
      final String syntheticGhToken = <String>['ghp', 'demo12345678'].join('_');
      final String syntheticJwt = <String>['eyJ', 'hbGciOiJIUzI1NiJ9.payload.sig'].join('');
      final String redacted = PortableNotificationService.sanitizeBody(
        'Line1\nLine2 $syntheticApiKey $syntheticBearer $syntheticGhToken $syntheticJwt',
      );
      expect(redacted.contains('\n'), isFalse);
      expect(redacted.contains('demoValue123456'), isFalse);
      expect(redacted.contains('demoJwtValue999'), isFalse);
      expect(redacted.contains('demo12345678'), isFalse);
      expect(redacted.contains('hbGciOiJIUzI1NiJ9'), isFalse);
      expect(redacted.contains('[已隐藏]'), isTrue);
      expect(redacted.length, lessThanOrEqualTo(80));

      // 3) Foreground active conv silent; background/inactive conv respects 3s cooldown
      final bool fgSkipped = await svc.notifyIncomingMessage(
        payload: const <String, Object?>{
          'conv_id': 50,
          'sender_bot_id': 7,
          'body_text': 'Active chat msg',
        },
        isForActiveConv: true,
        appBackgrounded: false,
        nowMs: 10000,
      );
      expect(fgSkipped, isFalse);

      final bool bgFirst = await svc.notifyIncomingMessage(
        payload: const <String, Object?>{
          'conv_id': 50,
          'sender_bot_id': 7,
          'body_text': 'First bg msg',
        },
        isForActiveConv: true,
        appBackgrounded: true,
        nowMs: 10000,
      );
      expect(bgFirst, isTrue);

      final bool bgThrottled = await svc.notifyIncomingMessage(
        payload: const <String, Object?>{
          'conv_id': 50,
          'sender_bot_id': 7,
          'body_text': 'Within 3s cooldown',
        },
        isForActiveConv: true,
        appBackgrounded: true,
        nowMs: 12500,
      );
      expect(bgThrottled, isFalse);

      final bool bgAfterCooldown = await svc.notifyIncomingMessage(
        payload: const <String, Object?>{
          'conv_id': 50,
          'sender_bot_id': 7,
          'body_text': 'After 3s cooldown',
        },
        isForActiveConv: true,
        appBackgrounded: true,
        nowMs: 13500,
      );
      expect(bgAfterCooldown, isTrue);

      // Permission requested lazily at most once per session
      expect(fakePlat.ensurePermissionCalls, equals(1));

      // 4) syncActiveApprovals sends only active todo/decision tags (never msg:*) & stale alert helper works
      await svc.syncActiveApprovals(
        todos: const <ApprovalTodoItem>[
          ApprovalTodoItem(
            todoId: 't1',
            projId: 1,
            convId: 1,
            botName: 'B',
            kind: 'tool_exec',
            title: 'T1',
            detail: '',
            createdAtLabel: '刚刚',
          ),
        ],
        decisions: const <PendingDecisionItem>[
          PendingDecisionItem(
            id: 'd1',
            projId: 1,
            title: 'D1',
            prompt: '',
            options: <String>['A'],
            botName: 'B',
          ),
          PendingDecisionItem(
            id: 'd_done',
            projId: 1,
            title: 'Done',
            prompt: '',
            options: <String>['A'],
            botName: 'B',
            answeredOption: 'A',
          ),
        ],
      );
      expect(
        fakePlat.syncedApprovalTagSets.last,
        equals(<String>{'todo:t1', 'decision:d1'}),
      );
      expect(
        PortableNotificationService.shouldClearStaleAlert(
          const CrossDeviceAlertEvent(
            kind: 'decision',
            refId: 'd_done',
            projId: 1,
            title: 'Done',
            createdAtMs: 1,
          ),
          todos: const <ApprovalTodoItem>[],
          decisions: const <PendingDecisionItem>[],
        ),
        isTrue,
      );
    });

    testWidgets('BotFlowPortableApp notification tap routes approval (clears fullscreen first) & message', (WidgetTester tester) async {
      final _FakeNotificationPlatform fakePlat = _FakeNotificationPlatform();
      final _StubRpc rpc = _StubRpc();

      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          primaryConnectorProvider.overrideWithValue(rpc),
          portableNotificationPlatformProvider.overrideWithValue(fakePlat),
        ],
      );
      addTearDown(container.dispose);

      container.read(accountProvider.notifier).applySyncedAccount(
            accountName: 'Tester',
            avatarJson: '',
            enrolled: true,
          );
      container.read(phoneFullScreenConvIdProvider.notifier).state = 88;
      container.read(phoneTabIndexProvider.notifier).state = 2;

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const BotFlowPortableApp(),
        ),
      );
      await tester.pump();

      // Approval tap clears full-screen conv first AND switches to Tab 1 Approvals
      fakePlat.simulateTap(
        const PortableNotificationRoute(routeKind: 'approval', projId: 10, tag: 'todo:1'),
      );
      await tester.pump();
      expect(container.read(phoneFullScreenConvIdProvider), isNull);
      expect(container.read(phoneTabIndexProvider), equals(1));

      // Message tap cancels msg:42 notification and opens conv 42
      fakePlat.simulateTap(
        const PortableNotificationRoute(routeKind: 'message', convId: 42, projId: 10, tag: 'msg:42'),
      );
      await tester.pump();
      expect(fakePlat.canceledTags, contains('msg:42'));
      expect(container.read(phoneFullScreenConvIdProvider), equals(42));
      expect(container.read(chatProvider).activeConvId, equals(42));

      // Cross-device settlement clears stale toast & syncs active approval tags
      container.read(todosTasksProvider.notifier).replaceState(
            const TodosTasksState(
              todos: <ApprovalTodoItem>[
                ApprovalTodoItem(
                  todoId: 'td_gone',
                  projId: 10,
                  convId: 42,
                  botName: 'Bot',
                  kind: 'tool_exec',
                  title: 'Pending op',
                  detail: '',
                  createdAtLabel: '刚刚',
                ),
              ],
              tasks: <PortableTaskItem>[],
              schedules: <PortableScheduleItem>[],
              vaultItems: <VaultMetadataItem>[],
              usageBuckets: <UsageBucketSummary>[],
            ),
          );
      container.read(crossDeviceAlertProvider.notifier).state = const CrossDeviceAlertEvent(
        kind: 'todo',
        refId: 'td_gone',
        projId: 10,
        title: 'Already handled on Desktop',
        createdAtMs: 1000,
      );
      await tester.pump();
      // Now cross-device settlement removes td_gone -> stale toast auto-clears & activeTags=[]
      container.read(todosTasksProvider.notifier).replaceState(
            const TodosTasksState.empty(),
          );
      await tester.pump();
      expect(container.read(crossDeviceAlertProvider), isNull);
      expect(fakePlat.syncedApprovalTagSets, isNotEmpty);
      expect(fakePlat.syncedApprovalTagSets.last, isEmpty);
    });

    test('MethodChannelNotificationPlatform silently degrades on MissingPluginException & PlatformException', () async {
      const MethodChannel ch = MethodChannel('botflow.native/test_missing_notif');
      final MethodChannelNotificationPlatform plat =
          MethodChannelNotificationPlatform(channel: ch);

      expect(await plat.ensurePermission(), isFalse);
      expect(
        await plat.showNotification(
          tag: 'todo:1',
          channel: 'botflow_approvals',
          title: 'T',
          body: 'B',
          routeKind: 'approval',
        ),
        isFalse,
      );
      await plat.cancelNotification('todo:1');
      await plat.syncActiveApprovalTags(<String>{'todo:1'});
      expect(await plat.consumePendingLaunchRoute(), isNull);
    });

    test('Android manifest, monochrome icon & Kotlin native bridge satisfy BF-652 static contracts', () {
      final String manifest =
          File('android/app/src/main/AndroidManifest.xml').readAsStringSync();
      expect(manifest, contains('android.permission.POST_NOTIFICATIONS'));

      final File iconFile =
          File('android/app/src/main/res/drawable/ic_stat_botflow.xml');
      expect(iconFile.existsSync(), isTrue);
      final String iconXml = iconFile.readAsStringSync();
      expect(iconXml, contains('android:width="24dp"'));
      expect(iconXml, contains('#FFFFFFFF'));

      final String bridgeKt =
          File('android/app/src/main/kotlin/io/botflow/mobile/BfNotificationBridge.kt')
              .readAsStringSync();
      expect(bridgeKt, contains('botflow_approvals'));
      expect(bridgeKt, contains('botflow_messages'));
      expect(bridgeKt, contains('tag.hashCode()'));
      expect(bridgeKt, contains('FLAG_IMMUTABLE'));
      expect(bridgeKt, contains('setAutoCancel(true)'));
      expect(bridgeKt, contains('VISIBILITY_PRIVATE'));
      expect(bridgeKt, contains('R.drawable.ic_stat_botflow'));
      expect(bridgeKt, contains('activeNotifications'));
      expect(bridgeKt, contains('startsWith("todo:")'));
      expect(bridgeKt, contains('startsWith("decision:")'));
      expect(bridgeKt, contains('hasNotificationPermission()'));

      final String mainActKt =
          File('android/app/src/main/kotlin/io/botflow/mobile/MainActivity.kt')
              .readAsStringSync();
      expect(mainActKt, contains('BfNotificationBridge'));
      expect(mainActKt, contains('setIntent(intent)'));
      expect(mainActKt, contains('onNewIntent'));
      expect(mainActKt, contains('notificationBridge?.onRequestPermissionsResult'));
      expect(mainActKt, contains('notificationBridge?.dispose()'));
    });
  });

  group('PT-670-1: Portable Shared 1s Ticker & Zero-Idle Invariants', () {
    setUp(() {
      SharedSecondTicker.instance.clear();
    });

    tearDown(() {
      SharedSecondTicker.instance.clear();
    });

    testWidgets('LivePhaseStatusLine + LiveTurnStreamBubble share 1 ticker, preserve hasActiveTimer, pause in bg & stop at 0', (WidgetTester tester) async {
      final int nowMs = DateTime.now().millisecondsSinceEpoch;
      final TurnStreamSnapshot activeSnap = TurnStreamSnapshot(
        convId: 77,
        botId: 9,
        turnId: 1,
        turnUid: 'u_77_1',
        active: true,
        phase: 'thinking',
        startedAtMs: nowMs - 2000,
        elapsedMs: 2000,
      );

      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          primaryConnectorProvider.overrideWithValue(_StubRpc()),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: Column(
                children: <Widget>[
                  LivePhaseStatusLine(snapshot: activeSnap),
                  LiveTurnStreamBubble(
                    snapshot: activeSnap,
                    botName: 'Coder',
                  ),
                ],
              ),
            ),
          ),
        ),
      );

      final LivePhaseStatusLineState phaseState =
          tester.state<LivePhaseStatusLineState>(find.byType(LivePhaseStatusLine));
      final LiveTurnStreamBubbleState bubbleState =
          tester.state<LiveTurnStreamBubbleState>(find.byType(LiveTurnStreamBubble));

      // Both active widgets share ONE ticker and keep hasActiveTimer == true.
      expect(phaseState.hasActiveTimer, isTrue);
      expect(bubbleState.hasActiveTimer, isTrue);
      expect(SharedSecondTicker.instance.subscriberCount, equals(2));
      expect(SharedSecondTicker.instance.isRunning, isTrue);

      // Backgrounding pauses the single shared timer immediately (0 background wakeups).
      SharedSecondTicker.instance.setBackgrounded(true);
      expect(SharedSecondTicker.instance.isRunning, isFalse);
      SharedSecondTicker.instance.setBackgrounded(false);
      expect(SharedSecondTicker.instance.isRunning, isTrue);

      // Watchdog (>120s silence) unsubscribes cleanly.
      final TurnStreamSnapshot staleSnap = TurnStreamSnapshot(
        convId: 77,
        botId: 9,
        turnId: 1,
        turnUid: 'u_77_1',
        active: true,
        phase: 'thinking',
        startedAtMs: nowMs - 130000,
        elapsedMs: 130000,
      );
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: Column(
                children: <Widget>[
                  LivePhaseStatusLine(snapshot: staleSnap),
                  LiveTurnStreamBubble(
                    snapshot: staleSnap,
                    botName: 'Coder',
                  ),
                ],
              ),
            ),
          ),
        ),
      );
      expect(phaseState.hasActiveTimer, isFalse);
      expect(bubbleState.hasActiveTimer, isFalse);
      expect(SharedSecondTicker.instance.subscriberCount, equals(0));
      expect(SharedSecondTicker.instance.isRunning, isFalse);
    });

    test('LivePhaseStatusLine & ChatStreamAndProcess contain 0 Timer.periodic occurrences', () {
      final String phaseSrc =
          File('lib/shared/widgets/live_phase_status_line.dart').readAsStringSync();
      final String streamSrc =
          File('lib/shared/widgets/chat_stream_and_process.dart').readAsStringSync();
      expect(phaseSrc, isNot(contains('Timer.periodic')));
      expect(streamSrc, isNot(contains('Timer.periodic')));
    });
  });
}

import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/main.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';

import 'support/test_fixtures.dart';

class _NoopPrimaryTransport implements PrimaryTransport {
  _NoopPrimaryTransport(this.endpoint, this.connectionId);

  @override
  final int connectionId;

  @override
  final PrimaryEndpoint endpoint;

  bool _closed = false;

  @override
  bool get isClosed => _closed;

  @override
  String get peerSpkiFingerprint => endpoint.spkiFingerprint;

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {}

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) async {
    return <String, Object?>{'ok': true};
  }

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }
}

class _SyncFakeTransport implements PrimaryTransport {
  _SyncFakeTransport({
    required this.connectionId,
    required this.endpoint,
  });

  @override
  final int connectionId;

  @override
  final PrimaryEndpoint endpoint;

  @override
  String get peerSpkiFingerprint => endpoint.spkiFingerprint;

  bool _closed = false;
  int snapshotCalls = 0;
  int convListCalls = 0;
  int historyCalls = 0;
  final List<int> historyConvIds = <int>[];
  String? lastSnapshotReason;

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
  }) async {
    if (method == 'chat.snapshot') {
      snapshotCalls += 1;
      lastSnapshotReason = params['reason']?.toString();
      return <String, Object?>{
        'projects': <Object?>[
          <String, Object?>{
            'id': 1,
            'name': '临时体验项目 · Demo',
            'manager_bot_id': 2,
          },
        ],
        'bots': <Object?>[
          <String, Object?>{
            'id': 2,
            'proj_id': 1,
            'name': '架构·青岚',
            'vendor': 'claude',
          },
        ],
      };
    }
    if (method == 'chat.conv.list') {
      convListCalls += 1;
      return <String, Object?>{
        'items': <Object?>[
          <String, Object?>{
            'id': 10,
            'proj_id': 1,
            'kind': 'direct',
            'title': '架构·青岚',
            'bots': <Object?>[2],
          },
        ],
      };
    }
    if (method == 'chat.msg.history') {
      historyCalls += 1;
      final int requestedConvId = (params['conv_id'] as num?)?.toInt() ?? 10;
      historyConvIds.add(requestedConvId);
      return <String, Object?>{
        'items': <Object?>[
          <String, Object?>{
            'id': 100 + historyCalls,
            'conv_id': requestedConvId,
            'conv_seq': historyCalls,
            'sender_type': 'human',
            'body_text': '跨设备实时同步消息',
            'status': 'done',
          },
        ],
      };
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }
}

void main() {
  test(
    'BF-364 push bridge debounces sync/sync_applied pushes and refreshes snapshot',
    () async {
      late _SyncFakeTransport transport;
      const PrimaryEndpoint ep = PrimaryEndpoint(
        deviceId: 'dev-mac-primary',
        host: '192.0.2.10',
        spkiFingerprint: 'aa:bb:cc:dd',
      );
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint target, int connId) async {
          transport = _SyncFakeTransport(connectionId: connId, endpoint: target);
          return transport;
        },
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

      final WorkspaceNotifier workspace = WorkspaceNotifier(
        const WorkspaceState.empty(),
        rpc: connector,
      );
      final ChatNotifier chat = ChatNotifier(
        const ChatState.empty(),
        rpc: connector,
      );
      final PresenceNotifier presence =
          PresenceNotifier(const PresenceState.empty());

      final void Function() unbind = bindPrimaryConnectorPushBridge(
        connector: connector,
        chatNotifier: chat,
        workspaceNotifier: workspace,
        presenceNotifier: presence,
      );
      addTearDown(unbind);

      // Burst of sync pushes across TOPIC_PROJ, TOPIC_BOT, TOPIC_MSG, TOPIC_DEV(sync_applied)
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicProj,
        seq: 1,
        payload: const <String, Object?>{'event': 'sync', 'proj_id': 0},
      );
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicBot,
        seq: 2,
        payload: const <String, Object?>{'event': 'sync'},
      );
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicMsg,
        seq: 3,
        payload: const <String, Object?>{'event': 'sync'},
      );
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicDev,
        seq: 4,
        payload: const <String, Object?>{'event': 'sync_applied', 'count': 28},
      );

      // Debounced — wait 300ms for single coalesced chat.snapshot('sync') + conv/history refresh
      await Future<void>.delayed(const Duration(milliseconds: 300));

      expect(transport.snapshotCalls, equals(1));
      expect(transport.lastSnapshotReason, equals('sync'));
      expect(transport.convListCalls, equals(1));
      expect(transport.historyCalls, equals(1));
      expect(workspace.state.projects.length, equals(1));
      expect(workspace.state.projects.first.name, equals('临时体验项目 · Demo'));
      expect(workspace.state.bots.length, equals(1));
      expect(workspace.state.bots.first.name, equals('架构·青岚'));
      expect(workspace.state.bots.first.isManager, isTrue);
      expect(workspace.state.conversations.length, equals(1));
      expect(workspace.state.selectedConvId, equals(10));
      expect(chat.state.messagesFor(10).length, equals(1));
      expect(chat.state.messagesFor(10).first.content, equals('跨设备实时同步消息'));

      // Lean TOPIC_MSG msg_created push without body_text triggers loadHistory instead of ghost bubble
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicMsg,
        seq: 5,
        payload: const <String, Object?>{
          'event': 'msg_created',
          'conv_id': 10,
          'msg_id': 101,
          'conv_seq': 2,
        },
      );
      await Future<void>.delayed(const Duration(milliseconds: 50));
      expect(transport.historyCalls, equals(2));
      expect(chat.state.messagesFor(10).every((m) => m.content.isNotEmpty), isTrue);

      // Open a different fullscreen chat (convId=99): sync refresh MUST NOT overwrite activeConvId
      // with liveConvs.first.id (10), and MUST reload history on 99!
      chat.selectConversation(99);
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicMsg,
        seq: 6,
        payload: const <String, Object?>{'event': 'sync'},
      );
      await Future<void>.delayed(const Duration(milliseconds: 300));
      expect(chat.activeConvId, equals(99));
      expect(transport.historyConvIds.last, equals(99));

      // Any TOPIC_MSG push for activeConvId (even without body_text or non-standard event) reloads history.
      final int beforeActivePush = transport.historyCalls;
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicMsg,
        seq: 7,
        payload: const <String, Object?>{
          'event': 'msg_finalized',
          'conv_id': 99,
        },
      );
      await Future<void>.delayed(const Duration(milliseconds: 50));
      expect(transport.historyCalls, equals(beforeActivePush + 1));
      expect(transport.historyConvIds.last, equals(99));
    },
  );

  testWidgets(
    'AppLifecycleState.resumed while enrolled immediately refreshes open active chat history and syncs stores',
    (WidgetTester tester) async {
      final List<({String method, Map<String, Object?> params})> rpcCalls =
          <({String method, Map<String, Object?> params})>[];
      final PortableRpcClient spyRpc = _ResumeSpyRpc(rpcCalls);
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: spyRpc,
          extra: <Override>[
            accountProvider.overrideWith(
              (Ref ref) => AccountNotifier(
                const AccountState.empty().copyWith(
                  accountName: 'qa-user',
                  enrolled: true,
                  primaryHost: '127.0.0.1',
                  primaryPort: 19000,
                ),
                rpc: spyRpc,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);
      container.read(phoneFullScreenConvIdProvider.notifier).state = 101;
      container.read(chatProvider.notifier).selectConversation(101);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const BotFlowPortableApp(),
        ),
      );
      await tester.pumpAndSettle();
      rpcCalls.clear();

      // Simulate returning from iOS/Android background while enrolled.
      tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.resumed);
      await tester.pumpAndSettle();

      expect(
        rpcCalls.any(
          (c) => c.method == 'chat.msg.history' && c.params['conv_id'] == 101,
        ),
        isTrue,
      );
      expect(
        rpcCalls.any((c) => c.method == 'chat.proj.list'),
        isTrue,
      );
      expect(container.read(chatProvider.notifier).activeConvId, equals(101));
    },
  );

  testWidgets(
    'BotFlowPortableApp auto-binds PrimaryConnector push topics in initState and unbinds on dispose',
    (WidgetTester tester) async {
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int connId) async =>
            _NoopPrimaryTransport(ep, connId),
        ed25519Verifier: ({
          required Uint8List publicKey,
          required Uint8List message,
          required String signatureHex,
        }) =>
            true,
        trustedGroupPublicKey: Uint8List(32),
      );
      addTearDown(connector.dispose);

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(rpcClient: connector),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const BotFlowPortableApp(),
        ),
      );
      await tester.pumpUiFrames();

      // Dispatch a real TOPIC_BOT push: must auto-sync into workspaceProvider.
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicBot,
        seq: 1,
        payload: <String, Object?>{
          'event': 'bot_updated',
          'bot_id': 101,
          'model_id': 'claude-opus-4-6',
          'reasoning_tier': 'high',
        },
      );
      await tester.pump();

      final BotItem? updated = container.read(workspaceProvider).botById(101);
      expect(updated?.modelId, equals('claude-opus-4-6'));
      expect(updated?.reasoningTier, equals('high'));

      // Unmount BotFlowPortableApp -> dispose() must teardown push subscriptions.
      await tester.pumpWidget(const SizedBox.shrink());
      await tester.pumpUiFrames();

      // Subsequent push MUST NOT mutate state after teardown.
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicBot,
        seq: 2,
        payload: <String, Object?>{
          'event': 'bot_updated',
          'bot_id': 101,
          'model_id': 'should-not-apply-after-dispose',
        },
      );
      expect(
        container.read(workspaceProvider).botById(101)?.modelId,
        equals('claude-opus-4-6'),
      );
    },
  );
}

class _ResumeSpyRpc implements PortableRpcClient {
  _ResumeSpyRpc(this.calls);

  final List<({String method, Map<String, Object?> params})> calls;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add((method: method, params: Map<String, Object?>.from(params)));
    if (method == 'chat.msg.history') {
      return <String, Object?>{
        'ok': true,
        'items': <Object?>[
          <String, Object?>{
            'id': 888,
            'conv_id': params['conv_id'] ?? 101,
            'conv_seq': 9,
            'sender_type': 'assistant',
            'body_text': '锁屏期间同步到达的新消息',
            'status': 'done',
          },
        ],
      };
    }
    return <String, Object?>{'ok': true, 'items': <Object?>[]};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

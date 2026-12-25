// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/main.dart';
import 'package:botflow_portable/plat/lifecycle_privacy_channel.dart';
import 'package:botflow_portable/shared/media/remote_media_controller.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/approval_library_widgets.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/remote_desktop_canvas.dart';

import 'support/test_fixtures.dart';

class _SpyRpcClient implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  final List<Map<String, Object?>> sensitiveCalls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'params': params,
      'linkId': linkId,
    });
    if (method == 'chat.msg.send') {
      return <String, Object?>{'ok': true, 'conv_seq': 77};
    }
    if (method == 'tool.attachment.save') {
      return <String, Object?>{'ok': true, 'attachment_id': 'att_audio_9'};
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async {
    sensitiveCalls.add(<String, Object?>{
      'linkId': linkId,
      'method': method,
      'params': params,
      'flags': DmFrameFlags.dmFrameFSensitive,
    });
    return <String, Object?>{'ok': true, 'vault_id': 'v_srv_1'};
  }
}

class _SpyMediaSocket implements MediaSocketTransport {
  bool killSent = false;
  bool _closed = false;

  @override
  bool get isClosed => _closed;

  @override
  Future<void> sendFrame(Uint8List frameBytes) async {}

  @override
  Future<void> sendKillAndCloseBounded({
    Duration timeout = const Duration(milliseconds: 50),
  }) async {
    killSent = true;
    _closed = true;
  }
}

void main() {
  testWidgets(
    'App paused lifecycle & RemoteDesktopCanvas disconnect fire real 0x04 MEDIA_KILL + sec.todo.answer(hand_back)',
    (WidgetTester tester) async {
      tester.view.physicalSize = const Size(1280, 900);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      final List<String> lifecycleCalls = <String>[];
      const MethodChannel mockLcChannel =
          MethodChannel('test.botflow/lifecycle_privacy_redteam');
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(mockLcChannel, (MethodCall call) async {
        lifecycleCalls.add(call.method);
        if (call.method == 'requestBgGrace') {
          return 42;
        }
        return null;
      });
      addTearDown(() {
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(mockLcChannel, null);
      });

      final _SpyRpcClient rpc = _SpyRpcClient();
      final _SpyMediaSocket socket = _SpyMediaSocket();
      final RemoteMediaController controller = RemoteMediaController(
        mediaSocket: socket,
        rpcClient: rpc,
      );

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            lifecyclePrivacyChannelProvider.overrideWithValue(
              LifecyclePrivacyChannel(methodChannel: mockLcChannel),
            ),
            activeRemoteSessionProvider.overrideWith(
              (Ref ref) => const ActiveRemoteSession(
                deviceId: 'dev-win-50',
                deviceName: 'Win11-Workstation',
                todoId: 'todo-tk-88',
              ),
            ),
            activeRemoteMediaControllerProvider.overrideWith(
              (Ref ref) => controller,
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const BotFlowPortableApp(),
        ),
      );
      await tester.pumpAndSettle();

      // Simulate OS pausing the app -> main.dart must trigger requestBgGrace -> 0x04 MEDIA_KILL -> endBgGrace.
      tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.paused);
      await tester.pumpAndSettle();

      expect(lifecycleCalls, containsAll(<String>['requestBgGrace', 'endBgGrace']));
      expect(lifecycleCalls, isNot(contains('setPrivacyBlur')));
      expect(socket.killSent, isTrue);
      expect(socket.isClosed, isTrue);
      expect(controller.inputLocked, isTrue);
      expect(find.byKey(const Key('privacy_blur_overlay')), findsNothing);
      expect(container.read(activeRemoteSessionProvider), isNull);
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'sec.todo.answer' &&
              (c['params'] as Map<String, Object?>)['action'] == 'hand_back',
        ),
        isTrue,
      );
    },
  );

  testWidgets(
    'VaultSubView sends real 0x04 sensitive upsert, clears input, and requires confirmation before delete',
    (WidgetTester tester) async {
      final _SpyRpcClient rpc = _SpyRpcClient();
      await tester.pumpWidget(
        ProviderScope(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
          child: const MaterialApp(
            home: Scaffold(body: VaultSubView()),
          ),
        ),
      );

      await tester.enterText(
        find.byKey(const Key('vault_label_input')),
        '生产环境令牌',
      );
      await tester.enterText(
        find.byKey(const Key('vault_secret_input')),
        's3cr3t-value',
      );
      await tester.tap(find.byKey(const Key('vault_submit_btn')));
      await tester.pumpAndSettle();

      expect(rpc.sensitiveCalls.length, equals(1));
      expect(rpc.sensitiveCalls.first['linkId'], equals(BfRpcIds.secVaultUpsert));
      expect(
        rpc.sensitiveCalls.first['flags'],
        equals(DmFrameFlags.dmFrameFSensitive),
      );
      final TextField secretField =
          tester.widget<TextField>(find.byKey(const Key('vault_secret_input')));
      expect(secretField.controller?.text, isEmpty);

      // Delete requires secondary confirmation dialog.
      await tester.tap(find.byKey(const Key('vault_delete_btn_v1')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('vault_delete_confirm_dialog')), findsOneWidget);
      expect(rpc.calls, isEmpty);

      await tester.tap(find.byKey(const Key('confirm_vault_delete_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'sec.vault.delete' &&
              c['linkId'] == BfRpcIds.secVaultDelete,
        ),
        isTrue,
      );
    },
  );

  testWidgets(
    'ApprovalInboxList sends exact action (deny/allow_once/allow_always) and blocks direct approval on secure_store',
    (WidgetTester tester) async {
      final _SpyRpcClient rpc = _SpyRpcClient();
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          primaryConnectorProvider.overrideWithValue(rpc),
          todosTasksProvider.overrideWith(
            (Ref ref) => TodosTasksNotifier(
              const TodosTasksState(
                todos: <ApprovalTodoItem>[
                  ApprovalTodoItem(
                    todoId: 't-normal',
                    projId: 1,
                    convId: 101,
                    botName: '架构师 Bot',
                    kind: 'tool_exec',
                    title: '执行常规命令',
                    detail: 'ls',
                    createdAtLabel: '刚刚',
                  ),
                  ApprovalTodoItem(
                    todoId: 't-sec',
                    projId: 1,
                    convId: 101,
                    botName: '架构师 Bot',
                    kind: 'secure_store',
                    title: '录入数据库密码',
                    detail: '需走安全录入弹层',
                    createdAtLabel: '刚刚',
                  ),
                ],
                tasks: <PortableTaskItem>[],
                schedules: <PortableScheduleItem>[],
                vaultItems: <VaultMetadataItem>[],
                usageBuckets: <UsageBucketSummary>[],
              ),
              rpc: rpc,
            ),
          ),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: ApprovalInboxList()),
          ),
        ),
      );

      // secure_store MUST NOT show allow_once or allow_always buttons.
      expect(find.byKey(const Key('todo_allow_once_t-sec')), findsNothing);
      expect(find.byKey(const Key('todo_allow_always_t-sec')), findsNothing);
      expect(find.byKey(const Key('todo_secure_entry_t-sec')), findsOneWidget);

      // Direct notifier call with allow_once on secure_store is also blocked.
      final bool blockedDirect = await container
          .read(todosTasksProvider.notifier)
          .answerTodo(todoId: 't-sec', action: 'allow_once');
      expect(blockedDirect, isFalse);

      // Normal todo: tap "总是允许" -> sends action='allow_always', is_human=true.
      await tester.tap(find.byKey(const Key('todo_allow_always_t-normal')));
      await tester.pumpAndSettle();
      expect(rpc.calls.length, equals(1));
      final Map<String, Object?> params =
          rpc.calls.first['params'] as Map<String, Object?>;
      expect(params['action'], equals('allow_always'));
      expect(params['is_human'], isTrue);

      // Open secure_store dialog and submit via 0x04 sensitive frame.
      await tester.tap(find.byKey(const Key('todo_secure_entry_t-sec')));
      await tester.pumpAndSettle();
      await tester.enterText(
        find.byKey(const Key('secure_store_dialog_secret_input')),
        'db-secret-999',
      );
      await tester.tap(find.byKey(const Key('secure_store_dialog_submit_btn')));
      await tester.pumpAndSettle();
      expect(rpc.sensitiveCalls.length, equals(1));
      expect(rpc.sensitiveCalls.first['linkId'], equals(BfRpcIds.secVaultSubmit));
    },
  );

  testWidgets(
    'ChatComposerBar stop calls agent.turn.cancel without faking presence, send calls chat.msg.send, audio calls AttachmentTransferService',
    (WidgetTester tester) async {
      final _SpyRpcClient rpc = _SpyRpcClient();
      final BotItem geminiBot = buildInitialWorkspaceState().botById(102)!;
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            audioAttachmentPickerProvider.overrideWithValue(
              () async => AudioUploadCandidate(
                fileName: 'voice.m4a',
                mimeType: 'audio/mp4',
                bytes: Uint8List.fromList(<int>[1, 2, 3, 4]),
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: ChatComposerBar(bot: geminiBot, convId: geminiBot.id),
            ),
          ),
        ),
      );

      // Bot 102 is busy (streaming) in initial presence; tap stop button.
      await tester.tap(find.byKey(const Key('composer_stop_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'agent.turn.cancel' &&
              c['linkId'] == BfRpcIds.agentTurnCancel,
        ),
        isTrue,
      );
      // Presence MUST remain streaming until real M2 TOPIC_BOT push arrives (zero local faking).
      expect(
        container.read(presenceProvider).forBot(102)?.status,
        equals(BotPresenceStatus.streaming),
      );

      // Audio menu item inside '+' popover runs real AttachmentTransferService -> tool.attachment.save(5700).
      await tester.tap(find.byKey(const Key('composer_attach_btn')));
      await tester.pumpAndSettle();
      await tester.tap(find.byKey(const Key('composer_attach_audio_item')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'tool.attachment.save' &&
              c['linkId'] == BfRpcIds.toolAttachmentSave,
        ),
        isTrue,
      );

      // Send draft runs real chat.msg.send(5910) with primary-assigned conv_seq=77.
      await tester.enterText(
        find.byKey(Key('chat_composer_input_${geminiBot.id}')),
        '真实发送测试',
      );
      await tester.tap(find.byKey(const Key('composer_send_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'chat.msg.send' &&
              c['linkId'] == BfRpcIds.chatMsgSend,
        ),
        isTrue,
      );
      expect(
        container.read(chatProvider).messagesFor(102).last.convSeq,
        equals(77),
      );
    },
  );

  testWidgets(
    'RemoteDesktopCanvas hand_back button invokes real 0x04 MEDIA_KILL + sec.todo.answer(hand_back)',
    (WidgetTester tester) async {
      final _SpyRpcClient rpc = _SpyRpcClient();
      final _SpyMediaSocket socket = _SpyMediaSocket();
      final RemoteMediaController controller = RemoteMediaController(
        mediaSocket: socket,
        rpcClient: rpc,
      );
      bool disconnectedCallbackFired = false;

      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: RemoteDesktopCanvas(
              deviceName: 'Win11-Workstation',
              todoId: 'todo-hb-7',
              controller: controller,
              onDisconnectComplete: () => disconnectedCallbackFired = true,
            ),
          ),
        ),
      );

      await tester.tap(find.byKey(const Key('remote_hand_back_btn')));
      await tester.pumpAndSettle();

      expect(socket.killSent, isTrue);
      expect(socket.isClosed, isTrue);
      expect(controller.inputLocked, isTrue);
      expect(disconnectedCallbackFired, isTrue);
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'sec.todo.answer' &&
              (c['params'] as Map<String, Object?>)['todo_id'] == 'todo-hb-7' &&
              (c['params'] as Map<String, Object?>)['action'] == 'hand_back',
        ),
        isTrue,
      );
    },
  );
}

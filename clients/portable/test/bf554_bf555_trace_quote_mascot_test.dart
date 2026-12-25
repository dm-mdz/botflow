import 'dart:convert';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/external_url_channel.dart';
import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/proto/http_ws_transport.dart';
import 'package:botflow_portable/shared/proto/lan_discovery_service.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/services/app_updater.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_push_helpers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/primary_session_helpers.dart';
import 'package:botflow_portable/shared/widgets/app_version_update_card.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/enroll_screen.dart';
import 'package:botflow_portable/shared/widgets/handoff_divider.dart';
import 'package:botflow_portable/shared/widgets/message_quote_widgets.dart';
import 'package:botflow_portable/shared/widgets/multi_quote_card.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';
import 'package:botflow_portable/shared/widgets/plush_look.dart';
import 'package:botflow_portable/shared/widgets/system_mascot.dart';
import 'package:botflow_portable/shared/widgets/turn_trace_divider.dart';

import 'support/test_fixtures.dart';

class _InMemorySecureStorage extends SecureStorageChannel {
  final Map<String, Uint8List> store = <String, Uint8List>{};

  @override
  Future<void> put(String key, Uint8List secretBytes) async {
    store[key] = Uint8List.fromList(secretBytes);
    zeroizeBytes(secretBytes);
  }

  @override
  Future<Uint8List?> get(String key) async {
    final Uint8List? v = store[key];
    return v == null ? null : Uint8List.fromList(v);
  }

  @override
  Future<void> delete(String key) async {
    store.remove(key);
  }
}

class _SyncAuditRpcClient implements PortableRpcClient {
  final List<String> methods = <String>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    methods.add(method);
    return switch (method) {
      'chat.proj.list' => <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{'id': 1, 'name': 'W4', 'manager_bot_id': 10},
          ],
        },
      'dev.cluster.status' => <String, Object?>{
          'ok': true,
          'primary_device_id': 'dev-mac-1',
          'cluster_epoch': 9,
          'account_name': 'architect',
        },
      'dev.node.list' => <String, Object?>{
          'ok': true,
          'nodes': <Object?>[
            <String, Object?>{
              'device_id': 'dev-mac-1',
              'name': 'Mac-Mini',
              'os': 'macos',
              'role': 'primary',
              'online': true,
            },
          ],
        },
      'acct.quota.get' => <String, Object?>{
          'ok': true,
          'vendor': 'claude',
          'buckets': <Object?>[
            <String, Object?>{'window': '5h', 'remaining_ratio': 0.8},
          ],
        },
      'acct.usage.query' => <String, Object?>{'ok': true, 'items': <Object?>[]},
      'sec.todo.list' => <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{
              'id': 'todo-1',
              'title': 'Approve build',
              'status': 'PENDING',
            },
          ],
        },
      'sec.vault.list' => <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{'id': 'v1', 'name': 'SSH Key'},
          ],
        },
      'task.schedule.list' => <String, Object?>{'ok': true, 'items': <Object?>[]},
      'chat.snapshot' => <String, Object?>{'ok': true, 'messages': <Object?>[]},
      'catalog.list' => <String, Object?>{
          'ok': true,
          'hidden_model_keys': <String>['claude:old-model'],
        },
      'voice.asr.config.get' => <String, Object?>{
          'ok': true,
          'mode': 'local',
          'enabled': true,
        },
      'chat.bot.list' => <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{'id': 10, 'proj_id': 1, 'name': '总监'},
          ],
        },
      'chat.conv.list' => <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{'id': 10, 'proj_id': 1, 'title': '主对话'},
          ],
        },
      'chat.msg.history' => <String, Object?>{'ok': true, 'items': <Object?>[]},
      _ => const <String, Object?>{'ok': true},
    };
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      const <String, Object?>{'ok': true};
}

class _RecordingExternalUrlChannel extends ExternalUrlChannel {
  final List<String> opened = <String>[];

  @override
  Future<bool> openUrl(String url) async {
    opened.add(url);
    return true;
  }
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-550: Portable tsnet removal, P2-1 sync destructuring, P2-2 external_url & migration', () {
    test('TC-W4-550-L1-05 (P2-1): syncAllStoresFromCore maps all 11 parallel RPCs accurately with zero removed tsnet RPCs', () async {
      final _SyncAuditRpcClient rpc = _SyncAuditRpcClient();
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          primaryConnectorProvider.overrideWithValue(rpc),
        ],
      );
      addTearDown(container.dispose);

      await container.read(primarySessionControllerProvider).syncAllFromCore();

      expect(rpc.methods.where((String m) => m.contains('tsnet')), isEmpty);
      expect(container.read(workspaceProvider).projects.length, equals(1));
      expect(container.read(clusterProvider).primaryDeviceId, equals('dev-mac-1'));
      expect(container.read(clusterProvider).nodes.length, equals(1));
      expect(container.read(accountProvider).accountName, equals('architect'));
      expect(container.read(accountProvider).quotaBuckets.length, equals(1));
      expect(container.read(todosTasksProvider).todos.length, equals(1));
      expect(container.read(todosTasksProvider).vaultItems.length, equals(1));
      expect(container.read(catalogProbedProvider), isTrue);
      expect(
        container.read(modelVisibilityProvider).hiddenModelKeys,
        contains('claude:old-model'),
      );
    });

    test('TC-W4-550-L1-05 (W4-L04): legacy via_tsnet saved config migrates smoothly to direct host:port & clears obsolete keys', () async {
      final _InMemorySecureStorage storage = _InMemorySecureStorage();
      final String legacyJson = jsonEncode(<String, Object?>{
        'host': '127.0.0.1',
        'port': 54321,
        'scheme': 'http',
        'auth_token': 'tok-legacy',
        'account_name': 'demo_user',
        'via_tsnet': true,
        'tsnet_target_host': '100.64.3.4',
        'tsnet_target_port': 41689,
      });
      await storage.put(
        PrimarySessionHelpers.storageKey,
        Uint8List.fromList(utf8.encode(legacyJson)),
      );

      final PrimaryConnectionConfig? migrated =
          await PrimarySessionHelpers.loadSavedConfig(storage);
      expect(migrated, isNotNull);
      expect(migrated!.host, equals('100.64.3.4'));
      expect(migrated.port, equals(41689));
      expect(migrated.accountName, equals('demo_user'));
      expect(migrated.authToken, equals('tok-legacy'));

      // Verify persisted JSON was rewritten cleanly without obsolete tsnet keys.
      final Uint8List? rawAfter = await storage.get(PrimarySessionHelpers.storageKey);
      expect(rawAfter, isNotNull);
      final Map<String, Object?> decodedAfter =
          (jsonDecode(utf8.decode(rawAfter!)) as Map<Object?, Object?>)
              .cast<String, Object?>();
      expect(decodedAfter['host'], equals('100.64.3.4'));
      expect(decodedAfter['port'], equals(41689));
      expect(decodedAfter.containsKey('via_tsnet'), isFalse);
      expect(decodedAfter.containsKey('tsnet_target_host'), isFalse);
      expect(decodedAfter.containsKey('tsnet_target_port'), isFalse);
    });

    test('TC-W4-550-L1-05 (P2-2): ExternalUrlChannel invokes botflow/external_url openUrl and blocks non-http schemes', () async {
      final List<MethodCall> calls = <MethodCall>[];
      const MethodChannel channel = MethodChannel(ExternalUrlChannel.channelName);
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, (MethodCall call) async {
        calls.add(call);
        return true;
      });
      addTearDown(() {
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(channel, null);
      });

      final ExternalUrlChannel ext = ExternalUrlChannel(channel: channel);
      expect(await ext.openUrl('https://github.com/botflow-ai/botflow/releases'), isTrue);
      expect(await ext.openUrl('javascript:alert(1)'), isFalse);
      expect(await ext.openUrl('file:///etc/passwd'), isFalse);
      expect(calls.length, equals(1));
      expect(calls.first.method, equals('openUrl'));
      expect(
        (calls.first.arguments as Map<Object?, Object?>)['url'],
        equals('https://github.com/botflow-ai/botflow/releases'),
      );
    });

    testWidgets('TC-W4-550-L1-05 (P2-2): AppVersionUpdateCard opens release link via externalUrlChannelProvider', (WidgetTester tester) async {
      final _RecordingExternalUrlChannel ext = _RecordingExternalUrlChannel();
      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            externalUrlChannelProvider.overrideWithValue(ext),
            appUpdateCheckerProvider.overrideWithValue(
              ({required String currentVersion}) async =>
                  const AppUpdateCheckResult(
                status: AppUpdateStatus.updateAvailable,
                currentVersion: '3.0.0',
                latestVersion: '3.1.0',
                releaseUrl: 'https://github.com/botflow-ai/botflow/releases/tag/v3.1.0',
                notes: 'W4 update',
              ),
            ),
          ],
          child: const MaterialApp(
            home: Scaffold(body: AppVersionUpdateCard(currentVersion: '3.0.0')),
          ),
        ),
      );
      await tester.tap(find.byKey(const Key('check_update_btn')));
      await tester.pumpAndSettle();
      await tester.tap(find.byKey(const Key('update_open_release_btn')));
      await tester.pumpAndSettle();

      expect(
        ext.opened,
        equals(<String>['https://github.com/botflow-ai/botflow/releases/tag/v3.1.0']),
      );
      expect(find.text('已在浏览器打开下载页'), findsOneWidget);
    });

    testWidgets(
      'BF-579 (A1): EnrollScreen LAN-only without manual direct host and LAN error classification',
      (WidgetTester tester) async {
        final ({EnrollmentErrorKind kind, String message}) netErr =
            PrimarySessionHelpers.classifyEnrollmentFailure(
          response: const <String, Object?>{'error_kind': 'network'},
          targetHost: '192.0.2.8',
          targetPort: 41689,
        );
        expect(netErr.kind, equals(EnrollmentErrorKind.networkUnreachable));
        expect(netErr.message, contains('在同一局域网下'));
        expect(netErr.message, isNot(contains('跨网')));

        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            ...buildTestFixtureOverrides(),
            lanDiscoveryServiceProvider.overrideWithValue(
              LanDiscoveryService(enableNetworkSocket: false),
            ),
          ],
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(
              home: Scaffold(body: EnrollScreen()),
            ),
          ),
        );
        await tester.pumpAndSettle();

        expect(find.byType(EnrollScreen), findsOneWidget);
        expect(find.byKey(const Key('enroll_direct_host_toggle')), findsNothing);
        expect(find.byKey(const Key('enroll_direct_host_input')), findsNothing);
      },
    );
  });

  group('BF-554: TurnTraceDivider, stream isolation & MultiQuoteCard', () {
    test('parseWireChatMessage & reducers handle turn_trace without settling active stream or colliding on turnId', () {
      final ChatMessage trace = parseWireChatMessage(
        <String, Object?>{
          'id': 502,
          'conv_id': 10,
          'conv_seq': 2,
          'sender_type': 'bot',
          'sender_bot_id': 101,
          'msg_kind': 'turn_trace',
          'body_text': '',
          'turn_id': 77,
          'thinking_text': '先检查日志结构',
          'thinking_ms': 1800,
          'blocks_json': jsonEncode(<Object?>[
            <String, Object?>{'seq': 1, 'kind': 'thinking', 'text': '先检查日志结构', 'ms': 1800},
            <String, Object?>{'seq': 2, 'kind': 'tool', 'name': 'run_cmd', 'status': 'done', 'summary': 'ok'},
          ]),
          'card_json': jsonEncode(<String, Object?>{
            'segment': true,
            'trace': true,
            'step_count': 2,
            'thinking_ms': 1800,
          }),
        },
        fallbackConvId: 10,
      );
      expect(trace.isTurnTrace, isTrue);
      expect(trace.isSystemMessage, isFalse);
      expect(trace.traceStepCount, equals(2));
      expect(trace.traceThinkingMs, equals(1800));
      expect(trace.blocks.length, equals(2));

      // Active stream MUST NOT be cleared when a turn_trace message push arrives.
      const ChatState initial = ChatState(
        activeConvId: 10,
        messagesByConv: <int, List<ChatMessage>>{},
        queuedByConv: <int, List<QueuedMessage>>{},
        draftsByConv: <int, String>{},
        usageByConv: <int, ContextUsage>{},
        compactionsByConv: <int, List<CompactionMarker>>{},
        streamsByConv: <int, TurnStreamSnapshot>{
          10: TurnStreamSnapshot(
            convId: 10,
            botId: 101,
            turnId: 77,
            active: true,
            phase: 'thinking',
            startedAtMs: 1000,
          ),
        },
      );
      final ChatState afterTrace = reduceApplyMessagePush(
        initial,
        <String, Object?>{
          'id': 502,
          'conv_id': 10,
          'conv_seq': 2,
          'sender_type': 'bot',
          'sender_bot_id': 101,
          'msg_kind': 'turn_trace',
          'body_text': '',
          'turn_id': 77,
          'card_json': '{"segment":true,"trace":true,"step_count":2,"thinking_ms":1800}',
        },
      );
      expect(afterTrace.streamsByConv[10]?.active, isTrue);
      expect(afterTrace.messagesFor(10).single.isTurnTrace, isTrue);

      // Terminal done stream MUST NOT attach to the turn_trace row when final msg is absent.
      final ChatState? wronglyAttached = reduceAttachTerminalStreamToMessage(
        afterTrace,
        10,
        const TurnStreamSnapshot(
          convId: 10,
          botId: 101,
          turnId: 77,
          active: false,
          phase: 'done',
          startedAtMs: 1000,
          elapsedMs: 3200,
        ),
      );
      expect(wronglyAttached, isNull);

      // StreamTimelineNotifier records flushed_msg_id on turn_segment_reset.
      final StreamTimelineNotifier timeline =
          StreamTimelineNotifier(const StreamTimelineState.empty());
      timeline.applyTurnStreamPush(<String, Object?>{
        'conv_id': 10,
        'bot_id': 101,
        'turn_id': 77,
        'kind': 'tool_step',
        'tool_id': 't1',
        'name': 'read_file',
        'status': 'done',
      });
      timeline.applyTurnStreamPush(<String, Object?>{
        'conv_id': 10,
        'bot_id': 101,
        'turn_id': 77,
        'kind': 'turn_segment_reset',
        'flushed_msg_id': 502,
        'flushed_kind': 'turn_trace',
      });
      expect(timeline.snapshotState.flushedMsgIds, contains(502));
      expect(timeline.snapshotState.blocksForMessage(502).length, equals(1));
    });

    testWidgets('TC-W4-554-L1-07: ChatMessageList renders TurnTraceDivider (zero empty row), skips adjacent single quote across trace, and expands MultiQuoteCard', (WidgetTester tester) async {
      final ChatNotifier chat = ChatNotifier(const ChatState.empty());
      const ChatMessage u1 = ChatMessage(
        convId: 20,
        convSeq: 1,
        msgId: 101,
        clientMsgId: 'u1',
        senderName: '我',
        isUser: true,
        content: '第一条需求',
        createdAtMs: 1700000001000,
      );
      const ChatMessage trace1 = ChatMessage(
        convId: 20,
        convSeq: 2,
        msgId: 102,
        clientMsgId: 'tr1',
        senderName: '研发 Bot',
        isUser: false,
        senderBotId: 101,
        msgKind: 'turn_trace',
        content: '',
        createdAtMs: 1700000002000,
        traceStepCount: 2,
        traceThinkingMs: 1500,
        blocks: <StreamTimelineBlock>[
          StreamTimelineBlock(seq: 1, kind: 'thinking', text: '分析需求中'),
          StreamTimelineBlock(seq: 2, kind: 'tool', name: 'read_file', status: 'done', summary: 'ok'),
        ],
      );
      const ChatMessage mAdjacent = ChatMessage(
        convId: 20,
        convSeq: 3,
        msgId: 103,
        clientMsgId: 'm_adj',
        senderName: '研发 Bot',
        isUser: false,
        senderBotId: 101,
        content: '紧邻单条回复',
        createdAtMs: 1700000003000,
        fedMsgIds: <int>[101],
        replyToMsgId: 101,
      );
      const ChatMessage u2 = ChatMessage(
        convId: 20,
        convSeq: 4,
        msgId: 104,
        clientMsgId: 'u2',
        senderName: '我',
        isUser: true,
        content: '第二条补充',
        createdAtMs: 1700000004000,
      );
      const ChatMessage u3Withdrawn = ChatMessage(
        convId: 20,
        convSeq: 5,
        msgId: 105,
        clientMsgId: 'u3w',
        senderName: '我',
        isUser: true,
        content: '已撤回的补充',
        queueState: 'WITHDRAWN',
        createdAtMs: 1700000005000,
      );
      const ChatMessage mMulti = ChatMessage(
        convId: 20,
        convSeq: 6,
        msgId: 106,
        clientMsgId: 'm_multi',
        senderName: '研发 Bot',
        isUser: false,
        senderBotId: 101,
        content: '合并答复结果',
        createdAtMs: 1700000006000,
        fedMsgIds: <int>[101, 104, 105, 999],
        replyToMsgId: 101,
      );

      for (final ChatMessage m in const <ChatMessage>[
        u1,
        trace1,
        mAdjacent,
        u2,
        u3Withdrawn,
        mMulti,
      ]) {
        chat.upsertMessage(m);
      }

      await tester.pumpWidget(
        ProviderScope(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              chatProvider.overrideWith((Ref ref) => chat),
            ],
          ),
          child: const MaterialApp(
            home: Scaffold(
              body: ChatMessageList(convId: 20, v21MobileStyle: true),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      // 1. TurnTraceDivider renders compact row; zero PhoneChatMessageRow for trace1.
      expect(find.byType(TurnTraceDivider), findsOneWidget);
      expect(find.byKey(const Key('msg_turn_trace_102')), findsOneWidget);
      expect(find.byKey(const Key('bot_reply_tr1')), findsNothing);
      expect(find.textContaining('阶段过程 · 已完成 2 个步骤 · 思考 1.5s'), findsOneWidget);

      // Tap TurnTraceDivider -> expands detail timeline.
      await tester.tap(find.byKey(const Key('msg_turn_trace_toggle_102')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('msg_turn_trace_detail_102')), findsOneWidget);

      // 2. Single quote across turn_trace is visually adjacent -> hidden!
      expect(find.byKey(const Key('msg_quote_card_m_adj')), findsNothing);

      // 3. MultiQuoteCard aggregates u1 + u2 + unloaded #999 (filtering out WITHDRAWN #105).
      expect(find.byType(MultiQuoteCard), findsOneWidget);
      expect(find.byKey(const Key('msg_multi_quote_card_m_multi')), findsOneWidget);
      expect(find.text('回复 3 条消息'), findsOneWidget);
      expect(find.text('+2 条'), findsOneWidget);

      // Expand MultiQuoteCard -> shows u1, u2, and unloaded placeholder '历史消息 #999'.
      await tester.tap(find.byKey(const Key('msg_multi_quote_toggle_m_multi')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('msg_multi_quote_list_m_multi')), findsOneWidget);
      expect(find.byKey(const Key('msg_multi_quote_item_m_multi_101')), findsOneWidget);
      expect(find.byKey(const Key('msg_multi_quote_item_m_multi_104')), findsOneWidget);
      expect(find.byKey(const Key('msg_multi_quote_item_m_multi_999')), findsOneWidget);
      expect(find.textContaining('历史消息 #999'), findsOneWidget);

      // Tap u1 inside MultiQuoteCard -> jumps cleanly with zero exception.
      await tester.tap(find.byKey(const Key('msg_multi_quote_item_m_multi_101')));
      await tester.pump(const Duration(milliseconds: 300));
    });

    test('resolveMessageQuoteGroup hides card when all fedMsgIds are WITHDRAWN', () {
      const ChatMessage w1 = ChatMessage(
        convId: 1,
        convSeq: 1,
        msgId: 11,
        clientMsgId: 'w1',
        senderName: '我',
        isUser: true,
        content: '撤回1',
        queueState: 'WITHDRAWN',
        createdAtMs: 1,
      );
      const ChatMessage reply = ChatMessage(
        convId: 1,
        convSeq: 2,
        msgId: 12,
        clientMsgId: 'r1',
        senderName: 'Bot',
        isUser: false,
        content: '答复',
        fedMsgIds: <int>[11],
        createdAtMs: 2,
      );
      final group = resolveMessageQuoteGroup(reply, const <ChatMessage>[w1, reply]);
      expect(group.singleQuote, isNull);
      expect(group.multiQuotes, isEmpty);
    });
  });

  group('BF-555: Official orange cloud system mascot & deterministic major.minor outfit', () {
    test('TC-W4-555-L1-03: deterministic major.minor mapping matches Desktop table & ignores patch jitter', () {
      for (final String v in const <String>[
        '3.0.0',
        '3.0.7',
        '3.1.0',
        '3.1.9-rc1',
        '3.2.0',
        '4.0.1',
        '',
        'invalid',
      ]) {
        final PlushLook look = getSystemMascotLook(v);
        expect(look.shape, equals('cloud'));
        expect(look.color, equals('#FF8A3D'));
        expect(look.eyes, equals('sparkle'));
        expect(look.eyewear, isNull);
        expect(look.accessories.length, equals(1));
      }

      // Same major.minor with different patches map to identical accessory.
      expect(resolveSystemMascotAccessory('3.0.0'), equals('hoodie'));
      expect(resolveSystemMascotAccessory('3.0.7'), equals('hoodie'));
      expect(resolveSystemMascotAccessory('3.1.0'), equals('vest'));
      expect(resolveSystemMascotAccessory('3.1.9-rc1'), equals('vest'));
      expect(resolveSystemMascotAccessory('3.2.0'), equals('beret_small'));
      expect(resolveSystemMascotAccessory('4.0.1'), equals('beanie'));
      expect(resolveSystemMascotAccessory(''), equals('hoodie'));
      expect(resolveSystemMascotAccessory('invalid'), equals('hoodie'));
    });

    testWidgets('TC-W4-555-L1-03: system mascot renders strictly on system messages and never on turn_trace, session_handoff, or normal Bot', (WidgetTester tester) async {
      final ChatNotifier chat = ChatNotifier(const ChatState.empty());
      final ChatMessage sysMsg = parseWireChatMessage(
        <String, Object?>{
          'id': 301,
          'conv_id': 30,
          'conv_seq': 1,
          'sender_type': 'system',
          'sender_name': 'BotFlow 系统',
          'msg_kind': 'text',
          'body_text': '系统升级提醒',
        },
        fallbackConvId: 30,
      );
      const ChatMessage traceMsg = ChatMessage(
        convId: 30,
        convSeq: 2,
        msgId: 302,
        clientMsgId: 'tr_302',
        senderName: 'Bot',
        isUser: false,
        msgKind: 'turn_trace',
        content: '',
        createdAtMs: 1700000002000,
        traceStepCount: 1,
      );
      const ChatMessage handoffMsg = ChatMessage(
        convId: 30,
        convSeq: 3,
        msgId: 303,
        clientMsgId: 'ho_303',
        senderName: '系统',
        isUser: false,
        msgKind: 'session_handoff',
        content: '上下文已交接',
        createdAtMs: 1700000003000,
      );
      const ChatMessage botMsg = ChatMessage(
        convId: 30,
        convSeq: 4,
        msgId: 304,
        clientMsgId: 'bot_304',
        senderName: '架构师 Bot',
        isUser: false,
        senderBotId: 101,
        content: '正常 Bot 回复',
        createdAtMs: 1700000004000,
      );

      for (final ChatMessage m in <ChatMessage>[sysMsg, traceMsg, handoffMsg, botMsg]) {
        chat.upsertMessage(m);
      }

      for (final bool mobileStyle in const <bool>[true, false]) {
        await tester.pumpWidget(
          ProviderScope(
            overrides: buildTestFixtureOverrides(
              extra: <Override>[
                chatProvider.overrideWith((Ref ref) => chat),
              ],
            ),
            child: MaterialApp(
              home: Scaffold(
                body: ChatMessageList(convId: 30, v21MobileStyle: mobileStyle),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        final Finder mascotFinder =
            find.byKey(Key('system_mascot_avatar_${sysMsg.clientMsgId}'));
        expect(mascotFinder, findsOneWidget);
        final PlushAvatar mascotAvatar = tester.widget<PlushAvatar>(mascotFinder);
        expect(mascotAvatar.accentColor, equals(const Color(0xFFFF8A3D)));
        expect(mascotAvatar.showStatus, isFalse);
        final PlushLook? look = PlushLook.tryParseAvatarJson(mascotAvatar.avatarJson);
        expect(look?.shape, equals('cloud'));
        expect(look?.color, equals('#FF8A3D'));
        expect(look?.eyes, equals('sparkle'));

        // Strictly zero mascot avatars on turn_trace, session_handoff, or normal Bot.
        expect(find.byKey(const Key('system_mascot_avatar_tr_302')), findsNothing);
        expect(find.byKey(const Key('system_mascot_avatar_ho_303')), findsNothing);
        expect(find.byKey(const Key('system_mascot_avatar_bot_304')), findsNothing);
        expect(find.byType(TurnTraceDivider), findsOneWidget);
        expect(find.byType(HandoffDivider), findsOneWidget);
      }
    });
  });
}

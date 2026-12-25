import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_push_helpers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/live_phase_status_line.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

class _StubHistoryRpc implements PortableRpcClient {
  _StubHistoryRpc(this.historyItems);

  final List<Map<String, Object?>> historyItems;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    Duration timeout = const Duration(seconds: 15),
  }) async {
    if (method == 'chat.msg.history') {
      return <String, Object?>{
        'ok': true,
        'has_more': false,
        'items': historyItems,
      };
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

WorkspaceState _makeWorkspace({int convId = 606, int botId = 505}) {
  return WorkspaceState(
    projects: const <ProjectItem>[
      ProjectItem(
        id: 1,
        name: 'TestProj',
        managerBotId: 505,
        stages: <ProjectStage>[],
      ),
    ],
    groups: const <BotGroupItem>[],
    bots: <BotItem>[
      BotItem(
        id: botId,
        projId: 1,
        groupId: 0,
        name: 'AlphaBot',
        roleTitle: 'Dev',
        vendorId: 'agy',
        modelId: 'gemini-3',
        permMode: 'ask',
        execDeviceId: 'dev_mac',
        bindEpoch: 1,
        accentColorValue: 0xFF3B82F6,
      ),
    ],
    conversations: <ConversationItem>[
      ConversationItem(
        id: convId,
        projId: 1,
        kind: 'dm_human',
        title: 'AlphaBot',
        isGroup: false,
        memberBotIds: <int>[botId],
      ),
    ],
    selectedProjectId: 1,
    selectedBotId: botId,
    selectedConvId: convId,
  );
}

void main() {
  group('Stream phase visibility on Phone & Tablet single-source rows', () {
    testWidgets(
      'Phone & Tablet single-source streaming row renders real phase + live timer with zero double bubbles',
      (WidgetTester tester) async {
        final int nowMs = DateTime.now().millisecondsSinceEpoch;
        final int startedMs = nowMs - 3200;

        for (final bool isPhone in <bool>[true, false]) {
          final ChatNotifier chatNotifier = ChatNotifier(const ChatState.empty());
          chatNotifier.selectConversation(606);
          chatNotifier.upsertMessage(
            ChatMessage(
              convId: 606,
              convSeq: 1,
              msgId: 100,
              clientMsgId: 'srv_606_100',
              senderName: '我',
              isUser: true,
              content: 'hello',
              createdAtMs: startedMs - 500,
            ),
          );
          // Persisted pre-created streaming assistant row (msgId > 0, msgStatus == 'streaming')
          chatNotifier.upsertMessage(
            ChatMessage(
              convId: 606,
              convSeq: 2,
              msgId: 101,
              senderBotId: 505,
              turnId: 77,
              clientMsgId: 'srv_606_101',
              senderName: 'AlphaBot',
              isUser: false,
              content: '',
              createdAtMs: startedMs,
              msgStatus: 'streaming',
              status: 'streaming',
              isStreaming: true,
            ),
          );
          // Passive observer phase event (msg_id=0, turn_id=0)
          chatNotifier.applyTurnStreamPush(
            <String, Object?>{
              'kind': 'phase',
              'conv_id': 606,
              'bot_id': 505,
              'turn_id': 0,
              'msg_id': 0,
              'phase': 'connecting',
              'started_at_ms': startedMs,
            },
            nowMs: nowMs,
          );

          await tester.pumpWidget(
            ProviderScope(
              key: ValueKey<bool>(isPhone),
              overrides: <Override>[
                chatProvider.overrideWith((Ref ref) => chatNotifier),
                workspaceProvider.overrideWith(
                  (Ref ref) => WorkspaceNotifier(_makeWorkspace()),
                ),
              ],
              child: MaterialApp(
                home: Scaffold(
                  body: ChatMessageList(
                    convId: 606,
                    v21MobileStyle: isPhone,
                  ),
                ),
              ),
            ),
          );
          await tester.pump();

          // Zero double bubbles: LiveTurnStreamBubble must be hidden while single-source row renders
          expect(find.byType(LiveTurnStreamBubble), findsNothing);
          expect(find.byType(LivePhaseStatusLine), findsOneWidget);
          expect(find.textContaining('流式输出中…'), findsNothing);

          final Text phaseText = tester.widget<Text>(
            find.byKey(const Key('live_turn_phase_label')),
          );
          expect(phaseText.data, contains('正在连接引擎…'));
          expect(phaseText.data, contains('3s'));

          final LivePhaseStatusLineState lineState =
              tester.state<LivePhaseStatusLineState>(
            find.byType(LivePhaseStatusLine),
          );
          expect(lineState.hasActiveTimer, isTrue);

          // Advance phase -> thinking
          chatNotifier.applyTurnStreamPush(
            <String, Object?>{
              'kind': 'phase',
              'conv_id': 606,
              'bot_id': 505,
              'turn_id': 0,
              'msg_id': 0,
              'phase': 'thinking',
              'started_at_ms': startedMs,
            },
            nowMs: nowMs + 1000,
          );
          await tester.pump();
          final Text thinkingText = tester.widget<Text>(
            find.byKey(const Key('live_turn_phase_label')),
          );
          expect(thinkingText.data, contains('等待首字响应…'));

          // Terminal done clears LivePhaseStatusLine and stops timer
          chatNotifier.applyTurnStreamPush(
            <String, Object?>{
              'kind': 'done',
              'conv_id': 606,
              'bot_id': 505,
              'turn_id': 0,
              'msg_id': 0,
              'elapsed_ms': 4200,
            },
            nowMs: nowMs + 1000,
          );
          await tester.pump();
          expect(find.byType(LivePhaseStatusLine), findsNothing);
          expect(find.byType(LiveTurnStreamBubble), findsNothing);
          expect(chatNotifier.state.streamsByConv[606], isNull);
          expect(
            chatNotifier.state.messagesFor(606).last.isStreamingStatus,
            isFalse,
          );
        }
      },
    );

    testWidgets(
      'Passive observer phase (msg_id=0, turn_id=0) before persisted row arrives renders LiveTurnStreamBubble',
      (WidgetTester tester) async {
        final int nowMs = DateTime.now().millisecondsSinceEpoch;
        final ChatNotifier chatNotifier = ChatNotifier(const ChatState.empty());
        chatNotifier.selectConversation(606);
        chatNotifier.applyTurnStreamPush(
          <String, Object?>{
            'kind': 'phase',
            'conv_id': 606,
            'bot_id': 505,
            'turn_id': 0,
            'msg_id': 0,
            'phase': 'waking',
            'started_at_ms': nowMs,
          },
          nowMs: nowMs,
        );

        await tester.pumpWidget(
          ProviderScope(
            overrides: <Override>[
              chatProvider.overrideWith((Ref ref) => chatNotifier),
              workspaceProvider.overrideWith(
                (Ref ref) => WorkspaceNotifier(_makeWorkspace()),
              ),
            ],
            child: const MaterialApp(
              home: Scaffold(
                body: ChatMessageList(convId: 606, v21MobileStyle: true),
              ),
            ),
          ),
        );
        await tester.pump();

        expect(find.byType(LiveTurnStreamBubble), findsOneWidget);
        expect(find.textContaining('正在唤醒引擎…'), findsOneWidget);
      },
    );

    test(
      'Mid-stream loadHistory and sync chat.snapshot (without active_turns) preserve live phase & startedAtMs',
      () async {
        final int t0 = 1700000000000;
        final _StubHistoryRpc rpc = _StubHistoryRpc(<Map<String, Object?>>[
          <String, Object?>{
            'id': 100,
            'conv_id': 606,
            'conv_seq': 1,
            'sender_type': 'human',
            'body_text': 'hi',
            'status': 'done',
            'created_ms': t0 - 1000,
          },
          <String, Object?>{
            'id': 101,
            'conv_id': 606,
            'conv_seq': 2,
            'sender_type': 'bot',
            'sender_bot_id': 505,
            'body_text': '',
            'status': 'streaming',
            'turn_id': 77,
            'created_ms': t0,
          },
        ]);
        final ChatNotifier notifier = ChatNotifier(
          const ChatState.empty(),
          rpc: rpc,
        );

        notifier.applyTurnStreamPush(
          <String, Object?>{
            'kind': 'phase',
            'conv_id': 606,
            'bot_id': 505,
            'turn_id': 0,
            'msg_id': 0,
            'phase': 'thinking',
            'started_at_ms': t0,
          },
          nowMs: t0 + 1500,
        );

        // 1. Mid-stream loadHistory must NOT wipe streamsByConv[606]
        await notifier.loadHistory(convId: 606, botDisplayName: 'AlphaBot');
        expect(notifier.state.streamsByConv[606]?.active, isTrue);
        expect(notifier.state.streamsByConv[606]?.phase, 'thinking');
        expect(notifier.state.streamsByConv[606]?.startedAtMs, t0);

        // 2. Sync chat.snapshot (C11 format: no `active_turns`, busy presence) must NOT wipe live stream
        notifier.applySnapshot(<String, Object?>{
          'ok': true,
          'projects': const <Object?>[],
          'bots': const <Object?>[],
          'presences': <Object?>[
            <String, Object?>{
              'bot_id': 505,
              'state': 2,
              'state_name': 'THINKING',
              'conv_id': 606,
            },
          ],
        });
        expect(notifier.state.streamsByConv[606]?.active, isTrue);
        expect(notifier.state.streamsByConv[606]?.phase, 'thinking');

        // 3. Sync chat.snapshot with no `active_turns` and empty presences also preserves active stream
        notifier.applySnapshot(<String, Object?>{
          'ok': true,
          'projects': const <Object?>[],
          'bots': const <Object?>[],
        });
        expect(notifier.state.streamsByConv[606]?.active, isTrue);

        // 4. Authoritative snapshot reporting bot IDLE DOES clear stale zombie stream
        notifier.applySnapshot(<String, Object?>{
          'ok': true,
          'presences': <Object?>[
            <String, Object?>{
              'bot_id': 505,
              'state': 0,
              'state_name': 'IDLE',
              'conv_id': 0,
            },
          ],
        });
        expect(notifier.state.streamsByConv[606], isNull);
      },
    );

    test(
      'Fresh passive observer turn (turn_id=0) after settled done turn resets content & thinkingText',
      () {
        final TurnStreamSnapshot settled = const TurnStreamSnapshot(
          convId: 606,
          botId: 505,
          turnId: 0,
          active: false,
          phase: 'done',
          startedAtMs: 1000,
          elapsedMs: 2500,
          finishedAtMs: 3500,
          content: 'old reply',
          thinkingText: 'old thought',
        );
        final TurnStreamSnapshot? fresh = reduceTurnStreamPush(
          existing: settled,
          payload: <String, Object?>{
            'kind': 'phase',
            'conv_id': 606,
            'bot_id': 505,
            'turn_id': 0,
            'msg_id': 0,
            'phase': 'connecting',
            'started_at_ms': 9000,
          },
          nowMs: 9000,
        );
        expect(fresh, isNotNull);
        expect(fresh!.active, isTrue);
        expect(fresh.phase, 'connecting');
        expect(fresh.startedAtMs, 9000);
        expect(fresh.content, isEmpty);
        expect(fresh.thinkingText, isEmpty);
      },
    );

    testWidgets(
      'SmoothShimmerSweep runs 60fps RepaintBoundary shimmer ONLY when active && !appBackgrounded and stops cleanly on background/idle',
      (WidgetTester tester) async {
        final ProviderContainer container = ProviderContainer();
        addTearDown(container.dispose);

        final int nowMs = DateTime.now().millisecondsSinceEpoch;
        final TurnStreamSnapshot activeSnap = TurnStreamSnapshot(
          convId: 606,
          botId: 505,
          turnId: 88,
          active: true,
          phase: 'thinking',
          startedAtMs: nowMs,
        );
        final TurnStreamSnapshot idleSnap = TurnStreamSnapshot(
          convId: 606,
          botId: 505,
          turnId: 88,
          active: false,
          phase: 'done',
          startedAtMs: nowMs,
          elapsedMs: 1400,
        );

        Future<void> pumpBoth(TurnStreamSnapshot snap) async {
          await tester.pumpWidget(
            UncontrolledProviderScope(
              container: container,
              child: MaterialApp(
                home: Scaffold(
                  body: Column(
                    children: <Widget>[
                      LivePhaseStatusLine(snapshot: snap),
                      LiveTurnStreamBubble(
                        snapshot: snap,
                        botName: 'AlphaBot',
                      ),
                    ],
                  ),
                ),
              ),
            ),
          );
          await tester.pump();
        }

        // 1. Active + foreground -> both widgets mount RepaintBoundary-isolated SmoothShimmerSweep with live tickers
        await pumpBoth(activeSnap);
        expect(find.byKey(const Key('smooth_shimmer_sweep_boundary')), findsNWidgets(2));
        expect(find.byKey(const Key('smooth_shimmer_sweep_mask')), findsNWidgets(2));
        expect(tester.binding.transientCallbackCount, greaterThan(0));

        // 2. App backgrounded -> immediately stops & disposes both controllers (0 tickers)
        container.read(appBackgroundedProvider.notifier).state = true;
        await tester.pump();
        expect(find.byKey(const Key('smooth_shimmer_sweep_mask')), findsNothing);
        expect(tester.binding.transientCallbackCount, equals(0));

        // 3. Foreground resumed -> shimmer resumes cleanly
        container.read(appBackgroundedProvider.notifier).state = false;
        await tester.pump();
        expect(find.byKey(const Key('smooth_shimmer_sweep_mask')), findsNWidgets(2));
        expect(tester.binding.transientCallbackCount, greaterThan(0));

        // 4. Turn finishes (idle/done) -> immediately stops & disposes both controllers (0 tickers)
        await pumpBoth(idleSnap);
        expect(find.byKey(const Key('smooth_shimmer_sweep_mask')), findsNothing);
        expect(tester.binding.transientCallbackCount, equals(0));
      },
    );
  });
}

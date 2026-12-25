import 'dart:async';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_theme_tokens.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/markdown_message_view.dart';

import 'support/test_fixtures.dart';

class _StutterFakeTransport implements PrimaryTransport {
  _StutterFakeTransport({
    required this.connectionId,
    required this.endpoint,
    required this.peerSpkiFingerprint,
    this.onRpc,
  });

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  @override
  final String peerSpkiFingerprint;
  final Future<Map<String, Object?>> Function(
    int linkId,
    String method,
    Map<String, Object?> params,
  )? onRpc;

  bool _closed = false;

  @override
  bool get isClosed => _closed;

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {}

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    int frameFlags = 0,
  }) async {
    if (onRpc != null) {
      return onRpc!(linkId, method, params);
    }
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }
}

class _HistorySpyRpc implements PortableRpcClient {
  _HistorySpyRpc(this.items);

  final List<Map<String, Object?>> items;
  int historyCallCount = 0;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    if (method == 'chat.msg.history') {
      historyCallCount += 1;
      return <String, Object?>{
        'ok': true,
        'has_more': false,
        'items': items,
      };
    }
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      const <String, Object?>{'ok': true};
}

class _BuildCounter extends StatelessWidget {
  const _BuildCounter({required this.onBuild, required this.child});

  final VoidCallback onBuild;
  final Widget child;

  @override
  Widget build(BuildContext context) {
    onBuild();
    return child;
  }
}

void main() {
  group('P1-B iPhone 13 streaming/thinking burst stutter regression', () {
    test(
      '1) StreamTimelineNotifier frame-batches <16ms thinking/delta bursts with 0 lost chunks & sync terminal flush',
      () {
        final StreamTimelineNotifier timeline =
            StreamTimelineNotifier(const StreamTimelineState.empty());
        addTearDown(timeline.dispose);

        int notifyCount = 0;
        final void Function() removeListener = timeline.addListener(
          (_) => notifyCount += 1,
          fireImmediately: false,
        );
        addTearDown(removeListener);

        // Burst 100 thinking chunks within 10ms (<16ms batch window)
        const int baseMs = 1700000000000;
        for (int i = 0; i < 100; i += 1) {
          timeline.applyTurnStreamPush(
            <String, Object?>{
              'conv_id': 77,
              'bot_id': 9,
              'turn_id': 501,
              'kind': 'thinking',
              'block_seq': 1,
              'delta': 't',
            },
            nowMs: baseMs + (i ~/ 15),
          );
        }
        // Only the leading-edge chunk should have emitted synchronously.
        expect(notifyCount, lessThanOrEqualTo(2));

        // Burst 100 text deltas within the same window -> flushes pending thinking once, then batches deltas.
        for (int i = 0; i < 100; i += 1) {
          timeline.applyTurnStreamPush(
            <String, Object?>{
              'conv_id': 77,
              'bot_id': 9,
              'turn_id': 501,
              'kind': 'delta',
              'block_seq': 2,
              'delta': 'a',
            },
            nowMs: baseMs + 5 + (i ~/ 20),
          );
        }
        expect(notifyCount, lessThanOrEqualTo(4));

        // Terminal done synchronously flushes all buffered text & records finished_at_ms.
        timeline.applyTurnStreamPush(
          const <String, Object?>{
            'conv_id': 77,
            'bot_id': 9,
            'turn_id': 501,
            'msg_id': 888,
            'kind': 'done',
            'finished_at_ms': baseMs + 50,
          },
          nowMs: baseMs + 50,
        );

        final ResumedStreamRecord? live = timeline.state.liveByConv[77];
        expect(live, isNotNull);
        expect(live!.active, isFalse);
        expect(live.thinking.length, equals(100));
        expect(live.text.length, equals(100));
        expect(timeline.state.blocksForMessage(888).length, equals(2));
        expect(timeline.state.finishedAtMsForMessage(888), equals(baseMs + 50));
        // Total notifications for 201 events must remain tiny (<= 6 vs 201 unbatched).
        expect(notifyCount, lessThanOrEqualTo(6));
      },
    );

    test(
      '2) PrimaryConnector.dispatchPushEnvelope emits 0 stateStream broadcasts on per-token pushes while keeping state.lastSeq exact',
      () async {
        const PrimaryEndpoint ep = PrimaryEndpoint(
          deviceId: 'dev_primary',
          host: '127.0.0.1',
          port: 19000,
          spkiFingerprint: 'aa:bb:cc',
        );
        final PrimaryConnector connector = PrimaryConnector(
          transportFactory: (PrimaryEndpoint e, int id) async =>
              _StutterFakeTransport(
            connectionId: id,
            endpoint: e,
            peerSpkiFingerprint: e.spkiFingerprint,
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

        int stateStreamEmissions = 0;
        final StreamSubscription<PrimaryConnectorState> sub =
            connector.stateStream.listen((_) => stateStreamEmissions += 1);
        addTearDown(sub.cancel);

        int receivedCount = 0;
        connector.onTopic(
          BfTopics.topicTurnStream,
          (_) => receivedCount += 1,
        );

        for (int seq = 1; seq <= 200; seq += 1) {
          final bool ok = await connector.dispatchPushEnvelope(
            topic: BfTopics.topicTurnStream,
            seq: seq,
            payload: <String, Object?>{
              'conv_id': 12,
              'bot_id': 3,
              'turn_id': 9,
              'kind': 'delta',
              'delta': 'x',
            },
          );
          expect(ok, isTrue);
        }
        await Future<void>.delayed(Duration.zero);

        expect(receivedCount, equals(200));
        expect(stateStreamEmissions, equals(0));
        expect(connector.state.lastSeq, equals(200));
        expect(connector.state.lastSeqByTopic[BfTopics.topicTurnStream], equals(200));
      },
    );

    test(
      '3) Thinking presence is tracked accurately with 0 per-token presenceNotifier churn and no synthetic presenceSeq inflation',
      () async {
        const PrimaryEndpoint ep = PrimaryEndpoint(
          deviceId: 'dev_primary',
          host: '127.0.0.1',
          port: 19000,
          spkiFingerprint: 'aa:bb:cc',
        );
        final PrimaryConnector connector = PrimaryConnector(
          transportFactory: (PrimaryEndpoint e, int id) async =>
              _StutterFakeTransport(
            connectionId: id,
            endpoint: e,
            peerSpkiFingerprint: e.spkiFingerprint,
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
        await connector.connect(ep, isTablet: false, epoch: 1);

        final ChatNotifier chat = ChatNotifier(const ChatState.empty(), rpc: connector);
        final WorkspaceNotifier ws = WorkspaceNotifier(const WorkspaceState.empty(), rpc: connector);
        final PresenceNotifier presence = PresenceNotifier(const PresenceState.empty());
        final StreamTimelineNotifier timeline =
            StreamTimelineNotifier(const StreamTimelineState.empty());
        addTearDown(() {
          chat.dispose();
          ws.dispose();
          presence.dispose();
          timeline.dispose();
        });

        final void Function() unbind = bindPrimaryConnectorPushBridge(
          connector: connector,
          chatNotifier: chat,
          workspaceNotifier: ws,
          presenceNotifier: presence,
          timelineNotifier: timeline,
        );
        addTearDown(unbind);

        int presenceNotifications = 0;
        final void Function() removePresenceListener = presence.addListener(
          (_) => presenceNotifications += 1,
          fireImmediately: false,
        );
        addTearDown(removePresenceListener);

        // 100 thinking tokens -> must set BotPresenceCode.thinking once (0 per-token churn)
        int seq = 1;
        for (int i = 0; i < 100; i += 1) {
          await connector.dispatchPushEnvelope(
            topic: BfTopics.topicTurnStream,
            seq: seq++,
            payload: const <String, Object?>{
              'conv_id': 10,
              'bot_id': 42,
              'turn_id': 700,
              'kind': 'thinking',
              'delta': 'reasoning ',
            },
          );
        }
        expect(presence.state.forBot(42)?.effectivePresenceCode, equals(BotPresenceCode.thinking));
        expect(presence.state.forBot(42)?.presenceSeq, equals(0));
        expect(presenceNotifications, equals(1));

        // 100 streaming delta tokens -> transitions once to streaming (0 per-token churn)
        for (int i = 0; i < 100; i += 1) {
          await connector.dispatchPushEnvelope(
            topic: BfTopics.topicTurnStream,
            seq: seq++,
            payload: const <String, Object?>{
              'conv_id': 10,
              'bot_id': 42,
              'turn_id': 700,
              'kind': 'delta',
              'delta': 'word ',
            },
          );
        }
        expect(presence.state.forBot(42)?.effectivePresenceCode, equals(BotPresenceCode.streaming));
        expect(presence.state.forBot(42)?.presenceSeq, equals(0));
        expect(presenceNotifications, equals(2));

        // Authoritative TOPIC_BOT with low presence_seq=1 must NOT be rejected by synthetic seq!
        await connector.dispatchPushEnvelope(
          topic: BfTopics.topicBot,
          seq: seq++,
          payload: const <String, Object?>{
            'bot_id': 42,
            'state_name': 'tool_calling',
            'presence_seq': 1,
            'active_conv_id': 10,
            'active_turn_id': 700,
          },
        );
        expect(
          presence.state.forBot(42)?.effectivePresenceCode,
          equals(BotPresenceCode.toolCalling),
        );
        expect(presence.state.forBot(42)?.presenceSeq, equals(1));

        // Done -> transitions to idle
        await connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: seq++,
          payload: const <String, Object?>{
            'conv_id': 10,
            'bot_id': 42,
            'turn_id': 700,
            'kind': 'done',
          },
        );
        expect(presence.state.forBot(42)?.effectivePresenceCode, equals(BotPresenceCode.idle));
      },
    );

    test(
      '4) Active streaming suppresses redundant TOPIC_MSG loadHistory storms & loadHistory batches 50 items into 1 state update',
      () async {
        final List<Map<String, Object?>> fakeHistory = List<Map<String, Object?>>.generate(
          50,
          (int i) => <String, Object?>{
            'id': i + 1,
            'conv_id': 10,
            'conv_seq': i + 1,
            'sender_type': i.isEven ? 'human' : 'bot',
            'body_text': 'history message #$i',
            'created_at_ms': 1700000000000 + i * 1000,
          },
        );
        final _HistorySpyRpc spyRpc = _HistorySpyRpc(fakeHistory);
        final ChatNotifier isolatedChat = ChatNotifier(const ChatState.empty(), rpc: spyRpc);
        addTearDown(isolatedChat.dispose);

        int chatNotifies = 0;
        final void Function() rm = isolatedChat.addListener(
          (_) => chatNotifies += 1,
          fireImmediately: false,
        );
        addTearDown(rm);

        await isolatedChat.loadHistory(convId: 10);
        expect(isolatedChat.state.messagesFor(10).length, equals(50));
        // Previously 50+ notifications (1 per message); now strictly 1 atomic update.
        expect(chatNotifies, equals(1));

        // Now verify mid-stream TOPIC_MSG with body / msg_updated causes 0 history RPC storms.
        int bridgeHistoryCalls = 0;
        const PrimaryEndpoint ep = PrimaryEndpoint(
          deviceId: 'dev_primary',
          host: '127.0.0.1',
          port: 19000,
          spkiFingerprint: 'aa:bb:cc',
        );
        final PrimaryConnector connector = PrimaryConnector(
          transportFactory: (PrimaryEndpoint e, int id) async =>
              _StutterFakeTransport(
            connectionId: id,
            endpoint: e,
            peerSpkiFingerprint: e.spkiFingerprint,
            onRpc: (int linkId, String method, Map<String, Object?> params) async {
              if (method == 'chat.msg.history') {
                bridgeHistoryCalls += 1;
                return <String, Object?>{'ok': true, 'items': fakeHistory};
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
        await connector.connect(ep, isTablet: false, epoch: 1);

        final ChatNotifier chat = ChatNotifier(const ChatState.empty(), rpc: connector);
        final WorkspaceNotifier ws = WorkspaceNotifier(const WorkspaceState.empty(), rpc: connector);
        final PresenceNotifier presence = PresenceNotifier(const PresenceState.empty());
        addTearDown(() {
          chat.dispose();
          ws.dispose();
          presence.dispose();
        });
        chat.selectConversation(10);

        final void Function() unbind = bindPrimaryConnectorPushBridge(
          connector: connector,
          chatNotifier: chat,
          workspaceNotifier: ws,
          presenceNotifier: presence,
        );
        addTearDown(unbind);

        // Start active stream on conv 10
        await connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: 1,
          payload: const <String, Object?>{
            'conv_id': 10,
            'bot_id': 42,
            'turn_id': 900,
            'kind': 'thinking',
            'delta': 'plan',
          },
        );
        expect(chat.hasActiveStreamFor(10), isTrue);

        // Fire 10 mid-stream TOPIC_MSG pushes (body-bearing + lean msg_updated)
        for (int i = 0; i < 5; i += 1) {
          await connector.dispatchPushEnvelope(
            topic: BfTopics.topicMsg,
            seq: 2 + i * 2,
            payload: <String, Object?>{
              'event': 'msg_updated',
              'conv_id': 10,
              'msg_id': 9000,
              'conv_seq': 51,
              'sender_type': 'bot',
              'body_text': 'chunk $i',
              'status': 'streaming',
            },
          );
          await connector.dispatchPushEnvelope(
            topic: BfTopics.topicMsg,
            seq: 3 + i * 2,
            payload: const <String, Object?>{
              'event': 'msg_updated',
              'conv_id': 10,
              'msg_id': 9000,
            },
          );
        }
        await Future<void>.delayed(const Duration(milliseconds: 50));
        expect(bridgeHistoryCalls, equals(0));
      },
    );

    testWidgets(
      '5) Scoped .select isolates ChatComposerBar & non-target ChatMessageList from streaming token rebuilds',
      (WidgetTester tester) async {
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        final WorkspaceState ws = container.read(workspaceProvider);
        final BotItem bot = ws.bots.first;
        final int targetConvId = ws.selectedConvId ?? 101;
        final int otherConvId = targetConvId + 999;

        int composerWrapperBuilds = 0;
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Column(
                  children: <Widget>[
                    Expanded(
                      child: ChatMessageList(
                        convId: targetConvId,
                        v21MobileStyle: true,
                      ),
                    ),
                    _BuildCounter(
                      onBuild: () => composerWrapperBuilds += 1,
                      child: ChatComposerBar(
                        bot: bot,
                        convId: targetConvId,
                        v21MobileStyle: true,
                      ),
                    ),
                  ],
                ),
              ),
            ),
          ),
        );
        await tester.pump();
        final int baselineComposerBuilds = composerWrapperBuilds;

        // Stream 30 tokens into another conversation: must NOT disturb targetConvId.
        const int t0 = 1700001000000;
        for (int i = 0; i < 30; i += 1) {
          container.read(chatProvider.notifier).applyTurnStreamPush(
                <String, Object?>{
                  'conv_id': otherConvId,
                  'bot_id': bot.id + 50,
                  'turn_id': 33,
                  'kind': 'delta',
                  'delta': 'other ',
                },
                nowMs: t0 + i * 20,
              );
          container.read(streamTimelineProvider.notifier).applyTurnStreamPush(
                <String, Object?>{
                  'conv_id': otherConvId,
                  'bot_id': bot.id + 50,
                  'turn_id': 33,
                  'kind': 'delta',
                  'delta': 'other ',
                },
                nowMs: t0 + i * 20,
              );
        }
        await tester.pump();
        expect(composerWrapperBuilds, equals(baselineComposerBuilds));

        // Clean up active stream to leave zero running tickers/timers.
        container.read(chatProvider.notifier).applyTurnStreamPush(
              <String, Object?>{
                'conv_id': otherConvId,
                'bot_id': 999,
                'turn_id': 33,
                'kind': 'done',
              },
              nowMs: t0 + 1000,
            );
        container.read(streamTimelineProvider.notifier).applyTurnStreamPush(
              <String, Object?>{
                'conv_id': otherConvId,
                'bot_id': 999,
                'turn_id': 33,
                'kind': 'done',
              },
              nowMs: t0 + 1000,
            );
        await tester.pump();
      },
    );

    test(
      '6) MarkdownMessageView AST cache hits on repeated settled text & enforces bounded LRU cap (BF-648 memory guard)',
      () {
        MarkdownMessageView.clearAstCache();
        final first = MarkdownMessageView.parseCachedNodes('# Title\n\n- item 1\n- item 2');
        final second = MarkdownMessageView.parseCachedNodes('# Title\n\n- item 1\n- item 2');
        expect(identical(first, second), isTrue);

        for (int i = 0; i < MarkdownMessageView.maxAstCacheEntries + 40; i += 1) {
          MarkdownMessageView.parseCachedNodes('Entry **$i** with `code`');
        }
        expect(
          MarkdownMessageView.debugAstCacheLength,
          equals(MarkdownMessageView.maxAstCacheEntries),
        );
        MarkdownMessageView.clearAstCache();
      },
    );
  });
}

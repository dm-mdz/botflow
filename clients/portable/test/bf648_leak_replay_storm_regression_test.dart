import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_bots_row_widgets.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_theme_tokens.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';

import 'support/test_fixtures.dart';

class _FakeTransport implements PrimaryTransport {
  _FakeTransport({
    required this.connectionId,
    required this.endpoint,
    required this.peerSpkiFingerprint,
    required this.onRpc,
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
  ) onRpc;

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
  }) =>
      onRpc(linkId, method, params);

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }
}

class _ResumeRpcClient implements PortableRpcClient {
  _ResumeRpcClient(this.resumeResponse);

  final Map<String, Object?> resumeResponse;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    if (method == 'chat.stream.resume' ||
        linkId == BfRpcIds.chatStreamResume) {
      return resumeResponse;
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

void main() {
  group('BF-648 iPhone 13 4-Ring Leak & Storm Regression Guards', () {
    testWidgets(
      'Ring 1: botStatusDisplayProvider uses autoDispose+int key, survives 20 BotItem reallocations with 0 spurious notifications, and disposes on unmount',
      (WidgetTester tester) async {
        expect(
          botStatusDisplayProvider,
          isA<AutoDisposeProviderFamily<BotStatusDisplay, int>>(),
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        final BotItem initialBot = container.read(workspaceProvider).botById(101)!;
        int providerNotifications = 0;

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Consumer(
                  builder: (BuildContext ctx, WidgetRef ref, Widget? _) {
                    ref.listen<BotStatusDisplay>(
                      botStatusDisplayProvider(101),
                      (BotStatusDisplay? prev, BotStatusDisplay next) {
                        providerNotifications += 1;
                      },
                    );
                    final BotStatusDisplay st =
                        ref.watch(botStatusDisplayProvider(101));
                    return Column(
                      children: <Widget>[
                        PlushAvatar(
                          accentColor: Color(initialBot.accentColorValue),
                          label: initialBot.name,
                          bot: initialBot,
                          size: 36,
                        ),
                        PhoneBotDirectoryRow(
                          bot: initialBot,
                          convId: 101,
                          onTap: () {},
                          onMore: (_) {},
                        ),
                        Text(st.title),
                      ],
                    );
                  },
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();
        expect(container.exists(botStatusDisplayProvider(101)), isTrue);

        // Simulate 20 full workspace snapshots re-creating brand-new BotItem instances.
        final WorkspaceState baseWs = container.read(workspaceProvider);
        for (int round = 0; round < 20; round += 1) {
          final List<BotItem> reallocatedBots = baseWs.bots
              .map(
                (BotItem b) => BotItem(
                  id: b.id,
                  projId: b.projId,
                  groupId: b.groupId,
                  roleId: b.roleId,
                  name: b.name,
                  roleTitle: b.roleTitle,
                  vendorId: b.vendorId,
                  modelId: b.modelId,
                  permMode: b.permMode,
                  execDeviceId: b.execDeviceId,
                  bindEpoch: b.bindEpoch,
                  accentColorValue: b.accentColorValue,
                  avatarJson: b.avatarJson,
                  isManager: b.isManager,
                  paused: b.paused,
                ),
              )
              .toList();
          container.read(workspaceProvider.notifier).replaceState(
                baseWs.copyWith(bots: reallocatedBots),
              );
          await tester.pump();
        }

        // Value-equal lightweight select record -> 0 spurious status notifications!
        expect(providerNotifications, equals(0));

        // Real presence change still updates immediately.
        container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
          'bot_id': 101,
          'state_name': 'STREAMING',
          'presence_seq': 50,
        });
        await tester.pump();
        expect(providerNotifications, equals(1));

        // Unmounting disposes the autoDispose family element cleanly (0 leak!).
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(home: Scaffold(body: SizedBox.shrink())),
          ),
        );
        await tester.pumpAndSettle();
        expect(container.exists(botStatusDisplayProvider(101)), isFalse);
      },
    );

    test(
      'Ring 2: interleaved global u64WsPushSeq across topics triggers 0 replay_gap snapshots; explicit replay_gap obeys >=5s cooldown',
      () async {
        final List<Map<String, Object?>> snapshotCalls = <Map<String, Object?>>[];
        final PrimaryConnector connector = PrimaryConnector(
          transportFactory: (PrimaryEndpoint ep, int connId) async =>
              _FakeTransport(
            connectionId: connId,
            endpoint: ep,
            peerSpkiFingerprint: ep.spkiFingerprint,
            onRpc: (int linkId, String method, Map<String, Object?> params) async {
              if (method == 'chat.snapshot') {
                snapshotCalls.add(Map<String, Object?>.from(params));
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

        const PrimaryEndpoint ep = PrimaryEndpoint(
          deviceId: 'dev-primary',
          host: '127.0.0.1',
          port: 41689,
          spkiFingerprint: 'aa:bb:cc:dd',
        );
        expect(await connector.connect(ep, isTablet: false, epoch: 1), isTrue);

        // Interleaved global seqs (1, 5, 11, 20 on topic 5; 2, 6, 15 on topic 2; 3, 9 on topic 6).
        final List<(int, int)> interleaved = <(int, int)>[
          (BfTopics.topicTurnStream, 1),
          (BfTopics.topicBot, 2),
          (BfTopics.topicTurnMetric, 3),
          (BfTopics.topicTurnStream, 5),
          (BfTopics.topicBot, 6),
          (BfTopics.topicTurnMetric, 9),
          (BfTopics.topicTurnStream, 11),
          (BfTopics.topicBot, 15),
          (BfTopics.topicTurnStream, 20),
        ];
        for (final (int topic, int seq) in interleaved) {
          final bool accepted = await connector.dispatchPushEnvelope(
            topic: topic,
            seq: seq,
            payload: <String, Object?>{'kind': 'delta', 'delta': 'x'},
          );
          expect(accepted, isTrue);
        }
        // ZERO false replay_gap storms from non-contiguous per-topic seq!
        expect(snapshotCalls, isEmpty);

        // Monotonic dedup still rejects stale/duplicate seq <= prev.
        expect(
          await connector.dispatchPushEnvelope(
            topic: BfTopics.topicTurnStream,
            seq: 11,
            payload: const <String, Object?>{'kind': 'delta', 'delta': 'dup'},
          ),
          isFalse,
        );

        // Explicit server replay_gap triggers once, then enforces >=5s cooldown.
        final DateTime t0 = DateTime.utc(2026, 12, 19, 23, 0, 0);
        await connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: 25,
          payload: const <String, Object?>{'event': 'replay_gap'},
          now: t0,
        );
        expect(snapshotCalls.length, equals(1));
        expect(snapshotCalls.first['reason'], equals('replay_gap'));

        // 2s later -> throttled!
        await connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: 30,
          payload: const <String, Object?>{'event': 'replay_gap'},
          now: t0.add(const Duration(seconds: 2)),
        );
        expect(snapshotCalls.length, equals(1));

        // 5.5s later -> cooldown elapsed, allowed!
        await connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: 35,
          payload: const <String, Object?>{'replay_gap': true},
          now: t0.add(const Duration(milliseconds: 5500)),
        );
        expect(snapshotCalls.length, equals(2));
      },
    );

    test(
      'Ring 3: resumeActiveStreamsFromCore hydrates 25 tool_steps across 2 convs in a SINGLE atomic ChatNotifier notification',
      () async {
        final List<Map<String, Object?>> blocks1 = <Map<String, Object?>>[
          <String, Object?>{'seq': 1, 'kind': 'thinking', 'text': 'plan'},
          for (int i = 1; i <= 15; i += 1)
            <String, Object?>{
              'seq': i + 1,
              'kind': 'tool',
              'tool_id': 't1_$i',
              'name': 'read_file',
              'status': 'done',
              'summary': 'step $i',
            },
          <String, Object?>{'seq': 17, 'kind': 'text', 'text': 'answer-1'},
        ];
        final List<Map<String, Object?>> blocks2 = <Map<String, Object?>>[
          for (int i = 1; i <= 10; i += 1)
            <String, Object?>{
              'seq': i,
              'kind': 'tool',
              'tool_id': 't2_$i',
              'name': 'run_cmd',
              'status': 'running',
              'summary': 'cmd $i',
            },
          <String, Object?>{'seq': 11, 'kind': 'text', 'text': 'answer-2'},
        ];
        final _ResumeRpcClient rpc = _ResumeRpcClient(<String, Object?>{
          'ok': true,
          'active_streams': <Object?>[
            <String, Object?>{
              'conv_id': 101,
              'bot_id': 101,
              'turn_id': 77,
              'active': true,
              'phase': 'streaming',
              'thinking_text': 'plan',
              'text': 'answer-1',
              'blocks': blocks1,
            },
            <String, Object?>{
              'conv_id': 102,
              'bot_id': 102,
              'turn_id': 88,
              'active': true,
              'phase': 'streaming',
              'text': 'answer-2',
              'blocks': blocks2,
            },
          ],
        });

        final ChatNotifier chat = ChatNotifier(const ChatState.empty(), rpc: rpc);
        final PresenceNotifier presence =
            PresenceNotifier(const PresenceState.empty());
        final StreamTimelineNotifier timeline =
            StreamTimelineNotifier(const StreamTimelineState.empty());

        int chatEmissions = 0;
        final void Function() unsub = chat.addListener(
          (_) => chatEmissions += 1,
          fireImmediately: false,
        );
        addTearDown(unsub);
        addTearDown(chat.dispose);
        addTearDown(presence.dispose);
        addTearDown(timeline.dispose);

        final List<ResumedStreamRecord> resumed =
            await resumeActiveStreamsFromCore(
          rpc: rpc,
          chatNotifier: chat,
          presenceNotifier: presence,
          timelineNotifier: timeline,
          currentChatState: chat.state,
        );

        expect(resumed.length, equals(2));
        // SINGLE atomic state assignment instead of 29+ individual notifications!
        expect(chatEmissions, equals(1));
        expect(chat.state.streamsByConv[101]?.toolSteps.length, equals(15));
        expect(chat.state.streamsByConv[101]?.content, equals('answer-1'));
        expect(chat.state.streamsByConv[101]?.thinkingText, equals('plan'));
        expect(chat.state.streamsByConv[102]?.toolSteps.length, equals(10));
        expect(chat.state.streamsByConv[102]?.content, equals('answer-2'));
      },
    );

    test(
      'Ring 4: streamTimelineProvider has 0 duplicate subscription via bridge and enforces fixed LRU bounds',
      () async {
        final PrimaryConnector connector = PrimaryConnector(
          transportFactory: (PrimaryEndpoint ep, int connId) async =>
              _FakeTransport(
            connectionId: connId,
            endpoint: ep,
            peerSpkiFingerprint: ep.spkiFingerprint,
            onRpc: (_, __, ___) async => const <String, Object?>{'ok': true},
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

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: connector),
        );
        addTearDown(container.dispose);

        final void Function() unbind = bindPrimaryConnectorPushBridge(
          connector: connector,
          chatNotifier: container.read(chatProvider.notifier),
          workspaceNotifier: container.read(workspaceProvider.notifier),
          presenceNotifier: container.read(presenceProvider.notifier),
          timelineNotifier: container.read(streamTimelineProvider.notifier),
          readChatState: () => container.read(chatProvider),
        );
        addTearDown(unbind);

        // Single TOPIC_TURN_STREAM delta must append ONCE (not 'abcabc'!).
        await connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: 1,
          payload: const <String, Object?>{
            'kind': 'delta',
            'conv_id': 501,
            'bot_id': 101,
            'turn_id': 9,
            'delta': 'abc',
          },
        );
        expect(
          container.read(streamTimelineProvider).liveByConv[501]?.text,
          equals('abc'),
        );

        // Verify fixed LRU eviction caps on blocksByMsgId, flushedMsgIds,
        // finishedAtMsByMsgId, and handoffsByConv.
        final StreamTimelineNotifier timeline =
            container.read(streamTimelineProvider.notifier);

        for (int i = 1; i <= 260; i += 1) {
          timeline.applyTurnStreamPush(<String, Object?>{
            'kind': 'delta',
            'conv_id': 600,
            'bot_id': 101,
            'turn_id': i,
            'delta': 'm$i',
          });
          timeline.applyTurnStreamPush(<String, Object?>{
            'kind': 'turn_segment_reset',
            'conv_id': 600,
            'bot_id': 101,
            'turn_id': i,
            'flushed_msg_id': i,
          });
          timeline.applyMessagePayload(<String, Object?>{
            'conv_id': 600,
            'msg_id': i,
            'finished_at_ms': 1700000000000 + i,
            'blocks': <Object?>[
              <String, Object?>{'seq': 1, 'kind': 'text', 'text': 'b$i'},
            ],
          });
        }

        for (int c = 1; c <= 70; c += 1) {
          timeline.applyMessagePayload(<String, Object?>{
            'msg_kind': 'session_handoff',
            'conv_id': 1000 + c,
            'msg_id': 5000 + c,
            'conv_seq': 1,
            'card_json':
                '{"kind":"handoff","summary":"handoff-$c","old_session_id":"s$c"}',
          });
        }
        for (int k = 1; k <= 40; k += 1) {
          timeline.applyMessagePayload(<String, Object?>{
            'msg_kind': 'session_handoff',
            'conv_id': 1070,
            'msg_id': 6000 + k,
            'conv_seq': k + 1,
            'card_json':
                '{"kind":"handoff","summary":"h-$k","old_session_id":"s$k"}',
          });
        }

        final StreamTimelineState st = container.read(streamTimelineProvider);
        expect(
          st.blocksByMsgId.length,
          equals(StreamTimelineNotifier.maxBlocksByMsgId),
        );
        expect(st.blocksByMsgId.containsKey(1), isFalse);
        expect(st.blocksByMsgId.containsKey(260), isTrue);

        expect(
          st.flushedMsgIds.length,
          equals(StreamTimelineNotifier.maxFlushedMsgIds),
        );
        expect(st.flushedMsgIds.contains(1), isFalse);
        expect(st.flushedMsgIds.contains(260), isTrue);

        expect(
          st.finishedAtMsByMsgId.length,
          equals(StreamTimelineNotifier.maxFinishedAtMsByMsgId),
        );
        expect(st.finishedAtMsByMsgId.containsKey(1), isFalse);
        expect(st.finishedAtMsByMsgId.containsKey(260), isTrue);

        expect(
          st.handoffsByConv.length,
          equals(StreamTimelineNotifier.maxHandoffsByConv),
        );
        expect(st.handoffsByConv.containsKey(1001), isFalse);
        expect(st.handoffsByConv.containsKey(1070), isTrue);
        expect(
          st.handoffsByConv[1070]!.length,
          equals(StreamTimelineNotifier.maxHandoffsPerConv),
        );
      },
    );
  });
}

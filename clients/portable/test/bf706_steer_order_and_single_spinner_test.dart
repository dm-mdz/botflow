import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'support/test_fixtures.dart';

class _ScriptedHistoryRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  Future<Map<String, Object?>> Function(Map<String, Object?> params)? onHistory;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'linkId': linkId,
      'params': Map<String, Object?>.from(params),
    });
    if (method == 'chat.msg.history' && onHistory != null) {
      return onHistory!(params);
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

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-706 + S1223-151609: Single active spinner, steer order & stale 5911 dominance', () {
    test('S1223-151609 #1 & #5(a): in-flight 5911 streaming A -> live 5929 ABC -> done -> delayed stale 5911 streaming A preserves ABC & terminal state', () async {
      final _ScriptedHistoryRpc rpc = _ScriptedHistoryRpc();
      final Completer<Map<String, Object?>> delayed5911 =
          Completer<Map<String, Object?>>();
      rpc.onHistory = (_) => delayed5911.future;

      final ChatNotifier notifier = ChatNotifier(
        const ChatState.empty().copyWith(activeConvId: 101),
        rpc: rpc,
      );

      // Start in-flight 5911 history fetch.
      final Future<bool> inflightHistory = notifier.loadHistory(convId: 101);

      // Meanwhile live 5929 streams thinking + tool_step(done) + delta("ABC") on msgId=203, turnId=2, then completes (done removes active stream).
      notifier.applyTurnStreamBatch(
        const <Map<String, Object?>>[
          <String, Object?>{
            'conv_id': 101,
            'msg_id': 203,
            'conv_seq': 12,
            'turn_id': 2,
            'bot_id': 1,
            'kind': 'thinking',
            'delta': 'deep live reasoning',
            'block_seq': 1,
          },
          <String, Object?>{
            'conv_id': 101,
            'msg_id': 203,
            'conv_seq': 12,
            'turn_id': 2,
            'bot_id': 1,
            'kind': 'tool_step',
            'tool_id': 't1',
            'name': 'bash',
            'status': 'done',
            'summary': 'ok',
            'block_seq': 2,
          },
          <String, Object?>{
            'conv_id': 101,
            'msg_id': 203,
            'conv_seq': 12,
            'turn_id': 2,
            'bot_id': 1,
            'kind': 'delta',
            'delta': 'ABC',
            'block_seq': 3,
          },
          <String, Object?>{
            'conv_id': 101,
            'msg_id': 203,
            'conv_seq': 12,
            'turn_id': 2,
            'bot_id': 1,
            'kind': 'done',
            'elapsed_ms': 4200,
            'finished_at_ms': 1700000099000,
          },
        ],
        nowMs: 1700000099000,
      );

      expect(notifier.state.streamFor(101), isNull);
      final ChatMessage settledBefore =
          notifier.state.messagesFor(101).firstWhere((m) => m.msgId == 203);
      expect(settledBefore.isStreamingStatus, isFalse);
      expect(settledBefore.content, equals('ABC'));
      expect(settledBefore.blocks.length, equals(3));
      expect(settledBefore.finishedAtMs, equals(1700000099000));

      // Now delayed stale 5911 streaming checkpoint "A" arrives!
      delayed5911.complete(const <String, Object?>{
        'ok': true,
        'has_more': false,
        'items': <Object?>[
          <String, Object?>{
            'id': 203,
            'conv_id': 101,
            'conv_seq': 12,
            'turn_id': 2,
            'sender_type': 'bot',
            'body_text': 'A',
            'status': 'streaming',
            'msg_status': 'streaming',
            'blocks_json': '[{"seq":1,"kind":"tool","name":"bash","status":"running","summary":"wait"}]',
          },
        ],
      });
      await inflightHistory;

      final ChatMessage after =
          notifier.state.messagesFor(101).firstWhere((m) => m.msgId == 203);
      expect(after.isStreamingStatus, isFalse);
      expect(after.isStreaming, isFalse);
      expect(after.msgStatus, equals('done'));
      expect(after.content, equals('ABC'));
      expect(after.blocks.length, equals(3));
      expect(after.blocks[1].status, equals('done'));
      expect(after.thinkingSummary, equals('deep live reasoning'));
      expect(after.elapsedMs, equals(4200));
      expect(after.finishedAtMs, equals(1700000099000));
    });

    test('S1223-151609 #2, #3 & #5(b): equal-count tool-block update preserves prev.blocks against delayed 5911 streaming, while terminal 5911 settles normally', () {
      const ChatMessage liveActive = ChatMessage(
        convId: 101,
        convSeq: 12,
        msgId: 203,
        clientMsgId: 'srv_101_203',
        senderName: 'Bot',
        isUser: false,
        content: 'AB',
        createdAtMs: 1700000000000,
        turnId: 2,
        msgStatus: 'streaming',
        status: 'streaming',
        isStreaming: true,
        blocks: <StreamTimelineBlock>[
          StreamTimelineBlock(seq: 1, kind: 'tool', name: 'read_file', status: 'done', summary: 'read complete'),
        ],
      );

      final ChatState base = const ChatState.empty().copyWith(
        activeConvId: 101,
        messagesByConv: <int, List<ChatMessage>>{101: <ChatMessage>[liveActive]},
      );

      // Delayed 5911 streaming checkpoint with EQUAL blocks.length (1) where tool is still 'running'.
      final ChatState afterStaleEqualBlocks = reduceUpsertOrderedMessage(
        base,
        const ChatMessage(
          convId: 101,
          convSeq: 12,
          msgId: 203,
          clientMsgId: 'srv_101_203',
          senderName: 'Bot',
          isUser: false,
          content: 'A',
          createdAtMs: 1700000000000,
          turnId: 2,
          msgStatus: 'streaming',
          status: 'streaming',
          isStreaming: true,
          blocks: <StreamTimelineBlock>[
            StreamTimelineBlock(seq: 1, kind: 'tool', name: 'read_file', status: 'running', summary: 'long running stale placeholder text'),
          ],
        ),
        fromHistorySnapshot: true,
      );
      final ChatMessage row1 = afterStaleEqualBlocks.messagesFor(101).single;
      expect(row1.content, equals('AB'));
      expect(row1.blocks.single.status, equals('done'));
      expect(row1.blocks.single.summary, equals('read complete'));

      // Authoritative terminal 5911 (incoming.streaming == false) settles active row normally!
      final ChatState afterTerminal5911 = reduceUpsertOrderedMessage(
        afterStaleEqualBlocks,
        const ChatMessage(
          convId: 101,
          convSeq: 12,
          msgId: 203,
          clientMsgId: 'srv_101_203',
          senderName: 'Bot',
          isUser: false,
          content: 'Final Answer',
          createdAtMs: 1700000000000,
          finishedAtMs: 1700000050000,
          turnId: 2,
          msgStatus: 'done',
          status: 'done',
          isStreaming: false,
        ),
        fromHistorySnapshot: true,
      );
      final ChatMessage settled = afterTerminal5911.messagesFor(101).single;
      expect(settled.isStreamingStatus, isFalse);
      expect(settled.msgStatus, equals('done'));
      expect(settled.content, equals('Final Answer'));
    });

    test('BF-706 single-spinner & chronological steer order + P1-2 older 5911 never kills live T2 + P1-3 capability split', () {
      final ChatNotifier notifier = ChatNotifier(
        const ChatState.empty().copyWith(activeConvId: 101),
      );

      // Turn 1 streaming (msgId=201, convSeq=10, turnId=1).
      notifier.applyTurnStreamBatch(
        const <Map<String, Object?>>[
          <String, Object?>{
            'conv_id': 101,
            'msg_id': 201,
            'conv_seq': 10,
            'turn_id': 1,
            'bot_id': 1,
            'kind': 'delta',
            'text': 'Turn 1 partial reply',
          },
        ],
        nowMs: 1700000010000,
      );

      // P1-3 Path B: transient QUEUED/steered with turn_id=0 does NOT prematurely settle Turn 1.
      final queuedRes = reduceSubmitDraftResponse(
        notifier.state,
        convId: 101,
        clientMsgId: 'cli-steer-1',
        senderName: '我',
        text: '请改用方案 B',
        pendingAtts: const <ChatAttachmentRef>[],
        replyTarget: null,
        replyToMsgId: null,
        nowMs: 1700000011000,
        resp: const <String, Object?>{
          'ok': true,
          'msg_id': 202,
          'conv_seq': 11,
          'queue_state': 'QUEUED',
          'actual_delivery_mode': 'steered',
          'turn_id': 0,
        },
      );
      expect(
        queuedRes.state.messagesByConv[101]!.firstWhere((m) => m.msgId == 201).isStreamingStatus,
        isTrue,
      );

      // Steer dispatched with new turnId=2 -> Turn 1 settles to interrupted, order becomes [T1(10), User(11)]!
      notifier.upsertMessage(
        const ChatMessage(
          convId: 101,
          convSeq: 11,
          msgId: 202,
          clientMsgId: 'cli-steer-1',
          senderName: '我',
          isUser: true,
          content: '请改用方案 B',
          createdAtMs: 1700000011000,
          fedTurnId: 2,
          queueState: 'DISPATCHED',
          steered: true,
        ),
      );
      // Turn 2 starts streaming with early msgId=0, turnId=2 -> strictly <= 1 active spinner!
      notifier.applyTurnStreamBatch(
        const <Map<String, Object?>>[
          <String, Object?>{
            'conv_id': 101,
            'msg_id': 203,
            'conv_seq': 12,
            'turn_id': 2,
            'bot_id': 1,
            'kind': 'delta',
            'text': 'Turn 2 live reply',
          },
        ],
        nowMs: 1700000012000,
      );

      // P1-2: older settled 5911 T1 (seq=10, turnId=1) upserted NEVER interrupts newer live T2 (seq=12, turnId=2)!
      final ChatState afterOldT1History = reduceUpsertOrderedMessage(
        notifier.state,
        const ChatMessage(
          convId: 101,
          convSeq: 10,
          msgId: 201,
          clientMsgId: 'srv_101_201',
          senderName: 'Bot',
          isUser: false,
          content: 'Turn 1 partial reply',
          createdAtMs: 1700000010000,
          turnId: 1,
          msgStatus: 'interrupted',
          status: 'interrupted',
          isStreaming: false,
        ),
        fromHistorySnapshot: true,
      );

      final List<ChatMessage> ordered = afterOldT1History.messagesFor(101);
      expect(ordered.map((m) => m.convSeq).toList(), equals(<int>[10, 11, 12]));
      expect(ordered[0].msgStatus, equals('interrupted'));
      expect(ordered[0].isStreamingStatus, isFalse);
      expect(ordered[1].steered, isTrue);
      expect(ordered[2].isStreamingStatus, isTrue);
      expect(ordered.where((m) => !m.isUser && m.isStreamingStatus).length, equals(1));
    });

    testWidgets('S1223-151609 #4: scroll-to-top triggers 5911 before_seq>0, single-flight dedups, stops on has_more:false, recovers on error, and 0 fire on BF-705 initial settle',
        (WidgetTester tester) async {
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      final _ScriptedHistoryRpc rpc = _ScriptedHistoryRpc();
      Completer<Map<String, Object?>>? gate;
      bool throwNext = false;
      bool nextHasMore = true;

      rpc.onHistory = (Map<String, Object?> params) {
        if (throwNext) {
          throwNext = false;
          return Future<Map<String, Object?>>.error(Exception('network_lost'));
        }
        if (gate != null) {
          return gate.future;
        }
        final int before = (params['before_seq'] as num?)?.toInt() ?? 0;
        return Future<Map<String, Object?>>.value(<String, Object?>{
          'ok': true,
          'has_more': nextHasMore,
          'items': <Object?>[
            for (int seq = before - 5; seq < before; seq += 1)
              if (seq > 0)
                <String, Object?>{
                  'id': 5000 + seq,
                  'conv_id': 101,
                  'conv_seq': seq,
                  'sender_type': seq.isOdd ? 'user' : 'bot',
                  'body_text': '历史消息 #$seq',
                  'status': 'done',
                  'queue_state': 0,
                },
          ],
        });
      };

      final List<ChatMessage> initialMsgs = List<ChatMessage>.generate(
        35,
        (int i) => ChatMessage(
          convId: 101,
          convSeq: 21 + i,
          msgId: 2000 + i,
          clientMsgId: 'srv_101_${21 + i}',
          senderName: i.isEven ? '我' : 'Bot',
          isUser: i.isEven,
          content: '当前页消息 #${21 + i}\n多行文本撑开视口确保可滚动。',
          createdAtMs: 1700000000000 + i * 1000,
        ),
      );

      final ChatNotifier notifier = ChatNotifier(
        const ChatState.empty().copyWith(
          activeConvId: 101,
          messagesByConv: <int, List<ChatMessage>>{101: initialMsgs},
        ),
        rpc: rpc,
      );
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          ...buildTestFixtureOverrides(rpcClient: rpc),
          chatProvider.overrideWith((_) => notifier),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: ChatMessageList(convId: 101)),
          ),
        ),
      );
      await tester.pumpAndSettle();

      // Zero 5911 before_seq>0 fires during BF-705 initial bottom settle!
      expect(rpc.calls, isEmpty);

      // Jump to top (<= 80px) with pending gate -> triggers 1 single-flight 5911 before_seq=21 & shows indicator!
      gate = Completer<Map<String, Object?>>();
      final ScrollableState scrollable = tester.state<ScrollableState>(
        find.descendant(
          of: find.byType(ChatMessageList),
          matching: find.byType(Scrollable),
        ),
      );
      scrollable.position.jumpTo(20.0);
      await tester.pump();
      expect(rpc.calls.length, equals(1));
      expect((rpc.calls.first['params']! as Map<String, Object?>)['before_seq'], equals(21));
      expect(find.byKey(const Key('chat_loading_older_indicator')), findsOneWidget);

      // Second overscroll while in flight -> deduplicated by single-flight!
      scrollable.position.jumpTo(5.0);
      await tester.pump();
      expect(rpc.calls.length, equals(1));

      // Complete first page (has_more: true) -> prepends seq 16..20, hides indicator!
      gate.complete(<String, Object?>{
        'ok': true,
        'has_more': true,
        'items': <Object?>[
          for (int seq = 16; seq <= 20; seq += 1)
            <String, Object?>{
              'id': 5000 + seq,
              'conv_id': 101,
              'conv_seq': seq,
              'sender_type': 'bot',
              'body_text': '历史消息 #$seq',
              'status': 'done',
              'queue_state': 0,
            },
        ],
      });
      gate = null;
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('chat_loading_older_indicator')), findsNothing);
      expect(notifier.state.messagesFor(101).first.convSeq, equals(16));

      // Transport error recovers loadingOlderByConv via finally so subsequent scroll retries!
      throwNext = true;
      scrollable.position.jumpTo(10.0);
      await tester.pumpAndSettle();
      expect(rpc.calls.length, equals(2));
      expect(notifier.isLoadingOlderHistory(101), isFalse);

      // Next scroll succeeds with has_more: false -> stops future fetches!
      nextHasMore = false;
      scrollable.position.jumpTo(100.0);
      await tester.pump();
      scrollable.position.jumpTo(10.0);
      await tester.pumpAndSettle();
      expect(rpc.calls.length, equals(3));
      expect(notifier.hasMoreHistory(101), isFalse);

      scrollable.position.jumpTo(100.0);
      await tester.pump();
      scrollable.position.jumpTo(5.0);
      await tester.pumpAndSettle();
      expect(rpc.calls.length, equals(3));
    });
  });
}

import 'dart:async';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/audio_record_channel.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/handoff_divider.dart';
import 'package:botflow_portable/shared/widgets/message_quote_widgets.dart';
import 'package:botflow_portable/shared/widgets/relative_time_ticker.dart';
import 'package:botflow_portable/shared/widgets/turn_timeline_view.dart';
import 'package:botflow_portable/shared/widgets/voice_record_button.dart';

class _RecordingRpc implements PortableRpcClient {
  final List<({String method, Map<String, Object?> params, int? linkId})> calls =
      <({String method, Map<String, Object?> params, int? linkId})>[];
  Map<String, Object?> Function(String method, Map<String, Object?> params)?
      handler;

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
    if (handler != null) {
      return handler!(method, params);
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) {
    return call(method, params, linkId: linkId, flags: 0x04);
  }
}

class _FakeAudioRecordBridge implements AudioRecordBridge {
  _FakeAudioRecordBridge({
    this.permissionGranted = true,
    this.requestResult = true,
  });

  bool permissionGranted;
  bool requestResult;
  int startCount = 0;
  int stopCount = 0;
  bool active = false;

  final StreamController<AudioPcmChunk> controller =
      StreamController<AudioPcmChunk>.broadcast();

  @override
  Future<bool> hasPermission() async => permissionGranted;

  @override
  Future<bool> requestPermission() async => requestResult;

  @override
  Future<void> start({int sampleRate = AudioRecordChannel.defaultSampleRate}) async {
    startCount += 1;
    active = true;
  }

  @override
  Future<void> stop() async {
    stopCount += 1;
    active = false;
  }

  @override
  Stream<AudioPcmChunk> get pcmStream => controller.stream;

  void emitPcm(int byteLen, {double rms = 0.08, int? durationMs}) {
    controller.add(
      AudioPcmChunk(
        bytes: Uint8List(byteLen),
        rms: rms,
        sampleRate: 16000,
        durationMs: durationMs,
      ),
    );
  }

  Future<void> close() => controller.close();
}

BotItem _sampleBot({int id = 11, String name = '主控Bot'}) => BotItem(
      id: id,
      projId: 1,
      name: name,
      roleTitle: '研发',
      vendorId: 'claude',
      modelId: 'claude-sonnet-4-5',
      reasoningTier: 'medium',
      permMode: 'default',
      execDeviceId: 'dev-1',
      bindEpoch: 1,
      accentColorValue: 0xFF3B82F6,
      isManager: id == 11,
      groupId: 0,
    );

void main() {
  group('BF-497: frame batching, interleaved timeline blocks & relative completion time', () {
    test('ChatStreamFrameBatcher coalesces <16ms bursts with 0 lost chunks and sync terminal flush', () {
      final List<Map<String, Object?>> flushed = <Map<String, Object?>>[];
      final ChatStreamFrameBatcher batcher = ChatStreamFrameBatcher(
        onFlushBatch: (Map<String, Object?> payload, int _) =>
            flushed.add(payload),
      );
      addTearDown(batcher.dispose);

      // First chunk flushes immediately (leading edge).
      batcher.enqueueOrFlush(
        convId: 10,
        kind: 'delta',
        payload: <String, Object?>{
          'conv_id': 10,
          'kind': 'delta',
          'turn_id': 1,
          'block_seq': 1,
          'delta': 'Hello',
        },
        nowMs: 1000,
      );
      expect(flushed.length, equals(1));

      // Three rapid chunks within 5ms coalesce into 1 buffered bucket.
      for (final String piece in <String>[' ', 'world', '!']) {
        batcher.enqueueOrFlush(
          convId: 10,
          kind: 'delta',
          payload: <String, Object?>{
            'conv_id': 10,
            'kind': 'delta',
            'turn_id': 1,
            'block_seq': 1,
            'delta': piece,
          },
          nowMs: 1004,
        );
      }
      expect(flushed.length, equals(1));
      expect(batcher.hasPending, isTrue);

      // Synchronous flush drains coalesced payload cleanly without losing any char.
      batcher.flushConv(10);
      expect(flushed.length, equals(2));
      expect(flushed[1]['delta'], equals(' world!'));
      expect(batcher.hasPending, isFalse);
    });

    test('ChatNotifier flushes buffered deltas synchronously before tool_step & done and preserves blocks + finishedAtMs', () {
      final ChatNotifier notifier = ChatNotifier(const ChatState.empty());
      addTearDown(notifier.dispose);

      notifier.applyTurnStreamPush(<String, Object?>{
        'conv_id': 77,
        'bot_id': 11,
        'turn_id': 9,
        'kind': 'thinking',
        'block_seq': 1,
        'delta': '先查代码',
      }, nowMs: 1000);
      notifier.applyTurnStreamPush(<String, Object?>{
        'conv_id': 77,
        'bot_id': 11,
        'turn_id': 9,
        'kind': 'tool_step',
        'block_seq': 2,
        'tool_id': 't1',
        'name': 'read_file',
        'status': 'done',
        'summary': 'chat_state.dart',
      }, nowMs: 1002);
      notifier.applyTurnStreamPush(<String, Object?>{
        'conv_id': 77,
        'bot_id': 11,
        'turn_id': 9,
        'kind': 'delta',
        'block_seq': 3,
        'delta': '第一段',
      }, nowMs: 1004);
      notifier.applyTurnStreamPush(<String, Object?>{
        'conv_id': 77,
        'bot_id': 11,
        'turn_id': 9,
        'kind': 'delta',
        'block_seq': 3,
        'delta': '补充',
      }, nowMs: 1006);
      notifier.applyTurnStreamPush(<String, Object?>{
        'conv_id': 77,
        'bot_id': 11,
        'turn_id': 9,
        'kind': 'done',
        'finished_at_ms': 15000,
      }, nowMs: 15000);

      final TurnStreamSnapshot? snap = notifier.state.streamFor(77);
      expect(snap, isNotNull);
      expect(snap!.active, isFalse);
      expect(snap.content, equals('第一段补充'));
      expect(snap.finishedAtMs, equals(15000));
      expect(snap.blocks.map((StreamTimelineBlock b) => b.kind).toList(),
          equals(<String>['thinking', 'tool', 'text']));
    });

    testWidgets('TurnTimelineView renders interleaved thinking/tool/text in exact seq order & RelativeCompletionTicker updates via minuteClockProvider', (WidgetTester tester) async {
      DateTime fakeNow = DateTime.fromMillisecondsSinceEpoch(1700000060000);
      final MinuteClockNotifier clock = MinuteClockNotifier(
        nowProvider: () => fakeNow,
        startPaused: true,
      );

      const List<StreamTimelineBlock> blocks = <StreamTimelineBlock>[
        StreamTimelineBlock(seq: 1, kind: 'thinking', text: '分析步骤一'),
        StreamTimelineBlock(seq: 2, kind: 'tool', toolId: 'c1', name: 'read_file', status: 'done', summary: 'a.dart'),
        StreamTimelineBlock(seq: 3, kind: 'text', text: '中间说明段落'),
        StreamTimelineBlock(seq: 4, kind: 'tool', toolId: 'c2', name: 'grep', status: 'done', summary: 'agent'),
        StreamTimelineBlock(seq: 5, kind: 'text', text: '最终结论段落'),
      ];

      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            minuteClockProvider.overrideWith((Ref ref) => clock),
          ],
          child: MaterialApp(
            home: Scaffold(
              body: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  RelativeCompletionTicker(
                    finishedAtMs: fakeNow.millisecondsSinceEpoch - 20000,
                    pendingReview: true,
                    textKey: const Key('rel_time_label'),
                  ),
                  const TurnTimelineView(
                    blocks: blocks,
                    msgKeyId: 'm_interleaved',
                  ),
                ],
              ),
            ),
          ),
        ),
      );

      expect(find.text('已完成 · 刚刚 · 待审阅'), findsOneWidget);
      expect(find.text('中间说明段落'), findsOneWidget);
      expect(find.text('最终结论段落'), findsOneWidget);

      // Verify vertical chronological order: block 0 (process) < block 1 (mid text) < block 2 (process) < block 3 (final text).
      final double y0 = tester.getTopLeft(find.byKey(const Key('timeline_process_block_0'))).dy;
      final double y1 = tester.getTopLeft(find.byKey(const Key('timeline_text_block_1'))).dy;
      final double y2 = tester.getTopLeft(find.byKey(const Key('timeline_process_block_2'))).dy;
      final double y3 = tester.getTopLeft(find.byKey(const Key('timeline_text_block_3'))).dy;
      expect(y0 < y1 && y1 < y2 && y2 < y3, isTrue);

      // Advance global clock by 5 minutes without per-bubble timers.
      fakeNow = fakeNow.add(const Duration(minutes: 5));
      clock.tickNow();
      await tester.pump();
      expect(find.text('已完成 · 5 分钟前 · 待审阅'), findsOneWidget);
    });
  });

  group('BF-500: native 16kHz PCM channel, <=20s slicing, 120s auto-stop & cursor insert', () {
    test('AudioSegmentRecorder slices <=20s continuously without dropping mic and auto-stops at 120s', () async {
      final _FakeAudioRecordBridge bridge = _FakeAudioRecordBridge();
      addTearDown(bridge.close);

      final List<RecordedAudioSegment> segments = <RecordedAudioSegment>[];
      String? autoStopReason;
      final AudioSegmentRecorder recorder = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segments.add,
        onAutoStopped: (String reason) => autoStopReason = reason,
      );
      addTearDown(recorder.dispose);

      expect(await recorder.start(), isTrue);
      expect(bridge.startCount, equals(1));
      expect(recorder.isRecording, isTrue);

      // Emit 25s of continuous speech (800_000 bytes at 32KB/s): must slice a 20s (640KB) segment while mic stays active!
      bridge.emitPcm(640000, rms: 0.12, durationMs: 20000);
      bridge.emitPcm(160000, rms: 0.12, durationMs: 5000);
      await Future<void>.delayed(Duration.zero);

      expect(segments.length, equals(1));
      expect(segments.first.pcmBytes.length, lessThanOrEqualTo(AudioRecordChannel.maxSegmentBytes));
      expect(segments.first.isFinal, isFalse);
      expect(recorder.isRecording, isTrue);
      expect(bridge.stopCount, equals(0));

      // Emit 1.2s of silence after 5s of speech (Yiwei >=3s -> 760ms) -> auto-commits second segment, still keeping mic open.
      bridge.emitPcm(38400, rms: 0.002, durationMs: 2200);
      await Future<void>.delayed(Duration.zero);
      expect(segments.length, equals(2));
      expect(segments[1].isFinal, isFalse);
      expect(recorder.isRecording, isTrue);

      // Push remaining duration past 120s hard cap -> auto-stops & releases mic.
      bridge.emitPcm(32000, rms: 0.10, durationMs: 95000);
      await Future<void>.delayed(Duration.zero);
      expect(recorder.isRecording, isFalse);
      expect(bridge.stopCount, greaterThanOrEqualTo(1));
      expect(autoStopReason, contains('120 秒'));
    });

    test('AudioSegmentRecorder reports permission denied cleanly without starting mic', () async {
      final _FakeAudioRecordBridge deniedBridge = _FakeAudioRecordBridge(
        permissionGranted: false,
        requestResult: false,
      );
      addTearDown(deniedBridge.close);

      String? errMsg;
      final AudioSegmentRecorder recorder = AudioSegmentRecorder(
        bridge: deniedBridge,
        onSegmentReady: (_) {},
        onError: (String msg) => errMsg = msg,
      );
      addTearDown(recorder.dispose);

      expect(await recorder.start(), isFalse);
      expect(deniedBridge.startCount, equals(0));
      expect(errMsg, contains('麦克风权限'));
    });

    testWidgets('VoiceRecordButton proxies 5723 voice.asr.transcribe and inserts at cursor without auto-sending', (WidgetTester tester) async {
      final _RecordingRpc rpc = _RecordingRpc()
        ..handler = (String method, Map<String, Object?> params) {
          if (method == 'voice.asr.transcribe') {
            return <String, Object?>{
              'ok': true,
              'text': '实时语音',
              'latency_ms': 38,
            };
          }
          return <String, Object?>{'ok': true};
        };
      final _FakeAudioRecordBridge bridge = _FakeAudioRecordBridge();
      addTearDown(bridge.close);

      final BotItem bot = _sampleBot();
      final ChatNotifier chat = ChatNotifier(const ChatState.empty(), rpc: rpc);
      chat.setDraft(11, '前缀后缀');
      final VoiceAsrNotifier asr = VoiceAsrNotifier(
        const VoiceAsrState(
          config: VoiceAsrConfig(enabled: true, mode: 'local', language: 'zh'),
          loaded: true,
        ),
        rpc: rpc,
      );

      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            chatProvider.overrideWith((Ref ref) => chat),
            voiceAsrProvider.overrideWith((Ref ref) => asr),
            audioRecordChannelProvider.overrideWithValue(bridge),
          ],
          child: MaterialApp(
            home: Scaffold(
              body: ChatComposerBar(bot: bot, convId: 11),
            ),
          ),
        ),
      );

      // Move caret between '前缀' and '后缀' (offset 2).
      final EditableText editable = tester.widget<EditableText>(find.byType(EditableText));
      editable.controller.selection = const TextSelection.collapsed(offset: 2);
      await tester.pump();

      // Tap mic button to start recording.
      expect(find.byType(VoiceRecordButton), findsOneWidget);
      expect(find.byKey(const Key('composer_voice_record_btn')), findsOneWidget);
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(find.byKey(const Key('composer_voice_recording_pill')), findsOneWidget);

      // Emit speech + stop recording -> triggers 5723 transcribe.
      bridge.emitPcm(32000, rms: 0.15, durationMs: 1000);
      await tester.pump();
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pumpAndSettle();

      // Verify 5723 was called with pcm16le @ 16kHz, text inserted at caret, and chat.msg.send was NEVER called!
      final Iterable<({String method, Map<String, Object?> params, int? linkId})> asrCalls =
          rpc.calls.where((c) => c.method == 'voice.asr.transcribe');
      expect(asrCalls.length, equals(1));
      expect(asrCalls.first.params['format'], equals('pcm16le'));
      expect(asrCalls.first.params['sample_rate'], equals(16000));
      expect(rpc.calls.where((c) => c.method == 'chat.msg.send'), isEmpty);
      expect(chat.state.draftFor(11), equals('前缀 实时语音后缀'));
    });
  });

  group('BF-479: structured quote card, top composer quote bar & reply_to_msg_id', () {
    test('parseLegacyQuotedContent parses old > Sender: snippet & > [引用] formats', () {
      final ({ResolvedMessageQuote? quote, String body}) parsed =
          parseLegacyQuotedContent('> 架构师: 请检查内存泄漏\n\n好的，马上查');
      expect(parsed.quote, isNotNull);
      expect(parsed.quote!.sender, equals('架构师'));
      expect(parsed.quote!.snippet, equals('请检查内存泄漏'));
      expect(parsed.body, equals('好的，马上查'));

      final ({ResolvedMessageQuote? quote, String body}) bracket =
          parseLegacyQuotedContent('> [引用] 旧消息摘要\n新回复');
      expect(bracket.quote, isNotNull);
      expect(bracket.quote!.snippet, equals('旧消息摘要'));
      expect(bracket.body, equals('新回复'));
    });

    testWidgets('ComposerQuoteBar renders quote, sends reply_to_msg_id, and ChatMessageList renders clickable MessageQuoteCard', (WidgetTester tester) async {
      final _RecordingRpc rpc = _RecordingRpc()
        ..handler = (String method, Map<String, Object?> params) =>
            <String, Object?>{'ok': true, 'conv_seq': 3, 'msg_id': 303};
      final BotItem bot = _sampleBot();
      final ChatNotifier chat = ChatNotifier(const ChatState.empty(), rpc: rpc);
      const ChatMessage m1 = ChatMessage(
        convId: 11,
        convSeq: 1,
        msgId: 101,
        clientMsgId: 'm1',
        senderName: '主控Bot',
        isUser: false,
        content: '这是原始参考消息内容',
        createdAtMs: 1700000001000,
      );
      const ChatMessage m2 = ChatMessage(
        convId: 11,
        convSeq: 2,
        msgId: 102,
        clientMsgId: 'm2',
        senderName: '我',
        isUser: true,
        content: '针对这条回复一下',
        createdAtMs: 1700000002000,
        replyToMsgId: 101,
        replyToSeq: 1,
      );
      chat.upsertMessage(m1);
      chat.upsertMessage(m2);
      chat.setReplyTarget(11, m1);
      chat.setDraft(11, '第二条带引用消息');

      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            chatProvider.overrideWith((Ref ref) => chat),
          ],
          child: MaterialApp(
            home: Scaffold(
              body: Column(
                children: <Widget>[
                  const Expanded(child: ChatMessageList(convId: 11)),
                  ChatComposerBar(bot: bot, convId: 11),
                ],
              ),
            ),
          ),
        ),
      );

      // Structured quote card appears inside m2 with sender + snippet and is clickable to jump.
      expect(find.byKey(const Key('msg_quote_card_m2')), findsOneWidget);
      expect(find.byKey(const Key('msg_quote_jump_m2')), findsOneWidget);
      await tester.tap(find.byKey(const Key('msg_quote_jump_m2')));
      await tester.pump(const Duration(milliseconds: 300));

      // Top composer quote bar displays m1 snippet; sending passes reply_to_msg_id=101.
      expect(find.byKey(const Key('composer_reply_banner')), findsOneWidget);
      await tester.tap(find.byKey(const Key('composer_send_btn')));
      await tester.pump(const Duration(milliseconds: 100));

      final sendCall = rpc.calls.firstWhere((c) => c.method == 'chat.msg.send');
      expect(sendCall.params['reply_to_msg_id'], equals(101));
      expect(chat.state.replyTargetFor(11), isNull);
      // Settle the optimistic waking stream so zero timers remain on teardown.
      chat.applyTurnStreamPush(<String, Object?>{
        'conv_id': 11,
        'bot_id': 11,
        'turn_id': 1,
        'kind': 'done',
      });
      await tester.pump(const Duration(milliseconds: 1700));
    });
  });

  group('BF-485: long draft switch preserves selection and tail scroll', () {
    testWidgets('switching convId and returning restores saved caret and scrolls long draft to tail', (WidgetTester tester) async {
      final ChatNotifier chat = ChatNotifier(const ChatState.empty());
      final String longDraft =
          List<String>.generate(14, (int i) => '长草稿第 ${i + 1} 行内容用于验证滚动与光标保持').join('\n');
      chat.setDraft(10, longDraft);
      chat.setDraft(20, '短草稿');

      final BotItem bot = _sampleBot();
      int activeConv = 10;
      late StateSetter setOuterState;

      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[chatProvider.overrideWith((Ref ref) => chat)],
          child: MaterialApp(
            home: Scaffold(
              body: StatefulBuilder(
                builder: (BuildContext context, StateSetter setState) {
                  setOuterState = setState;
                  return ChatComposerBar(bot: bot, convId: activeConv);
                },
              ),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      EditableText editable = tester.widget<EditableText>(find.byType(EditableText));
      expect(editable.controller.selection.extentOffset, equals(longDraft.length));
      expect(editable.scrollController, isNotNull);
      expect(editable.scrollController!.position.maxScrollExtent, greaterThan(0));
      expect(
        editable.scrollController!.offset,
        closeTo(editable.scrollController!.position.maxScrollExtent, 1.0),
      );

      // Switch to conv 20 then back to conv 10.
      setOuterState(() => activeConv = 20);
      await tester.pumpAndSettle();
      expect(tester.widget<EditableText>(find.byType(EditableText)).controller.text, equals('短草稿'));

      setOuterState(() => activeConv = 10);
      await tester.pumpAndSettle();
      editable = tester.widget<EditableText>(find.byType(EditableText));
      expect(editable.controller.text, equals(longDraft));
      expect(editable.controller.selection.extentOffset, equals(longDraft.length));
      expect(
        editable.scrollController!.offset,
        closeTo(editable.scrollController!.position.maxScrollExtent, 1.0),
      );
    });
  });

  group('BF-490: seamless session handoff collapsible divider', () {
    testWidgets('ChatMessageList renders collapsed HandoffDivider and expands summary on tap', (WidgetTester tester) async {
      final ChatNotifier chat = ChatNotifier(const ChatState.empty());
      chat.applyMessagePush(<String, Object?>{
        'conv_id': 55,
        'msg_id': 8801,
        'conv_seq': 4,
        'msg_kind': 'session_handoff',
        'sender_type': 'system',
        'card_json': '{"kind":"handoff","summary":"已完成前序编译，交接给新会话继续测试","old_sess":"sess_alpha_11112222","new_sess":"sess_beta_33334444","reason":"context_high"}',
      });

      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[chatProvider.overrideWith((Ref ref) => chat)],
          child: const MaterialApp(
            home: Scaffold(body: ChatMessageList(convId: 55)),
          ),
        ),
      );

      expect(find.byType(HandoffDivider), findsOneWidget);
      expect(find.byKey(const Key('msg_handoff_divider_8801')), findsOneWidget);
      expect(find.textContaining('上下文水位高'), findsOneWidget);
      expect(find.byKey(const Key('msg_handoff_summary_8801')), findsNothing);

      await tester.tap(find.byKey(const Key('msg_handoff_toggle_8801')));
      await tester.pump();
      expect(find.byKey(const Key('msg_handoff_summary_8801')), findsOneWidget);
      expect(find.textContaining('已完成前序编译'), findsOneWidget);
      expect(find.textContaining('→'), findsOneWidget);
    });
  });

  group('BF-493: strict subagent tool classification', () {
    test('paths containing agent do not misclassify as subagent; exact subagent tools do', () {
      expect(
        classifyToolStep('read_file', detail: '/src/agent/subagent_manager.dart').isSubagent,
        isFalse,
      );
      expect(
        classifyToolStep('read_file', detail: '/src/agent/subagent_manager.dart').category,
        equals(TurnToolCategory.readFile),
      );
      expect(
        classifyToolStep('grep', detail: 'invoke_subagent in chat.dart').isSubagent,
        isFalse,
      );
      expect(classifyToolStep('invoke_subagent').isSubagent, isTrue);
      expect(classifyToolStep('define_subagent').isSubagent, isTrue);
      expect(classifyToolStep('manage_subagents').isSubagent, isTrue);
      expect(classifyToolStep('spawn_agent').isSubagent, isTrue);
      expect(classifyToolStep('agent_call').isSubagent, isTrue);
      expect(classifyToolStep('调用子代理').isSubagent, isTrue);
    });
  });

  group('BF-494: circular downward arrow scroll-to-bottom button (180px threshold)', () {
    testWidgets('button stays hidden near bottom, appears >=180px away, shows stream dot, and scrolls to bottom on tap', (WidgetTester tester) async {
      expect(ChatMessageList.scrollToBottomThresholdPx, equals(180.0));
      final ChatNotifier chat = ChatNotifier(const ChatState.empty());
      for (int i = 1; i <= 30; i += 1) {
        chat.upsertMessage(
          ChatMessage(
            convId: 90,
            convSeq: i,
            msgId: 9000 + i,
            clientMsgId: 'm_$i',
            senderName: i.isEven ? 'Bot' : '我',
            isUser: i.isOdd,
            content: '测试长列表消息 #$i 用于验证 180px 回到底部按钮阈值\n第二行正文撑开高度',
            createdAtMs: 1700000000000 + i * 1000,
          ),
        );
      }
      chat.applyTurnStreamPush(<String, Object?>{
        'conv_id': 90,
        'bot_id': 11,
        'turn_id': 5,
        'kind': 'delta',
        'delta': '正在输出中…',
      });

      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[chatProvider.overrideWith((Ref ref) => chat)],
          child: const MaterialApp(
            home: Scaffold(
              body: SizedBox(height: 400, child: ChatMessageList(convId: 90)),
            ),
          ),
        ),
      );
      await tester.pump(const Duration(milliseconds: 50));

      // Scroll to exact bottom first -> button hidden.
      final ScrollableState scrollable = tester.state<ScrollableState>(find.byType(Scrollable));
      scrollable.position.jumpTo(scrollable.position.maxScrollExtent);
      await tester.pump();
      expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsNothing);

      // Scroll up by 120px (< 180px threshold) -> still hidden.
      scrollable.position.jumpTo(scrollable.position.maxScrollExtent - 120);
      await tester.pump();
      expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsNothing);

      // Scroll up by 240px (>= 180px threshold) -> circular down-arrow + streaming blue dot appear!
      scrollable.position.jumpTo(scrollable.position.maxScrollExtent - 240);
      await tester.pump();
      expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsOneWidget);
      expect(find.byKey(const Key('chat_scroll_to_bottom_stream_dot')), findsOneWidget);

      // Tap button -> smoothly scrolls back to bottom and hides button.
      await tester.tap(find.byKey(const Key('chat_scroll_to_bottom_btn')));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 300));
      await tester.pump();
      expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsNothing);
    });
  });

  group('BF-491 / BF-571: multi-bot collaboration live rendering (named_group, dm_bot & dm_human isolation)', () {
    testWidgets('renders peer bot messages with real senderBotId attribution in named_group & dm_bot while isolating dm_human', (WidgetTester tester) async {
      final BotItem botA = _sampleBot(id: 201, name: '架构Bot');
      final BotItem botB = _sampleBot(id: 202, name: '研发Bot');
      final WorkspaceNotifier ws = WorkspaceNotifier(
        WorkspaceState(
          projects: const <ProjectItem>[],
          groups: const <BotGroupItem>[],
          bots: <BotItem>[botA, botB],
          conversations: const <ConversationItem>[
            ConversationItem(
              id: 300,
              projId: 1,
              title: '架构与研发协作群',
              isGroup: true,
              memberBotIds: <int>[201, 202],
            ),
            ConversationItem(
              id: 301,
              projId: 1,
              title: '研发Bot',
              isGroup: false,
              memberBotIds: <int>[202],
            ),
            ConversationItem(
              id: 302,
              projId: 1,
              title: '架构Bot ↔ 研发Bot',
              isGroup: false,
              memberBotIds: <int>[201, 202],
            ),
          ],
          selectedProjectId: 1,
          selectedBotId: 202,
          selectedConvId: 300,
        ),
      );
      final ChatNotifier chat = ChatNotifier(const ChatState.empty());

      // Bot B is actively streaming in named_group conv 300.
      chat.applyTurnStreamPush(<String, Object?>{
        'conv_id': 300,
        'bot_id': 202,
        'turn_id': 44,
        'kind': 'delta',
        'delta': '研发Bot正在回复',
      });
      // Bot A posts a collaboration message in named_group conv 300.
      chat.applyMessagePush(<String, Object?>{
        'event': 'msg.send',
        'conv_id': 300,
        'msg_id': 5001,
        'conv_seq': 1,
        'sender_type': 'bot',
        'sender_bot_id': 201,
        'body_text': '请研发Bot核对接口字段',
      });
      // BF-571: Bot A messages Bot B in their dedicated dm_bot conv 302 (NOT polluting dm_human).
      chat.applyMessagePush(<String, Object?>{
        'event': 'msg.send',
        'conv_id': 302,
        'msg_id': 5002,
        'conv_seq': 1,
        'sender_type': 'bot',
        'sender_bot_id': 201,
        'body_text': '已通过私聊单线同步进度',
      });
      // Bot B replies to human in dm_human conv 301; stray peer message in dm_human is isolated in dialog view.
      chat.applyMessagePush(<String, Object?>{
        'event': 'msg.send',
        'conv_id': 301,
        'msg_id': 5003,
        'conv_seq': 1,
        'sender_type': 'bot',
        'sender_bot_id': 202,
        'body_text': '研发Bot主对话汇报',
      });
      chat.applyMessagePush(<String, Object?>{
        'event': 'msg.send',
        'conv_id': 301,
        'msg_id': 5004,
        'conv_seq': 2,
        'sender_type': 'bot',
        'sender_bot_id': 201,
        'body_text': '历史串味不应现身对话视角',
      });

      // Bot B's live stream MUST still be active!
      expect(chat.state.streamFor(300)?.active, isTrue);
      expect(chat.state.streamFor(300)?.botId, equals(202));

      // 1) named_group conv 300 renders peer attribution + live stream.
      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            workspaceProvider.overrideWith((Ref ref) => ws),
            chatProvider.overrideWith((Ref ref) => chat),
          ],
          child: const MaterialApp(
            home: Scaffold(body: ChatMessageList(convId: 300)),
          ),
        ),
      );
      expect(find.text('架构Bot'), findsOneWidget);
      expect(find.text('请研发Bot核对接口字段'), findsOneWidget);
      expect(find.text('研发Bot正在回复'), findsOneWidget);

      // 2) dm_bot conv 302 renders peer Bot A's message cleanly.
      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            workspaceProvider.overrideWith((Ref ref) => ws),
            chatProvider.overrideWith((Ref ref) => chat),
          ],
          child: const MaterialApp(
            home: Scaffold(body: ChatMessageList(convId: 302)),
          ),
        ),
      );
      expect(find.text('架构Bot'), findsOneWidget);
      expect(find.text('已通过私聊单线同步进度'), findsOneWidget);

      // 3) dialog perspective on dm_human conv 301 isolates stray peer bot messages.
      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            workspaceProvider.overrideWith((Ref ref) => ws),
            chatProvider.overrideWith((Ref ref) => chat),
          ],
          child: const MaterialApp(
            home: Scaffold(body: ChatMessageList(convId: 301)),
          ),
        ),
      );
      expect(find.text('研发Bot主对话汇报'), findsOneWidget);
      expect(find.text('历史串味不应现身对话视角'), findsNothing);

      // 4) bot perspective merges dm_human + dm_bot + named_group and aligns anchorBot (202) right.
      ws.setPerspective(ChatPerspective.bot);
      await tester.pump();
      expect(find.text('研发Bot主对话汇报'), findsOneWidget);
      expect(find.text('已通过私聊单线同步进度'), findsOneWidget);
      expect(find.text('请研发Bot核对接口字段'), findsOneWidget);
      expect(find.byKey(const Key('bot_right_bubble_srv_301_5003')), findsOneWidget);
    });
  });
}

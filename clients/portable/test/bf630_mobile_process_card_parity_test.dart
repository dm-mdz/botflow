import 'dart:typed_data';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:botflow_portable/shared/widgets/live_phase_status_line.dart';
import 'package:botflow_portable/shared/widgets/markdown_block_splitter.dart';
import 'package:botflow_portable/shared/widgets/markdown_message_view.dart';
import 'package:botflow_portable/shared/widgets/phone_chat_message_row.dart';
import 'package:botflow_portable/shared/widgets/turn_timeline_view.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

const String _kAndroidVivoGrepShellCmd = '''
OUT=/Volumes/Example/Developer/Projects/BotFlow_w3_artifacts/live_snap_0116
adb devices -l
adb exec-out screencap -p > "\$OUT/android_vivo_live.png" 2>&1 || true
ls -la "\$OUT/android_vivo_live.png"
adb shell dumpsys package io.botflow.portable 2>/dev/null | grep -E "versionName|versionCode|lastUpdateTime" | head -n 5 || true
''';

class _SpyHistoryTransport implements PrimaryTransport {
  _SpyHistoryTransport({
    required this.connectionId,
    required this.endpoint,
    required this.peerSpkiFingerprint,
    required this.onHistoryCall,
  });

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  @override
  final String peerSpkiFingerprint;
  final void Function() onHistoryCall;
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
    if (method == 'chat.msg.history') {
      onHistoryCall();
      return <String, Object?>{'ok': true, 'messages': <Object?>[]};
    }
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }
}

const String _kLiveMultiLineShellCmd = '''
OUT=/Volumes/Example/Developer/Projects/BotFlow_w3_artifacts/live_snap_0116
xcrun devicectl device capture screenshot --timeout 10 --device 00000000-0000000000000000 --destination "\$OUT/iphone13_0118.png" 2>&1 &
P1=\$!
xcrun devicectl device capture screenshot --timeout 10 --device 00000000-0000000000000000 --destination "\$OUT/ipad_air4_0118.png" 2>&1 &
P2=\$!
wait \$P1 || true
wait \$P2 || true
ls -la "\$OUT"
''';

void main() {
  group('BF-630: Desktop 1:1 tool classification & concise single-line formatting', () {
    test('multi-line shell command ending with ls -la classifies as [终端], never [目录]', () {
      final TurnToolClassification cls = classifyToolStep(_kLiveMultiLineShellCmd);
      expect(cls.category, TurnToolCategory.terminal);
      expect(cls.badgeLabel, '终端');

      expect(classifyToolStep('cd /tmp && ls -la').category, TurnToolCategory.terminal);
      expect(classifyToolStep('run_command: ls -la /tmp').category, TurnToolCategory.terminal);
      expect(classifyToolStep('OUT=/tmp ls -la "\$OUT"').category, TurnToolCategory.terminal);
      expect(classifyToolStep('exec_command dir /s').category, TurnToolCategory.terminal);
      expect(classifyToolStep('shell: ls -la | head -n 5').category, TurnToolCategory.terminal);

      // Android vivo screenshot exact repro: shell command with `| grep -E` MUST be [终端], NEVER [搜索]/[目录].
      final TurnToolClassification vivoCls = classifyToolStep(_kAndroidVivoGrepShellCmd);
      expect(vivoCls.category, TurnToolCategory.terminal);
      expect(vivoCls.badgeLabel, '终端');
      expect(classifyToolStep('grep -rn "foo" src/ | head -n 5').category, TurnToolCategory.terminal);
      expect(classifyToolStep('grep -rn "foo" && ls -la').category, TurnToolCategory.terminal);

      // Bare single-line ls/list_dir still classifies as [目录].
      final TurnToolClassification dirCls = classifyToolStep('ls -la /tmp');
      expect(dirCls.category, TurnToolCategory.listDir);
      expect(dirCls.badgeLabel, '目录');
      expect(classifyToolStep('list_dir').category, TurnToolCategory.listDir);

      // Explicit non-shell tool classifications preserved.
      expect(classifyToolStep('read_file').category, TurnToolCategory.readFile);
      expect(classifyToolStep('edit_file').category, TurnToolCategory.editFile);
      expect(classifyToolStep('grep').category, TurnToolCategory.searchCode);
      expect(classifyToolStep('invoke_subagent').category, TurnToolCategory.subagent);
    });

    test('formatConciseToolStepTitle & TurnToolStep.formattedLabel enforce single-line <=60 chars with 0 newlines', () {
      final String title = formatConciseToolStepTitle(_kLiveMultiLineShellCmd);
      expect(title.contains('\n'), isFalse);
      expect(title.contains('\r'), isFalse);
      expect(title.length, lessThanOrEqualTo(60));
      expect(title.startsWith('xcrun devicectl'), isTrue);
      expect(title.contains('ls -la'), isFalse);

      const TurnToolStep step = TurnToolStep(
        toolId: 't9',
        name: _kLiveMultiLineShellCmd,
        status: 'running',
        detail: 'line1\nline2\nline3 very long output detail that must be truncated cleanly on one line',
      );
      expect(step.formattedLabel.contains('\n'), isFalse);
      expect(step.formattedLabel.contains('\r'), isFalse);
      expect(step.formattedLabel, contains('xcrun devicectl'));
      expect(step.formattedLabel, isNot(contains('P1=\$!')));
    });
  });

  group('BF-630: LivePhaseStatusLine Desktop 1:1 header parity', () {
    testWidgets('renders 正在处理 · Xs · 执行终端命令 / 读取文件 on 1 line with ellipsis and sanitizes raw customPhaseLabel', (WidgetTester tester) async {
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(),
      );
      addTearDown(container.dispose);

      final int nowMs = DateTime.now().millisecondsSinceEpoch;
      final TurnStreamSnapshot shellSnap = TurnStreamSnapshot(
        convId: 301,
        botId: 101,
        turnId: 9,
        active: true,
        phase: 'streaming',
        startedAtMs: nowMs - 5200,
        toolSteps: const <TurnToolStep>[
          TurnToolStep(
            toolId: 't9',
            name: _kLiveMultiLineShellCmd,
            status: 'running',
          ),
        ],
      );
      final TurnStreamSnapshot readSnap = TurnStreamSnapshot(
        convId: 302,
        botId: 101,
        turnId: 10,
        active: true,
        phase: 'streaming',
        startedAtMs: nowMs - 3200,
        toolSteps: const <TurnToolStep>[
          TurnToolStep(
            toolId: 't10',
            name: 'read_file',
            status: 'running',
            detail: 'clients/portable/lib/main.dart',
          ),
        ],
      );
      final TurnStreamSnapshot rawCustomSnap = TurnStreamSnapshot(
        convId: 303,
        botId: 101,
        turnId: 11,
        active: true,
        phase: 'streaming',
        startedAtMs: nowMs - 4200,
        customPhaseLabel: '正在执行 $_kLiveMultiLineShellCmd',
      );

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  LivePhaseStatusLine(
                    snapshot: shellSnap,
                    labelKey: const Key('shell_phase_label'),
                  ),
                  LivePhaseStatusLine(
                    snapshot: readSnap,
                    labelKey: const Key('read_phase_label'),
                  ),
                  LivePhaseStatusLine(
                    snapshot: rawCustomSnap,
                    labelKey: const Key('custom_phase_label'),
                  ),
                ],
              ),
            ),
          ),
        ),
      );
      await tester.pump();

      final Text shellText =
          tester.widget<Text>(find.byKey(const Key('shell_phase_label')));
      expect(shellText.maxLines, 1);
      expect(shellText.overflow, TextOverflow.ellipsis);
      expect(shellText.data, contains('正在处理 · '));
      expect(shellText.data, endsWith(' · 执行终端命令'));
      expect(shellText.data!.contains('\n'), isFalse);
      expect(shellText.data, isNot(contains('OUT=')));
      expect(shellText.data, isNot(contains('ls -la')));

      final Text readText =
          tester.widget<Text>(find.byKey(const Key('read_phase_label')));
      expect(readText.maxLines, 1);
      expect(readText.overflow, TextOverflow.ellipsis);
      expect(readText.data, contains('正在处理 · '));
      expect(readText.data, endsWith(' · 读取文件'));

      final Text customText =
          tester.widget<Text>(find.byKey(const Key('custom_phase_label')));
      expect(customText.maxLines, 1);
      expect(customText.overflow, TextOverflow.ellipsis);
      expect(customText.data, contains('正在处理 · '));
      expect(customText.data, endsWith(' · 执行终端命令'));
      expect(customText.data!.contains('\n'), isFalse);
    });
  });

  group('BF-630: Zero double-dump & compact folded process card on Phone & Tablet', () {
    testWidgets('PhoneChatMessageRow & TabletChatMessageRow fold streaming steps by default, eliminate 正在执行 double-dump, and show concise single-line [终端] on expand', (WidgetTester tester) async {
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(),
      );
      addTearDown(container.dispose);

      const BotItem bot = BotItem(
        id: 101,
        projId: 1,
        groupId: 1,
        name: '总监·mac',
        roleTitle: '总监',
        vendorId: 'agy',
        modelId: 'gemini-neon-high',
        permMode: 'full',
        execDeviceId: 'dev-mac-mini',
        bindEpoch: 1,
      );
      final int nowMs = DateTime.now().millisecondsSinceEpoch;
      const List<StreamTimelineBlock> liveBlocks = <StreamTimelineBlock>[
        StreamTimelineBlock(
          seq: 1,
          kind: 'tool',
          toolId: 't9',
          name: _kLiveMultiLineShellCmd,
          status: 'running',
        ),
      ];
      final TurnStreamSnapshot liveStream = TurnStreamSnapshot(
        convId: 401,
        botId: 101,
        turnId: 99,
        active: true,
        phase: 'streaming',
        startedAtMs: nowMs - 5200,
        toolSteps: const <TurnToolStep>[
          TurnToolStep(
            toolId: 't9',
            name: _kLiveMultiLineShellCmd,
            status: 'running',
          ),
        ],
        blocks: liveBlocks,
      );
      final ChatMessage streamingMsg = ChatMessage(
        convId: 401,
        convSeq: 9,
        clientMsgId: 'bf630_live_msg',
        senderName: '总监·mac',
        senderBotId: 101,
        isUser: false,
        content: '',
        createdAtMs: nowMs - 5200,
        msgStatus: 'streaming',
        isStreaming: true,
        elapsedMs: 5200,
        blocks: liveBlocks,
      );

      for (final bool isTablet in <bool>[false, true]) {
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: SingleChildScrollView(
                  child: isTablet
                      ? TabletChatMessageRow(
                          message: streamingMsg,
                          senderBot: bot,
                          timelineBlocks: liveBlocks,
                          liveStream: liveStream,
                        )
                      : PhoneChatMessageRow(
                          message: streamingMsg,
                          senderBot: bot,
                          account: const AccountState.empty(),
                          timelineBlocks: liveBlocks,
                          liveStream: liveStream,
                        ),
                ),
              ),
            ),
          ),
        );
        await tester.pump();

        // 1. LivePhaseStatusLine renders Desktop 1:1 single-line header.
        final Text phaseText =
            tester.widget<Text>(find.byKey(const Key('live_turn_phase_label')));
        expect(phaseText.maxLines, 1);
        expect(phaseText.overflow, TextOverflow.ellipsis);
        expect(phaseText.data, contains('正在处理 · '));
        expect(phaseText.data, endsWith(' · 执行终端命令'));

        // 2. Zero double dump & zero multi-line raw shell dump on screen.
        expect(find.textContaining('正在执行 '), findsNothing);
        expect(find.textContaining('[目录]'), findsNothing);
        expect(find.textContaining('P1=\$!'), findsNothing);
        expect(find.textContaining('wait \$P1'), findsNothing);
        expect(find.textContaining('ls -la'), findsNothing);

        // 3. Compactly folded by default during streaming.
        expect(find.byKey(const Key('turn_process_steps_body')), findsNothing);
        expect(find.text('执行过程 · 1 个步骤'), findsOneWidget);

        // 4. Tapping expands ONLY concise single-line [终端] step with maxLines=1.
        await tester.tap(find.byKey(const Key('turn_process_toggle')));
        await tester.pump();
        expect(find.byKey(const Key('turn_process_steps_body')), findsOneWidget);

        final Finder stepFinder = find.descendant(
          of: find.byKey(const Key('turn_process_steps_body')),
          matching: find.textContaining('[终端]'),
        );
        expect(stepFinder, findsOneWidget);
        final Text stepText = tester.widget<Text>(stepFinder);
        expect(stepText.maxLines, 1);
        expect(stepText.overflow, TextOverflow.ellipsis);
        expect(stepText.data!.contains('\n'), isFalse);
        expect(stepText.data, contains('xcrun devicectl'));
        expect(stepText.data, isNot(contains('[目录]')));
        expect(stepText.data, isNot(contains('ls -la')));
      }
    });

    testWidgets('standalone TurnTimelineView shows Desktop header and zero duplicate 正在执行 line', (WidgetTester tester) async {
      const List<StreamTimelineBlock> blocks = <StreamTimelineBlock>[
        StreamTimelineBlock(
          seq: 1,
          kind: 'tool',
          toolId: 't9',
          name: _kLiveMultiLineShellCmd,
          status: 'running',
        ),
      ];

      await tester.pumpWidget(
        const MaterialApp(
          home: Scaffold(
            body: TurnTimelineView(
              blocks: blocks,
              isStreaming: true,
              totalElapsedMs: 6000,
              msgKeyId: 'standalone_bf630',
            ),
          ),
        ),
      );
      await tester.pump();

      expect(find.text('正在处理 · 6s · 执行终端命令'), findsOneWidget);
      expect(find.textContaining('正在执行 '), findsNothing);
      expect(find.textContaining('[目录]'), findsNothing);
      expect(find.textContaining('P1=\$!'), findsNothing);

      final Finder stepFinder = find.descendant(
        of: find.byKey(const Key('turn_process_steps_body')),
        matching: find.textContaining('[终端]'),
      );
      expect(stepFinder, findsOneWidget);
      final Text stepText = tester.widget<Text>(stepFinder);
      expect(stepText.maxLines, 1);
      expect(stepText.overflow, TextOverflow.ellipsis);
      expect(stepText.data!.contains('\n'), isFalse);
    });
  });

  group('#23309 P-3: Markdown settled prefix block LRU + active tail incremental parse', () {
    test('splitMarkdownBlocks preserves fenced code blocks with blank lines and splits top-level blocks cleanly', () {
      const String doc = '''
# Title

Paragraph one settled.

```dart
void main() {

  print("blank line inside fence");
}
```

Active streaming tail''';
      final List<String> blocks = splitMarkdownBlocks(doc);
      expect(blocks.length, 4);
      expect(blocks[0], '# Title');
      expect(blocks[1], 'Paragraph one settled.');
      expect(blocks[2], contains('print("blank line inside fence")'));
      expect(blocks[3], 'Active streaming tail');
    });

    test('streaming tokens on tail block perform O(1) settled prefix LRU hits without evicting prefix cache', () {
      MarkdownMessageView.clearAstCache();
      const String settledPrefix = '''
# Summary

Settled paragraph one with **bold** and `code`.

```bash
echo "settled code block"
```

''';
      // First streaming frame parses 3 settled blocks + 1 active tail = 4 block parses, caches 3 settled blocks.
      MarkdownMessageView.parseCachedNodes(
        '${settledPrefix}Tail token 0',
        streaming: true,
      );
      expect(MarkdownMessageView.debugAstCacheLength, 3);
      final int parsesAfterFirst = MarkdownMessageView.debugBlockParseCount;
      expect(parsesAfterFirst, 4);

      // 20 subsequent streaming deltas on the tail block -> ONLY 1 block parse per delta (0 prefix re-parses)!
      for (int i = 1; i <= 20; i += 1) {
        MarkdownMessageView.parseCachedNodes(
          '${settledPrefix}Tail token 0 delta_$i',
          streaming: true,
        );
      }
      expect(MarkdownMessageView.debugBlockParseCount, parsesAfterFirst + 20);
      expect(MarkdownMessageView.debugAstCacheLength, 3);
    });
  });

  group('#23309 P-4 & Boss Iron Rule: single visible conv streaming + zero redundant full-body loadHistory', () {
    test('background conversations update lightweight presence dots ONLY without accumulating stream text/blocks; full-body TOPIC_MSG skips loadHistory', () async {
      int historyCalls = 0;
      const PrimaryEndpoint ep = PrimaryEndpoint(
        deviceId: 'mac-primary',
        host: '127.0.0.1',
        port: 41689,
        spkiFingerprint: 'sha256:test',
      );
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint e, int id) async =>
            _SpyHistoryTransport(
          connectionId: id,
          endpoint: e,
          peerSpkiFingerprint: e.spkiFingerprint,
          onHistoryCall: () => historyCalls += 1,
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
      final WorkspaceNotifier ws = WorkspaceNotifier(const WorkspaceState.empty());
      final PresenceNotifier presence = PresenceNotifier(const PresenceState.empty());
      final StreamTimelineNotifier timeline =
          StreamTimelineNotifier(const StreamTimelineState.empty());
      addTearDown(() {
        chat.dispose();
        ws.dispose();
        presence.dispose();
        timeline.dispose();
      });

      int visibleConvId = 10;
      chat.selectConversation(10);

      final void Function() unbind = bindPrimaryConnectorPushBridge(
        connector: connector,
        chatNotifier: chat,
        workspaceNotifier: ws,
        presenceNotifier: presence,
        timelineNotifier: timeline,
        readVisibleConvId: () => visibleConvId,
      );
      addTearDown(unbind);

      // 1) Visible conv 10 receives streaming tokens -> accumulated normally.
      int seq = 1;
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTurnStream,
        seq: seq++,
        payload: const <String, Object?>{
          'conv_id': 10,
          'bot_id': 101,
          'turn_id': 500,
          'kind': 'delta',
          'delta': 'visible-chunk',
        },
      );
      chat.flushPendingStreamDeltas();
      timeline.flushPendingDeltas();
      expect(chat.state.streamsByConv[10]?.content, 'visible-chunk');
      expect(timeline.state.blocksForConv(10), isNotEmpty);
      expect(presence.state.forBot(101)?.effectivePresenceCode, BotPresenceCode.streaming);

      // 2) 6 background bots (conv 21..26) blast 30 frames each -> ONLY presence dots update;
      //    ZERO stream snapshots or timeline blocks accumulated for background convs!
      for (int bgIdx = 0; bgIdx < 6; bgIdx += 1) {
        final int bgConv = 21 + bgIdx;
        final int bgBot = 201 + bgIdx;
        for (int tok = 0; tok < 30; tok += 1) {
          await connector.dispatchPushEnvelope(
            topic: BfTopics.topicTurnStream,
            seq: seq++,
            payload: <String, Object?>{
              'conv_id': bgConv,
              'bot_id': bgBot,
              'turn_id': 800 + bgIdx,
              'kind': tok == 0 ? 'thinking' : 'delta',
              'delta': 'bg-$bgConv-$tok ',
            },
          );
        }
      }
      chat.flushPendingStreamDeltas();
      timeline.flushPendingDeltas();

      for (int bgIdx = 0; bgIdx < 6; bgIdx += 1) {
        final int bgConv = 21 + bgIdx;
        final int bgBot = 201 + bgIdx;
        expect(presence.state.forBot(bgBot)?.effectivePresenceCode, BotPresenceCode.streaming);
        expect(chat.state.streamsByConv.containsKey(bgConv), isFalse);
        expect(timeline.state.blocksForConv(bgConv), isEmpty);
      }

      // 3) User backs out to Home/Bots tab (visibleConvId = 0) -> even conv 10 drops to presence-only.
      visibleConvId = 0;
      chat.clearBackgroundStreamsExcept(0);
      timeline.clearLiveConvsExcept(0);
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTurnStream,
        seq: seq++,
        payload: const <String, Object?>{
          'conv_id': 10,
          'bot_id': 101,
          'turn_id': 500,
          'kind': 'delta',
          'delta': 'should-not-accumulate',
        },
      );
      chat.flushPendingStreamDeltas();
      timeline.flushPendingDeltas();
      expect(chat.state.streamsByConv.containsKey(10), isFalse);
      expect(timeline.state.blocksForConv(10), isEmpty);

      // 4) P-4: Complete-body TOPIC_MSG on visible conv 10 upserts directly with 0 loadHistory RPCs.
      visibleConvId = 10;
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicMsg,
        seq: seq++,
        payload: const <String, Object?>{
          'event': 'msg_created',
          'conv_id': 10,
          'msg_id': 777,
          'conv_seq': 12,
          'sender_type': 'bot',
          'body_text': 'Complete message body from push',
          'status': 'done',
        },
      );
      await Future<void>.delayed(const Duration(milliseconds: 30));
      expect(historyCalls, 0);
      expect(
        chat.state.messagesFor(10).any((ChatMessage m) => m.content == 'Complete message body from push'),
        isTrue,
      );
    });
  });
}

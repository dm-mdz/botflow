import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_push_helpers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/primary_session_sync.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/chat_popovers_and_sheets.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:botflow_portable/shared/widgets/home_compact_card.dart';
import 'package:botflow_portable/shared/widgets/live_phase_status_line.dart';
import 'package:botflow_portable/shared/widgets/system_notice_card.dart';
import 'package:botflow_portable/shared/widgets/turn_timeline_view.dart';

class _RecordingRpcClient implements PortableRpcClient {
  final List<({String method, Map<String, Object?> params, int? linkId})> calls =
      <({String method, Map<String, Object?> params, int? linkId})>[];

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
    if (method == 'chat.stream.resume') {
      return <String, Object?>{'ok': true, 'streams': <Object?>[]};
    }
    if (method == 'chat.msg.history') {
      return <String, Object?>{'ok': true, 'items': <Object?>[]};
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

class _FakeBridgeTransport implements PrimaryTransport {
  _FakeBridgeTransport(this.connectionId, this.endpoint);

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
  }) async {
    return <String, Object?>{'ok': true, 'items': <Object?>[], 'streams': <Object?>[]};
  }
}

WorkspaceState _buildMultiPerspectiveWorkspace() {
  const ProjectItem proj = ProjectItem(
    id: 1,
    name: 'BotFlow Core',
    managerBotId: 7,
    stages: <ProjectStage>[],
  );
  const BotItem bot7 = BotItem(
    id: 7,
    projId: 1,
    groupId: 0,
    name: '便携端研发',
    roleTitle: '便携端研发',
    vendorId: 'gemini',
    modelId: 'gemini-pro',
    permMode: 'workspace-write',
    execDeviceId: 'mac-mini',
    bindEpoch: 1,
    isManager: true,
    accentColorValue: 0xFF3B82F6,
  );
  const BotItem bot8 = BotItem(
    id: 8,
    projId: 1,
    groupId: 0,
    name: '前端架构师',
    roleTitle: '前端架构师',
    vendorId: 'codex',
    modelId: 'gpt-5',
    permMode: 'workspace-write',
    execDeviceId: 'mac-mini',
    bindEpoch: 1,
    accentColorValue: 0xFF10B981,
  );
  const BotItem bot9 = BotItem(
    id: 9,
    projId: 1,
    groupId: 0,
    name: '无关后台Bot',
    roleTitle: '后端研发',
    vendorId: 'claude',
    modelId: 'claude-4',
    permMode: 'workspace-write',
    execDeviceId: 'mac-mini',
    bindEpoch: 1,
    accentColorValue: 0xFFF59E0B,
  );
  const ConversationItem dmHuman101 = ConversationItem(
    id: 101,
    projId: 1,
    title: '我与便携端研发',
    isGroup: false,
    memberBotIds: <int>[7],
  );
  const ConversationItem dmBot202 = ConversationItem(
    id: 202,
    projId: 1,
    title: '便携端研发 ↔ 前端架构师',
    isGroup: false,
    memberBotIds: <int>[7, 8],
  );
  const ConversationItem group203 = ConversationItem(
    id: 203,
    projId: 1,
    title: '前端联调群',
    isGroup: true,
    memberBotIds: <int>[7, 8],
  );
  const ConversationItem dissolved204 = ConversationItem(
    id: 204,
    projId: 1,
    title: '已解散会话',
    isGroup: false,
    dissolved: true,
    memberBotIds: <int>[7, 8],
  );
  const ConversationItem unrelated305 = ConversationItem(
    id: 305,
    projId: 1,
    title: '无关后台会话',
    isGroup: false,
    memberBotIds: <int>[9],
  );
  return const WorkspaceState(
    projects: <ProjectItem>[proj],
    groups: <BotGroupItem>[],
    bots: <BotItem>[bot7, bot8, bot9],
    conversations: <ConversationItem>[
      dmHuman101,
      dmBot202,
      group203,
      dissolved204,
      unrelated305,
    ],
    selectedProjectId: 1,
    selectedBotId: 7,
    selectedConvId: 101,
  );
}

void main() {
  group('[Addendum #1] P1-PORTABLE-TOKEN acct.usage.query since_ms', () {
    test('computeLocalTodayStartMs returns exact local midnight epoch ms', () {
      final DateTime sample = DateTime(2026, 12, 20, 15, 42, 18, 999);
      final int expected = DateTime(2026, 12, 20).millisecondsSinceEpoch;
      expect(computeLocalTodayStartMs(now: sample), equals(expected));
    });

    test('syncAllStoresFromCore passes local midnight since_ms to acct.usage.query', () async {
      final _RecordingRpcClient rpc = _RecordingRpcClient();
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          primaryConnectorProvider.overrideWithValue(rpc),
        ],
      );
      addTearDown(container.dispose);

      final FutureProvider<void> runner = FutureProvider<void>(
        (Ref ref) => syncAllStoresFromCore(ref),
      );
      final DateTime before = DateTime.now();
      await container.read(runner.future);
      final DateTime after = DateTime.now();

      final Iterable<({String method, Map<String, Object?> params, int? linkId})> usageCalls =
          rpc.calls.where((c) => c.method == 'acct.usage.query');
      expect(usageCalls, hasLength(1));
      final Map<String, Object?> params = usageCalls.first.params;
      expect(params.containsKey('range'), isFalse);
      final int expectedBefore =
          DateTime(before.year, before.month, before.day).millisecondsSinceEpoch;
      final int expectedAfter =
          DateTime(after.year, after.month, after.day).millisecondsSinceEpoch;
      expect(
        params['since_ms'],
        anyOf(equals(expectedBefore), equals(expectedAfter)),
      );
      expect(usageCalls.first.linkId, equals(BfRpcIds.acctUsageQuery));
    });
  });

  group('[Addendum #2] P2 MCP raw JSON/stdout strip (BF-654 parity)', () {
    test('TurnToolStep.formattedLabel strips raw JSON & stdout prefixes', () {
      const TurnToolStep jsonObj = TurnToolStep(
        toolId: 't1',
        name: 'MCP Tool botflow_chat_send',
        status: 'done',
        detail: '{"ok":true,"msg_id":991,"conv_id":101}',
      );
      const TurnToolStep jsonArr = TurnToolStep(
        toolId: 't2',
        name: 'MCP Tool botflow_task_list',
        status: 'done',
        detail: '[{"id":26062,"status":"REVIEW"}]',
      );
      const TurnToolStep showingLines = TurnToolStep(
        toolId: 't3',
        name: 'read_file',
        status: 'done',
        detail: 'Showing lines 1-50 of 400',
      );
      const TurnToolStep cmdExited = TurnToolStep(
        toolId: 't4',
        name: 'run_command',
        status: 'done',
        detail: 'Command exited with code 0',
      );
      const TurnToolStep cleanSummary = TurnToolStep(
        toolId: 't5',
        name: 'MCP Tool botflow_chat_send',
        status: 'done',
        detail: '发送给前端架构师',
      );

      expect(jsonObj.formattedLabel, equals('MCP Tool botflow_chat_send (done)'));
      expect(jsonArr.formattedLabel, equals('MCP Tool botflow_task_list (done)'));
      expect(showingLines.formattedLabel, equals('read_file (done)'));
      expect(cmdExited.formattedLabel, equals('run_command (done)'));
      expect(
        cleanSummary.formattedLabel,
        equals('MCP Tool botflow_chat_send (done): 发送给前端架构师'),
      );
    });

    testWidgets('TurnTimelineView & TurnProcessCollapsePanel suppress raw JSON suffix on expand',
        (WidgetTester tester) async {
      await tester.pumpWidget(
        const MaterialApp(
          home: Scaffold(
            body: Column(
              children: <Widget>[
                TurnTimelineView(
                  isStreaming: false,
                  blocks: <StreamTimelineBlock>[
                    StreamTimelineBlock(
                      seq: 1,
                      kind: 'tool',
                      toolId: 'm1',
                      name: 'MCP Tool botflow_chat_send',
                      status: 'done',
                      summary: '{"ok":true,"delivered":true}',
                    ),
                  ],
                ),
                TurnProcessCollapsePanel(
                  summary: '',
                  steps: <String>[
                    'MCP Tool botflow_task_submit (done): {"ok":true}',
                  ],
                  defaultExpanded: true,
                ),
              ],
            ),
          ),
        ),
      );
      // Expand timeline process panel.
      await tester.tap(find.byKey(const Key('turn_process_toggle')).first);
      await tester.pump();

      expect(find.textContaining('MCP Tool botflow_chat_send (done)'), findsOneWidget);
      expect(find.textContaining('MCP Tool botflow_task_submit (done)'), findsOneWidget);
      expect(find.textContaining('{"ok"'), findsNothing);
    });
  });

  group('[Addendum #3] P1 Bot视角/Session stream visibility & 5929 resume', () {
    test('ChatVisibilityGate accepts Dialog / Session / Bot视角 dm_bot targets while blocking bg convs',
        () async {
      final WorkspaceState ws = _buildMultiPerspectiveWorkspace();
      final ChatVisibilityGate gate = ChatVisibilityGate();
      final ChatNotifier chatNotifier = ChatNotifier(const ChatState.empty());
      final WorkspaceNotifier wsNotifier = WorkspaceNotifier(ws);
      final PresenceNotifier presenceNotifier =
          PresenceNotifier(const PresenceState.empty());
      final StreamTimelineNotifier timelineNotifier =
          StreamTimelineNotifier(const StreamTimelineState.empty());
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int connId) async =>
            _FakeBridgeTransport(connId, ep),
        ed25519Verifier: ({required publicKey, required message, required signatureHex}) => true,
        trustedGroupPublicKey: Uint8List(32),
      );
      addTearDown(() async {
        await connector.dispose();
        chatNotifier.dispose();
        wsNotifier.dispose();
        presenceNotifier.dispose();
        timelineNotifier.dispose();
      });

      final void Function() unbind = bindPrimaryConnectorPushBridge(
        connector: connector,
        chatNotifier: chatNotifier,
        workspaceNotifier: wsNotifier,
        presenceNotifier: presenceNotifier,
        timelineNotifier: timelineNotifier,
        visibilityGate: gate,
      );
      addTearDown(unbind);

      // 1. Dialog on conv 101 -> drops dm_bot 202 and unrelated 305.
      gate.setForegroundPerspective(
        visible: true,
        perspective: ChatPerspective.dialog,
        convId: 101,
      );
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTurnStream,
        seq: 1,
        payload: <String, Object?>{
          'conv_id': 202,
          'bot_id': 7,
          'turn_id': 11,
          'kind': 'delta',
          'delta': 'dm_bot_dropped_in_dialog',
        },
      );
      expect(chatNotifier.hasActiveStreamFor(202), isFalse);
      expect(gate.needsHydrate(202), isTrue);

      // 2. Session perspective on dm_bot 202 -> accepts conv 202, blocks 101 & 305.
      gate.setForegroundPerspective(
        visible: true,
        perspective: ChatPerspective.session,
        convId: 202,
      );
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTurnStream,
        seq: 2,
        payload: <String, Object?>{
          'conv_id': 202,
          'bot_id': 8,
          'turn_id': 12,
          'kind': 'delta',
          'delta': 'session_dm_bot_chunk',
        },
      );
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTurnStream,
        seq: 3,
        payload: <String, Object?>{
          'conv_id': 305,
          'bot_id': 9,
          'turn_id': 13,
          'kind': 'delta',
          'delta': 'unrelated_bg_dropped',
        },
      );
      expect(chatNotifier.hasActiveStreamFor(202), isTrue);
      expect(chatNotifier.hasActiveStreamFor(305), isFalse);

      // 3. Bot视角 on anchor bot 7 (from conv 101) -> accepts dm_human 101, dm_bot 202
      //    (even when peer bot 8 speaks!), group 203, and newly spawned conv 299 for bot 7;
      //    keeps dissolved 204 and unrelated bot 9 conv 305 strictly 0-fanout!
      final ({int botId, Set<int> convIds}) botTargets =
          resolveVisibleTargetsForPerspective(
        ws: ws,
        activeConvId: 101,
        perspective: ChatPerspective.bot,
      );
      expect(botTargets.botId, equals(7));
      expect(botTargets.convIds, containsAll(<int>[101, 202, 203]));
      expect(botTargets.convIds.contains(204), isFalse);
      expect(botTargets.convIds.contains(305), isFalse);

      gate.setForegroundPerspective(
        visible: true,
        perspective: ChatPerspective.bot,
        convId: 101,
        botId: botTargets.botId,
        visibleConvIds: botTargets.convIds,
      );
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTurnStream,
        seq: 4,
        payload: <String, Object?>{
          'conv_id': 202,
          'bot_id': 8,
          'turn_id': 14,
          'kind': 'delta',
          'delta': 'bot_view_dm_bot_peer',
        },
      );
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTurnStream,
        seq: 5,
        payload: <String, Object?>{
          'conv_id': 299,
          'bot_id': 7,
          'turn_id': 15,
          'kind': 'delta',
          'delta': 'bot_view_new_dm_bot',
        },
      );
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTurnStream,
        seq: 6,
        payload: <String, Object?>{
          'conv_id': 305,
          'bot_id': 9,
          'turn_id': 16,
          'kind': 'delta',
          'delta': 'still_blocked',
        },
      );
      expect(chatNotifier.hasActiveStreamFor(202), isTrue);
      expect(chatNotifier.hasActiveStreamFor(299), isTrue);
      expect(chatNotifier.hasActiveStreamFor(305), isFalse);

      // 4. Leaving chat (PhoneMasterStage) blocks 100% of streams.
      gate.setChatForegroundVisible(false);
      chatNotifier.clearBackgroundStreamsExcept(0);
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicTurnStream,
        seq: 7,
        payload: <String, Object?>{
          'conv_id': 101,
          'bot_id': 7,
          'turn_id': 17,
          'kind': 'delta',
          'delta': 'blocked_on_master_stage',
        },
      );
      expect(chatNotifier.hasActiveStreamFor(101), isFalse);
    });

    testWidgets('Switching to Bot视角 in ChatPerspectivePopover syncs gate & triggers single-flight 5929 resume',
        (WidgetTester tester) async {
      final _RecordingRpcClient rpc = _RecordingRpcClient();
      final WorkspaceState ws = _buildMultiPerspectiveWorkspace();
      final ChatVisibilityGate gate = ChatVisibilityGate(initialVisibleConvId: 101);
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          primaryConnectorProvider.overrideWithValue(rpc),
          chatVisibilityGateProvider.overrideWithValue(gate),
          workspaceProvider.overrideWith(
            (Ref ref) => WorkspaceNotifier(ws, rpc: rpc),
          ),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: ChatPerspectivePopover(
                activeConvId: 101,
                onSelectConversation: (_) {},
              ),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      // Tap "Bot" segment in perspective switcher.
      await tester.tap(find.text('Bot'));
      await tester.pumpAndSettle();

      expect(gate.perspective, equals(ChatPerspective.bot));
      expect(gate.visibleBotId, equals(7));
      expect(gate.visibleConvIds, containsAll(<int>[101, 202, 203]));
      expect(gate.visibleConvIds.contains(305), isFalse);

      final List<int> resumedConvIds = rpc.calls
          .where((c) => c.method == 'chat.stream.resume')
          .map((c) => (c.params['conv_id'] as num?)?.toInt() ?? 0)
          .toList();
      expect(resumedConvIds, containsAll(<int>[101, 202, 203]));
      expect(resumedConvIds.contains(305), isFalse);
      // Single-flight: each visible conv resumed at most once.
      expect(resumedConvIds.length, equals(resumedConvIds.toSet().length));
    });
  });

  group('[Addendum #3] P2-a tool_calling phase, P2-b pill overflow, BF-653 anchor & PhoneMasterStage isolation', () {
    test('P2-a: tool_step advances connecting/waking out to tool_calling (执行工具中…)', () {
      const TurnStreamSnapshot initial = TurnStreamSnapshot(
        convId: 101,
        botId: 7,
        turnId: 50,
        active: true,
        phase: 'connecting',
        startedAtMs: 1000,
      );
      final TurnStreamSnapshot? afterTool = reduceTurnStreamPush(
        existing: initial,
        payload: <String, Object?>{
          'conv_id': 101,
          'bot_id': 7,
          'turn_id': 50,
          'kind': 'tool_step',
          'tool_id': 't1',
          'name': 'read_file',
          'status': 'done',
        },
        nowMs: 4000,
      );
      expect(afterTool, isNotNull);
      expect(afterTool!.phase, equals('tool_calling'));
      expect(afterTool.phaseLabel, equals('执行工具中…'));

      // Even if a snapshot arrives still labeled connecting/waking with non-empty toolSteps,
      // LivePhaseStatusLine.formatLabel promotes it out of connecting/waking.
      const TurnStreamSnapshot stalePhaseSnap = TurnStreamSnapshot(
        convId: 101,
        botId: 7,
        turnId: 50,
        active: true,
        phase: 'connecting',
        startedAtMs: 1000,
        toolSteps: <TurnToolStep>[
          TurnToolStep(toolId: 't1', name: 'read_file', status: 'done'),
        ],
      );
      final String label = LivePhaseStatusLine.formatLabel(
        snapshot: stalePhaseSnap,
        shownElapsedMs: 3000,
        hasContent: false,
        hasDetails: true,
      );
      expect(label, equals('执行工具中… · 3s'));
      expect(label, isNot(contains('正在连接')));
    });

    testWidgets('P2-b: SystemNoticeCard orange batch pill truncates cleanly on narrow 360px screen with 0 overflow',
        (WidgetTester tester) async {
      const ChatMessage msg = ChatMessage(
        convId: 101,
        convSeq: 1,
        msgId: 501,
        clientMsgId: 'sys_501',
        senderName: 'BotFlow 系统',
        isUser: false,
        isSystem: true,
        content:
            '[批次提审汇总 #7453] 进度 2/2（已达标，等待主控最终验收与归档发布确认，超长状态说明用于窄屏截断回归测试）\n- #26062 [bot=86894] S4 便携端收口 (REVIEW): 完成全量验证',
        createdAtMs: 1700000000000,
      );

      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: Center(
              child: SizedBox(
                width: 360,
                child: SystemNoticeCard(
                  message: msg,
                  timeLabel: '02:18',
                  lookupBotName: (_) => '便携端研发',
                ),
              ),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(tester.takeException(), isNull);
      final Finder badgeFinder = find.byKey(const Key('system_notice_batch_badge'));
      expect(badgeFinder, findsOneWidget);
      final Text pillText = tester.widget<Text>(
        find.descendant(of: badgeFinder, matching: find.byType(Text)),
      );
      expect(pillText.maxLines, equals(1));
      expect(pillText.overflow, equals(TextOverflow.ellipsis));
      final Rect cardRect = tester.getRect(find.byKey(const Key('system_notice_card_sys_501')));
      final Rect badgeRect = tester.getRect(badgeFinder);
      expect(badgeRect.right, lessThanOrEqualTo(cardRect.right));
    });

    test('BF-653: active streaming assistant never renders above dispatched steered=true user bubbles on 2nd consecutive steer',
        () {
      const ChatMessage u1 = ChatMessage(
        convId: 101,
        convSeq: 1,
        msgId: 101,
        clientMsgId: 'u1',
        senderName: '我',
        isUser: true,
        content: '第一句任务',
        createdAtMs: 1000,
        queueState: 'SENT',
      );
      const ChatMessage a1Streaming = ChatMessage(
        convId: 101,
        convSeq: 2,
        msgId: 102,
        clientMsgId: 'srv_101_102',
        senderName: 'Bot',
        isUser: false,
        content: '正在执行中…',
        createdAtMs: 1500,
        turnId: 700,
        queueState: 'SENT',
        msgStatus: 'streaming',
        status: 'streaming',
        isStreaming: true,
      );
      const ChatMessage u2Steer1 = ChatMessage(
        convId: 101,
        convSeq: 3,
        msgId: 103,
        clientMsgId: 'u2',
        senderName: '我',
        isUser: true,
        content: '第一次插队',
        createdAtMs: 2000,
        fedTurnId: 700,
        queueState: 'DISPATCHED',
        steered: true,
      );
      const ChatMessage u3Steer2 = ChatMessage(
        convId: 101,
        convSeq: 4,
        msgId: 104,
        clientMsgId: 'u3',
        senderName: '我',
        isUser: true,
        content: '第二次连续插队',
        createdAtMs: 2500,
        fedTurnId: 700,
        queueState: 'DISPATCHED',
        steered: true,
      );
      const ChatMessage q1Queued = ChatMessage(
        convId: 101,
        convSeq: 5,
        msgId: 105,
        clientMsgId: 'q1',
        senderName: '我',
        isUser: true,
        content: '排队的下一句',
        createdAtMs: 3000,
        queueState: 'QUEUED',
      );

      final List<ChatMessage> ordered = <ChatMessage>[
        q1Queued,
        a1Streaming,
        u3Steer2,
        u1,
        u2Steer1,
      ]..sort(compareOrderedMessages);

      expect(
        ordered.map((ChatMessage m) => m.clientMsgId).toList(),
        equals(<String>['u1', 'u2', 'u3', 'srv_101_102', 'q1']),
      );

      // Verify strict weak ordering antisymmetry across all pairs.
      for (final ChatMessage x in ordered) {
        for (final ChatMessage y in ordered) {
          expect(
            compareOrderedMessages(x, y),
            equals(-compareOrderedMessages(y, x)),
          );
        }
      }

      // Also verify via reduceUpsertOrderedMessage pipeline.
      ChatState st = const ChatState.empty();
      for (final ChatMessage m in <ChatMessage>[u1, a1Streaming, u2Steer1, u3Steer2]) {
        st = reduceUpsertOrderedMessage(st, m);
      }
      expect(
        st.messagesFor(101).map((ChatMessage m) => m.clientMsgId).toList(),
        equals(<String>['u1', 'u2', 'u3', 'srv_101_102']),
      );
    });

    testWidgets('PhoneMasterStage HomeCompactCard isolates animated avatars with RepaintBoundary & 0 Opacity saveLayer',
        (WidgetTester tester) async {
      final WorkspaceState ws = _buildMultiPerspectiveWorkspace();
      final PresenceNotifier presenceNotifier =
          PresenceNotifier(const PresenceState.empty())
            ..syncFromTurnStream(
              botId: 7,
              code: BotPresenceCode.thinking,
              convId: 101,
            )
            ..syncFromTurnStream(
              botId: 8,
              code: BotPresenceCode.streaming,
              convId: 202,
            );
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          workspaceProvider.overrideWith((Ref ref) => WorkspaceNotifier(ws)),
          presenceProvider.overrideWith((Ref ref) => presenceNotifier),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: HomeCompactCard(
                proj: ws.projects.first,
                leadBot: ws.bots[0],
                subBots: <BotItem>[ws.bots[1]],
                onTap: () {},
              ),
            ),
          ),
        ),
      );
      await tester.pump(const Duration(milliseconds: 100));

      expect(
        find.ancestor(
          of: find.byKey(const Key('home_compact_card_7')),
          matching: find.byType(RepaintBoundary),
        ),
        findsWidgets,
      );
      final Finder thinkProp = find.byKey(const Key('plush_prop_think'));
      expect(thinkProp, findsOneWidget);
      expect(
        find.descendant(of: thinkProp, matching: find.byType(Opacity)),
        findsNothing,
      );
      expect(find.byKey(const Key('plush_prop_think_dot_0')), findsOneWidget);
      expect(find.byKey(const Key('plush_prop_think_dot_1')), findsOneWidget);
      expect(find.byKey(const Key('plush_prop_think_dot_2')), findsOneWidget);
    });
  });
}

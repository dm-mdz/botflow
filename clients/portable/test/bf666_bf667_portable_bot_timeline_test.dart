// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/shared/diag/client_diag_ring.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/primary_session_hydrator.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';

import 'support/test_fixtures.dart';

class _NoopRpcClient implements PortableRpcClient {
  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) async =>
      const <String, Object?>{'ok': true, 'items': <Object?>[]};

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

BotItem _makeBot(int id, int projId, String name, {int dmConvId = 0}) => BotItem(
      id: id,
      projId: projId,
      groupId: 1,
      name: name,
      roleTitle: '研发',
      vendorId: 'claude',
      modelId: 'claude-sonnet-4-5',
      permMode: 'default',
      execDeviceId: 'dev-1',
      bindEpoch: 1,
      dmConvId: dmConvId,
    );

ChatMessage _makeMsg({
  required int convId,
  required int convSeq,
  required int createdAtMs,
  int msgId = 0,
  int senderBotId = 0,
  bool isUser = false,
  String senderName = 'Bot',
  String content = 'hello',
  String? clientMsgId,
}) =>
    ChatMessage(
      convId: convId,
      convSeq: convSeq,
      clientMsgId: clientMsgId ?? 'c_${convId}_${convSeq}_$msgId',
      senderName: senderName,
      isUser: isUser,
      content: content,
      createdAtMs: createdAtMs,
      msgId: msgId,
      senderBotId: senderBotId,
    );

void main() {
  group('[BF-666][BF-667] Portable Unified Bot Timeline & Anti-Flicker', () {
    test('PT1: parseConversations + conv.id dedupe keeps cross-project dm_bot once with full members metadata', () {
      const Map<String, Object?> projAResp = <String, Object?>{
        'items': <Object?>[
          <String, Object?>{
            'id': 100781,
            'proj_id': 43430,
            'kind': 'dm_bot',
            'title': '总监 ↔ 道·主控',
            'cross_project': true,
            'last_seq': 42,
            'last_msg_ms': 1766000042000,
            'member_bot_ids': <Object?>[86883, 86889],
            'members': <Object?>[
              <String, Object?>{
                'bot_id': 86883,
                'name': '总监·mac',
                'role_name': '总监',
                'proj_id': 43431,
                'proj_name': 'BotFlow',
                'cross_project': false,
              },
              <String, Object?>{
                'bot_id': 86889,
                'name': '道·主控',
                'role_name': '总控',
                'proj_id': 43430,
                'proj_name': 'Dao',
                'cross_project': true,
              },
            ],
          },
        ],
      };
      // Second project returns the SAME cross-project dm_bot (100781) with sparser fields.
      const Map<String, Object?> projBResp = <String, Object?>{
        'items': <Object?>[
          <String, Object?>{
            'id': 100781,
            'proj_id': 43430,
            'kind': 'dm_bot',
            'title': '总监 ↔ 道·主控',
            'last_seq': 45,
            'last_msg_ms': 1766000045000,
            'member_bot_ids': <Object?>[86883, 86889],
          },
          <String, Object?>{
            'id': 200001,
            'proj_id': 43431,
            'kind': 'dm_human',
            'title': '总监·mac',
            'last_seq': 10,
            'last_msg_ms': 1766000010000,
            'member_bot_ids': <Object?>[86883],
          },
        ],
      };

      final List<ConversationItem> rawAll = <ConversationItem>[
        ...CoreHydrationMapper.parseConversations(43430, projAResp),
        ...CoreHydrationMapper.parseConversations(43431, projBResp),
      ];
      expect(rawAll.length, 3);

      final List<ConversationItem> deduped = dedupeConversationsById(rawAll);
      expect(deduped.length, 2);

      final ConversationItem crossConv =
          deduped.firstWhere((ConversationItem c) => c.id == 100781);
      expect(crossConv.crossProject, isTrue);
      expect(crossConv.lastSeq, 45);
      expect(crossConv.lastMsgMs, 1766000045000);
      expect(crossConv.members.length, 2);
      expect(crossConv.members.last.name, '道·主控');
      expect(crossConv.members.last.projName, 'Dao');

      final BotItem director = _makeBot(86883, 43431, '总监·mac', dmConvId: 200001);
      final WorkspaceState ws = WorkspaceState(
        projects: const <ProjectItem>[
          ProjectItem(id: 43431, name: 'BotFlow', managerBotId: 86883, stages: <ProjectStage>[]),
        ],
        groups: const <BotGroupItem>[],
        bots: <BotItem>[director],
        conversations: deduped,
        selectedProjectId: 43431,
        selectedBotId: 86883,
      );

      // Bot-owned query in projId=43431 MUST include cross-project conv 100781 (projId=43430) exactly once!
      final List<ConversationItem> owned = listBotOwnedConvs(ws, 43431, 86883);
      expect(owned.map((ConversationItem c) => c.id).toList(), <int>[200001, 100781]);
      expect(formatConvDisplayName(crossConv, ws, director), '道·主控 · Dao');
    });

    test('PT2: buildUnifiedBotTimelineFromMap enforces strict weak-order monotonic prefix & id>0 ahead of id<=0', () {
      // Conv 10 has BF-653 mid-turn steer re-anchoring where index 1 has slightly earlier raw timestamp (1990) than index 0 (2000).
      // Conv 20 has higher convSeq (999) but earlier timestamp (1500) -> MUST sort by time, NEVER cross-conv convSeq.
      // Conv 10 also has same-ms collision at ts=3000: persisted msgId=100 vs synthetic msgId=0.
      final Map<int, List<ChatMessage>> convMap = <int, List<ChatMessage>>{
        10: <ChatMessage>[
          _makeMsg(convId: 10, convSeq: 1, createdAtMs: 2000, msgId: 50, content: 'c10_first'),
          _makeMsg(convId: 10, convSeq: 2, createdAtMs: 1990, msgId: 51, content: 'c10_reanchored_stays_after_first'),
          _makeMsg(convId: 10, convSeq: 3, createdAtMs: 3000, msgId: 0, content: 'c10_synth_placeholder'),
          _makeMsg(convId: 10, convSeq: 4, createdAtMs: 3000, msgId: 100, content: 'c10_persisted_same_ms'),
        ],
        20: <ChatMessage>[
          _makeMsg(convId: 20, convSeq: 999, createdAtMs: 1500, msgId: 80, content: 'c20_earliest_high_seq'),
          _makeMsg(convId: 20, convSeq: 1000, createdAtMs: 2500, msgId: 81, content: 'c20_middle'),
        ],
      };

      final List<ChatMessage> merged = buildUnifiedBotTimelineFromMap(convMap);
      expect(
        merged.map((ChatMessage m) => m.content).toList(),
        <String>[
          'c20_earliest_high_seq', // ts=1500 (even though convSeq=999!)
          'c10_first', // anchorMs=2000, id=50
          'c10_reanchored_stays_after_first', // anchorMs=max(2000,1990)=2000, id=51 > 50 (intra-conv order preserved!)
          'c20_middle', // ts=2500
          'c10_persisted_same_ms', // ts=3000, id>0 bucket=0 strictly before id=0!
          'c10_synth_placeholder', // ts=3000, id<=0 bucket=1
        ],
      );
    });

    test('PT3: BotPerspectiveHydrator skips empty convs, caps 5911 concurrency <=4, caps 5929 <=3 & respects 15s TTL', () async {
      DateTime fakeNow = DateTime.fromMillisecondsSinceEpoch(1766000000000);
      final ClientDiagRing ring = ClientDiagRing();
      final BotPerspectiveHydrator hydrator = BotPerspectiveHydrator(
        clock: () => fakeNow,
        diagRing: ring,
      );

      final BotItem anchor = _makeBot(86883, 1, '总监·mac', dmConvId: 1001);
      final List<ConversationItem> convs = <ConversationItem>[
        // 1 primary dm_human (non-empty)
        const ConversationItem(
          id: 1001, projId: 1, title: '总监·mac', isGroup: false, kind: 'dm_human',
          memberBotIds: <int>[86883], lastSeq: 20, lastMsgMs: 1766000099000,
        ),
        // 11 non-empty dm_bot convs
        for (int i = 2; i <= 12; i++)
          ConversationItem(
            id: 1000 + i, projId: 1, title: 'Peer $i', isGroup: false, kind: 'dm_bot',
            memberBotIds: <int>[86883, 9000 + i], lastSeq: i, lastMsgMs: 1766000000000 + i * 1000,
          ),
        // 4 provably empty convs (lastSeq == 0) -> MUST NOT trigger 5911!
        for (int i = 13; i <= 16; i++)
          ConversationItem(
            id: 1000 + i, projId: 1, title: 'Empty $i', isGroup: false, kind: 'dm_bot',
            memberBotIds: <int>[86883, 9000 + i], lastSeq: 0, lastMsgMs: 0,
          ),
      ];

      final WorkspaceState ws = WorkspaceState(
        projects: const <ProjectItem>[
          ProjectItem(id: 1, name: 'BotFlow', managerBotId: 86883, stages: <ProjectStage>[]),
        ],
        groups: const <BotGroupItem>[],
        bots: <BotItem>[anchor],
        conversations: convs,
        selectedProjectId: 1,
        selectedBotId: 86883,
        perspective: ChatPerspective.bot,
      );
      final ChatVisibilityGate gate = ChatVisibilityGate();
      // Mark 6 convs as needing hydrate -> 5929 MUST STILL be hard-capped <= 3!
      for (int i = 2; i <= 7; i++) {
        gate.markNeedsHydrate(1000 + i);
      }
      const PresenceState presence = PresenceState(
        entries: <int, BotPresenceEntry>{
          86883: BotPresenceEntry(
            botId: 86883,
            status: BotPresenceStatus.streaming,
            presenceSeq: 1,
            execDeviceId: 'dev-1',
            activeConvId: 1005,
          ),
        },
      );

      int inFlight = 0;
      int maxInFlight = 0;
      final List<int> loadedConvIds = <int>[];
      final List<int> resumedConvIds = <int>[];

      await hydrator.hydrateAndResume(
        ws: ws,
        perspective: ChatPerspective.bot,
        activeConvId: 1001,
        anchorBotId: 86883,
        visibleConvIds: <int>{for (final ConversationItem c in convs) c.id},
        gate: gate,
        currentChatState: const ChatState.empty(),
        presenceState: presence,
        loadHistory: ({
          required int convId,
          required int limit,
          required String botDisplayName,
        }) async {
          inFlight += 1;
          if (inFlight > maxInFlight) maxInFlight = inFlight;
          loadedConvIds.add(convId);
          await Future<void>.delayed(const Duration(milliseconds: 10));
          inFlight -= 1;
          return true;
        },
        resumeStream: ({required int convId}) async {
          resumedConvIds.add(convId);
          return const <ResumedStreamRecord>[];
        },
      );

      // 1) Empty convs (1013..1016) skipped (0 calls to 5911)
      expect(loadedConvIds.length, 12);
      for (int emptyId = 1013; emptyId <= 1016; emptyId++) {
        expect(loadedConvIds.contains(emptyId), isFalse);
      }
      // 2) Active convs prioritized (1001 first, then highest lastMsgMs 1012)
      expect(loadedConvIds.first, 1001);
      // 3) Concurrency peak strictly <= 4
      expect(maxInFlight, lessThanOrEqualTo(kBotPerspectiveMaxHistoryConcurrency));
      expect(maxInFlight, greaterThan(1));
      // 4) 5929 strictly capped <= 3 (includes activeConvId 1001 & presenceActiveConvId 1005)
      expect(resumedConvIds.length, lessThanOrEqualTo(kBotPerspectiveMaxResumeConvs));
      expect(resumedConvIds, containsAll(<int>[1001, 1005]));

      // 5) 15s TTL dedup: immediate re-entry within 5s performs 0 redundant 5911 calls
      loadedConvIds.clear();
      fakeNow = fakeNow.add(const Duration(seconds: 5));
      await hydrator.hydrateAndResume(
        ws: ws,
        perspective: ChatPerspective.bot,
        activeConvId: 1001,
        anchorBotId: 86883,
        visibleConvIds: <int>{for (final ConversationItem c in convs) c.id},
        gate: gate,
        currentChatState: const ChatState.empty(),
        presenceState: presence,
        loadHistory: ({
          required int convId,
          required int limit,
          required String botDisplayName,
        }) async {
          loadedConvIds.add(convId);
          return true;
        },
        resumeStream: ({required int convId}) async => const <ResumedStreamRecord>[],
      );
      expect(loadedConvIds, isEmpty);

      // 6) BF-658 DFX anchor recorded with allowlisted keys only
      final List<ClientDiagEntry> entries = ring.entriesSnapshot();
      expect(entries.any((ClientDiagEntry e) => e.ev == 'BOT_PERSP_HYDRATE'), isTrue);
    });

    testWidgets(
      'PT4: right/left alignment (incl. P2-1 missing senderBotId guard), cross-project badges & zero rebuild on unrelated conv push',
      (WidgetTester tester) async {
        final BotItem director = _makeBot(86883, 43431, '总监·mac', dmConvId: 2001);
        const ConversationItem dmHuman = ConversationItem(
          id: 2001, projId: 43431, title: '总监·mac', isGroup: false, kind: 'dm_human',
          memberBotIds: <int>[86883], lastSeq: 5, lastMsgMs: 1766000005000,
        );
        const ConversationItem crossDmBot = ConversationItem(
          id: 2002, projId: 43430, title: '总监 ↔ 道·主控', isGroup: false, kind: 'dm_bot',
          crossProject: true, lastSeq: 5, lastMsgMs: 1766000006000,
          memberBotIds: <int>[86883, 86889],
          members: <ConvMemberInfo>[
            ConvMemberInfo(botId: 86883, name: '总监·mac', projId: 43431, projName: 'BotFlow'),
            ConvMemberInfo(botId: 86889, name: '道·主控', projId: 43430, projName: 'Dao', crossProject: true),
          ],
        );
        const ConversationItem unrelatedConv = ConversationItem(
          id: 9999, projId: 43431, title: '无关会话', isGroup: false, kind: 'dm_human',
          memberBotIds: <int>[77777], lastSeq: 1, lastMsgMs: 1766000001000,
        );

        final WorkspaceState ws = WorkspaceState(
          projects: const <ProjectItem>[
            ProjectItem(id: 43431, name: 'BotFlow', managerBotId: 86883, stages: <ProjectStage>[]),
          ],
          groups: const <BotGroupItem>[],
          bots: <BotItem>[director],
          conversations: const <ConversationItem>[dmHuman, crossDmBot, unrelatedConv],
          selectedProjectId: 43431,
          selectedBotId: 86883,
          selectedConvId: 2001,
          perspective: ChatPerspective.bot,
        );

        // P2-1 alignment boundary check:
        // - Missing senderBotId in dm_human -> right-aligns (anchorBot own reply).
        // - Missing senderBotId in dm_bot -> MUST NOT right-align!
        expect(
          shouldAlignMessageRight(
            _makeMsg(convId: 2001, convSeq: 1, createdAtMs: 1000, senderBotId: 0),
            perspective: ChatPerspective.bot,
            anchorBotId: 86883,
            conv: dmHuman,
          ),
          isTrue,
        );
        expect(
          shouldAlignMessageRight(
            _makeMsg(convId: 2002, convSeq: 1, createdAtMs: 1000, senderBotId: 0),
            perspective: ChatPerspective.bot,
            anchorBotId: 86883,
            conv: crossDmBot,
          ),
          isFalse,
        );

        // Cross-project directional labels (`回复 给 道·主控 · Dao` / `来自 道·主控 · Dao`).
        expect(
          formatPerspectiveBadgeLabel(
            conv: crossDmBot, ws: ws, anchorBot: director, alignRight: true,
          ),
          '回复 给 道·主控 · Dao',
        );
        expect(
          formatPerspectiveBadgeLabel(
            conv: crossDmBot, ws: ws, anchorBot: director, alignRight: false,
          ),
          '来自 道·主控 · Dao',
        );

        // Narrow-granularity BotPerspectiveChatSlice selector test:
        final _NoopRpcClient rpc = _NoopRpcClient();
        final ChatNotifier chatNotifier = ChatNotifier(
          const ChatState.empty().copyWith(
            activeConvId: 2001,
            messagesByConv: <int, List<ChatMessage>>{
              2001: <ChatMessage>[
                _makeMsg(
                  convId: 2001, convSeq: 1, createdAtMs: 1000, msgId: 1,
                  isUser: true, senderName: '老板', content: '查进度',
                ),
              ],
              2002: <ChatMessage>[
                _makeMsg(
                  convId: 2002, convSeq: 1, createdAtMs: 2000, msgId: 2,
                  senderBotId: 86889, senderName: 'Bot', content: '跨项目同步完成',
                ),
                _makeMsg(
                  convId: 2002, convSeq: 2, createdAtMs: 3000, msgId: 3,
                  senderBotId: 86883, senderName: '总监·mac', content: '收到并入主线',
                ),
              ],
            },
          ),
          rpc: rpc,
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              workspaceProvider.overrideWith((_) => WorkspaceNotifier(ws, rpc: rpc)),
              chatProvider.overrideWith((_) => chatNotifier),
            ],
          ),
        );
        addTearDown(container.dispose);

        int sliceRebuilds = 0;
        final List<int> ownedIds = resolveBotPerspectiveConvIds(
          ws,
          activeConvId: 2001,
          anchorBot: director,
        );
        expect(ownedIds, containsAll(<int>[2001, 2002]));
        expect(ownedIds.contains(9999), isFalse);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: Consumer(
                  builder: (BuildContext context, WidgetRef ref, _) {
                    ref.watch(
                      chatProvider.select(
                        (ChatState s) => BotPerspectiveChatSlice.capture(s, ownedIds),
                      ),
                    );
                    sliceRebuilds += 1;
                    return const ChatMessageList(convId: 2001, v21MobileStyle: true);
                  },
                ),
              ),
            ),
          ),
        );
        await tester.pump(const Duration(milliseconds: 100));

        // Verify cross-project labels & sender fallback rendered in unified timeline.
        expect(find.text('来自 道·主控 · Dao'), findsOneWidget);
        expect(find.text('回复 给 道·主控 · Dao'), findsOneWidget);
        expect(find.text('道·主控'), findsOneWidget);

        final int buildsBeforeUnrelated = sliceRebuilds;
        // Push 3 messages into UNRELATED conv 9999 -> MUST trigger 0 slice rebuilds!
        for (int i = 1; i <= 3; i++) {
          chatNotifier.applyMessagePush(<String, Object?>{
            'id': 9000 + i,
            'conv_id': 9999,
            'conv_seq': i,
            'sender_type': 'bot',
            'sender_bot_id': 77777,
            'sender_name': '路人甲',
            'body_text': 'unrelated $i',
            'created_at_ms': 5000 + i,
          });
        }
        await tester.pump(const Duration(milliseconds: 50));
        expect(sliceRebuilds, equals(buildsBeforeUnrelated));

        // Tapping `来自 道·主控 · Dao` switches cleanly to ChatPerspective.session for conv 2002!
        await tester.tap(find.text('来自 道·主控 · Dao'));
        await tester.pump(const Duration(milliseconds: 100));
        expect(container.read(workspaceProvider).perspective, ChatPerspective.session);
        expect(container.read(workspaceProvider).selectedConvId, 2002);
      },
    );

    testWidgets(
      'PT5 (P1-BF666-PORT-1): PhoneShell Bot视角 tapping cross-bot source capsule syncs phoneFullScreenConvIdProvider & renders target dm_bot body',
      (WidgetTester tester) async {
        final List<int> historyRequestedConvs = <int>[];
        final _ScriptedHistoryRpc rpc = _ScriptedHistoryRpc(
          onHistory: (int convId) {
            historyRequestedConvs.add(convId);
            if (convId == 106454) {
              return <String, Object?>{
                'ok': true,
                'items': <Map<String, Object?>>[
                  <String, Object?>{
                    'id': 501,
                    'conv_id': 106454,
                    'conv_seq': 1,
                    'sender_type': 'bot',
                    'sender_bot_id': 88276,
                    'sender_name': '独立测试负责人',
                    'body_text': '实机回归已完成请查收',
                    'created_at_ms': 2000,
                  },
                ],
              };
            }
            return const <String, Object?>{'ok': true, 'items': <Object?>[]};
          },
        );

        final BotItem mobileQa = _makeBot(90995, 1, '移动真机测试', dmConvId: 100001);
        final BotItem qaLead = _makeBot(88276, 1, '独立测试负责人');
        const ConversationItem emptyHumanConv = ConversationItem(
          id: 100001,
          projId: 1,
          title: '移动真机测试',
          isGroup: false,
          kind: 'dm_human',
          memberBotIds: <int>[90995],
          lastSeq: 0,
        );
        const ConversationItem peerBotConv = ConversationItem(
          id: 106454,
          projId: 1,
          title: '移动真机测试 ↔ 独立测试负责人',
          isGroup: false,
          kind: 'dm_bot',
          memberBotIds: <int>[90995, 88276],
          lastSeq: 1,
          lastMsgMs: 2000,
        );
        final WorkspaceState ws = WorkspaceState(
          projects: const <ProjectItem>[
            ProjectItem(id: 1, name: 'BotFlow', managerBotId: 88276, stages: <ProjectStage>[]),
          ],
          groups: const <BotGroupItem>[],
          bots: <BotItem>[mobileQa, qaLead],
          conversations: const <ConversationItem>[emptyHumanConv, peerBotConv],
          selectedProjectId: 1,
          selectedBotId: 90995,
          selectedConvId: 100001,
          perspective: ChatPerspective.bot,
        );

        final ChatNotifier chatNotifier = ChatNotifier(
          const ChatState.empty().copyWith(
            activeConvId: 100001,
            messagesByConv: <int, List<ChatMessage>>{
              100001: const <ChatMessage>[],
              106454: <ChatMessage>[
                _makeMsg(
                  convId: 106454,
                  convSeq: 1,
                  createdAtMs: 2000,
                  msgId: 501,
                  senderBotId: 88276,
                  senderName: '独立测试负责人',
                  content: '实机回归已完成请查收',
                ),
              ],
            },
          ),
          rpc: rpc,
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              workspaceProvider.overrideWith((_) => WorkspaceNotifier(ws, rpc: rpc)),
              chatProvider.overrideWith((_) => chatNotifier),
              phoneFullScreenConvIdProvider.overrideWith((_) => 100001),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(
              home: PhoneShell(),
            ),
          ),
        );
        await tester.pump(const Duration(milliseconds: 100));

        // In Bot perspective on empty dm_human conv 100001, PhoneFullscreenChatView renders dm_bot capsule & message.
        expect(find.byKey(const Key('phone_fullscreen_chat')), findsOneWidget);
        expect(find.text('来自 独立测试负责人'), findsOneWidget);
        expect(find.text('实机回归已完成请查收'), findsOneWidget);

        // Tap source capsule -> MUST sync phoneFullScreenConvIdProvider to 106454, switch to Session,
        // request history, and render target dm_bot body (NEVER blank greeting!).
        await tester.tap(find.text('来自 独立测试负责人'));
        await tester.pumpAndSettle();

        expect(container.read(phoneFullScreenConvIdProvider), equals(106454));
        expect(container.read(workspaceProvider).perspective, equals(ChatPerspective.session));
        expect(container.read(workspaceProvider).selectedConvId, equals(106454));
        expect(historyRequestedConvs, contains(106454));
        expect(find.text('实机回归已完成请查收'), findsOneWidget);
        expect(find.text('和 移动真机测试 开始对话'), findsNothing);
      },
    );
  });
}

class _ScriptedHistoryRpc implements PortableRpcClient {
  _ScriptedHistoryRpc({required this.onHistory});

  final Map<String, Object?> Function(int convId) onHistory;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) async {
    if (method == 'chat.msg.history') {
      final int cid = (params['conv_id'] as num?)?.toInt() ?? 0;
      return onHistory(cid);
    }
    return const <String, Object?>{'ok': true, 'items': <Object?>[]};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

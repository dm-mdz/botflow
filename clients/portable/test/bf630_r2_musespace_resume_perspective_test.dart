// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/main.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/primary_session_sync.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/chat_popovers_and_sheets.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';

class _SpyRpcClient implements PortableRpcClient {
  final List<({String method, Map<String, Object?> params})> calls =
      <({String method, Map<String, Object?> params})>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) async {
    calls.add((method: method, params: Map<String, Object?>.from(params)));
    return switch (method) {
      'chat.stream.resume' => <String, Object?>{'ok': true, 'streams': <Object?>[]},
      'chat.msg.history' => <String, Object?>{'ok': true, 'items': <Object?>[]},
      'chat.proj.list' => <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{'id': 1, 'name': 'BotFlow', 'manager_bot_id': 7},
          ],
        },
      'chat.bot.list' => <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{
              'id': 7,
              'proj_id': 1,
              'name': '便携研发',
              'vendor': 'gemini',
              'model': 'gemini-pro',
              'is_manager': true,
            },
            <String, Object?>{
              'id': 8,
              'proj_id': 1,
              'name': '前端架构师',
              'vendor': 'codex',
              'model': 'gpt-5',
            },
          ],
        },
      'chat.conv.list' => <String, Object?>{
          'ok': true,
          'items': <Object?>[
            <String, Object?>{
              'id': 101,
              'proj_id': 1,
              'title': '便携研发',
              'kind': 'dm_human',
              'member_bot_ids': <int>[7],
            },
            <String, Object?>{
              'id': 202,
              'proj_id': 1,
              'title': '便携研发 ↔ 前端架构师',
              'kind': 'dm_bot',
              'member_bot_ids': <int>[7, 8],
            },
            <String, Object?>{
              'id': 203,
              'proj_id': 1,
              'title': '前端架构群',
              'kind': 'named_group',
              'member_bot_ids': <int>[7, 8],
            },
            <String, Object?>{
              'id': 305,
              'proj_id': 1,
              'title': '无关会话',
              'kind': 'dm_human',
              'member_bot_ids': <int>[8],
            },
          ],
        },
      _ => <String, Object?>{'ok': true, 'items': <Object?>[]},
    };
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

WorkspaceState _mkWorkspace({
  ChatPerspective perspective = ChatPerspective.dialog,
  int selectedConvId = 101,
}) {
  const ProjectItem proj = ProjectItem(
    id: 1,
    name: 'BotFlow',
    managerBotId: 7,
    stages: <ProjectStage>[],
  );
  const BotItem bot7 = BotItem(
    id: 7,
    projId: 1,
    groupId: 0,
    name: '便携研发',
    roleTitle: '便携研发',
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
    isManager: false,
    accentColorValue: 0xFF10B981,
  );
  return WorkspaceState(
    projects: const <ProjectItem>[proj],
    groups: const <BotGroupItem>[],
    bots: const <BotItem>[bot7, bot8],
    conversations: const <ConversationItem>[
      ConversationItem(
        id: 101,
        projId: 1,
        title: '便携研发',
        isGroup: false,
        memberBotIds: <int>[7],
      ),
      ConversationItem(
        id: 202,
        projId: 1,
        title: '便携研发 ↔ 前端架构师',
        isGroup: false,
        memberBotIds: <int>[7, 8],
      ),
      ConversationItem(
        id: 203,
        projId: 1,
        title: '前端架构群',
        isGroup: true,
        memberBotIds: <int>[7, 8],
      ),
      ConversationItem(
        id: 305,
        projId: 1,
        title: '前端架构师',
        isGroup: false,
        memberBotIds: <int>[8],
      ),
    ],
    selectedProjectId: 1,
    selectedBotId: 7,
    selectedConvId: selectedConvId,
    perspective: perspective,
  );
}

void main() {
  group('[R2 P1-1] MuseSpace pause/resume & scoped 5929/needsHydrate', () {
    testWidgets(
      'Entering PhoneMuseSpaceScreen pauses ChatVisibilityGate & clears live streams; exiting triggers scoped 5929 + loadHistory',
      (WidgetTester tester) async {
        final _SpyRpcClient rpc = _SpyRpcClient();
        final ChatVisibilityGate gate =
            ChatVisibilityGate(initialVisibleConvId: 101);
        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            chatVisibilityGateProvider.overrideWithValue(gate),
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(_mkWorkspace(), rpc: rpc),
            ),
          ],
        );
        addTearDown(container.dispose);

        container.read(phoneFullScreenConvIdProvider.notifier).state = 101;
        container.read(chatProvider.notifier).selectConversation(101);
        container.read(chatProvider.notifier).applyTurnStreamPush(
          <String, Object?>{
            'conv_id': 101,
            'bot_id': 7,
            'turn_id': 11,
            'kind': 'delta',
            'text': 'before-space',
          },
        );
        expect(container.read(chatProvider.notifier).hasActiveStreamFor(101), isTrue);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(home: PhoneShell()),
          ),
        );
        await tester.pump(const Duration(milliseconds: 120));
        rpc.calls.clear();

        // Enter Muse Space from fullscreen chat.
        await tester.tap(find.byKey(const Key('chat_center_bot_avatar')));
        await tester.pump(const Duration(milliseconds: 120));
        // BF-743: allow 300ms top-down slide animation to settle before tapping close button.
        await tester.pump(const Duration(milliseconds: 350));

        expect(find.byKey(const ValueKey<String>('phone_space_7')), findsOneWidget);
        expect(container.read(phoneFullScreenConvIdProvider), equals(101));
        expect(gate.botSpaceOpen, isTrue);
        expect(gate.isChatForegroundVisible, isFalse);
        expect(gate.visibleConvIds, isEmpty);
        expect(gate.isForegroundChatConv(101, botId: 7), isFalse);
        // BF-744 Track S: active fullScreenConvId stream is preserved across BotSpace overlay
        // so elapsed timer never resets on return, while background convs remain evicted.
        expect(container.read(chatProvider.notifier).hasActiveStreamFor(101), isTrue);

        // Mark needsHydrate while hidden behind Muse Space.
        gate.markNeedsHydrate(101);
        rpc.calls.clear();

        // Exit Muse Space back to fullscreen chat -> resumes 5929 + loadHistory.
        await tester.tap(find.byKey(const Key('muse_space_back_btn')));
        await tester.pump(const Duration(milliseconds: 120));

        expect(gate.botSpaceOpen, isFalse);
        expect(gate.isChatForegroundVisible, isTrue);
        expect(gate.visibleConvIds, contains(101));
        expect(
          rpc.calls.any(
            (c) => c.method == 'chat.stream.resume' && c.params['conv_id'] == 101,
          ),
          isTrue,
        );
        expect(
          rpc.calls.any(
            (c) => c.method == 'chat.msg.history' && c.params['conv_id'] == 101,
          ),
          isTrue,
        );
      },
    );

    test(
      'syncAllStoresFromCore skips 5929 and clears background streams when gate.visibleConvIds is empty',
      () async {
        final _SpyRpcClient rpc = _SpyRpcClient();
        final ChatVisibilityGate gate = ChatVisibilityGate(); // hidden (Master stage)
        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            chatVisibilityGateProvider.overrideWithValue(gate),
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(_mkWorkspace(), rpc: rpc),
            ),
          ],
        );
        addTearDown(container.dispose);

        // Seed stale background stream before sync.
        container.read(chatProvider.notifier).applyTurnStreamPush(
          <String, Object?>{
            'conv_id': 202,
            'bot_id': 7,
            'turn_id': 22,
            'kind': 'delta',
            'text': 'stale-bg',
          },
        );
        expect(container.read(chatProvider.notifier).hasActiveStreamFor(202), isTrue);

        final Provider<Future<void>> syncRunner = Provider<Future<void>>(
          (Ref ref) => syncAllStoresFromCore(ref),
        );
        await container.read(syncRunner);

        expect(
          rpc.calls.where((c) => c.method == 'chat.stream.resume'),
          isEmpty,
        );
        expect(container.read(chatProvider).streamsByConv, isEmpty);
        expect(container.read(streamTimelineProvider).liveByConv, isEmpty);
      },
    );

    testWidgets(
      'OS foreground resume in ChatPerspective.bot hydrates dm_bot/group needsHydrate convs and scopes 5929 strictly to visibleConvIds (0 unscoped {})',
      (WidgetTester tester) async {
        final _SpyRpcClient rpc = _SpyRpcClient();
        final WorkspaceState wsBot =
            _mkWorkspace(perspective: ChatPerspective.bot, selectedConvId: 101);
        final ChatVisibilityGate gate = ChatVisibilityGate(
          initialVisibleConvId: 101,
          initialPerspective: ChatPerspective.bot,
          initialVisibleBotId: 7,
          initialVisibleConvIds: const <int>[101, 202, 203],
        );
        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            chatVisibilityGateProvider.overrideWithValue(gate),
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(wsBot, rpc: rpc),
            ),
            accountProvider.overrideWith(
              (Ref ref) => AccountNotifier(
                const AccountState.empty().copyWith(
                  accountName: 'qa',
                  enrolled: true,
                  primaryHost: '127.0.0.1',
                  primaryPort: 19000,
                ),
                rpc: rpc,
              ),
            ),
          ],
        );
        addTearDown(container.dispose);
        container.read(phoneFullScreenConvIdProvider.notifier).state = 101;
        container.read(chatProvider.notifier).selectConversation(101);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const BotFlowPortableApp(),
          ),
        );
        await tester.pumpAndSettle();

        // Legal OS lifecycle transition: resumed -> inactive -> hidden -> paused.
        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.inactive);
        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.hidden);
        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.paused);
        await tester.pump();
        gate.markNeedsHydrate(202);
        rpc.calls.clear();

        // Legal OS lifecycle transition: paused -> hidden -> inactive -> resumed.
        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.hidden);
        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.inactive);
        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.resumed);
        await tester.pump(const Duration(milliseconds: 150));

        final Set<int?> historyConvIds = rpc.calls
            .where((c) => c.method == 'chat.msg.history')
            .map((c) => (c.params['conv_id'] as num?)?.toInt())
            .toSet();
        expect(historyConvIds, containsAll(<int>[101, 202]));
        expect(historyConvIds.contains(305), isFalse);

        final List<Map<String, Object?>> resumeParams = rpc.calls
            .where((c) => c.method == 'chat.stream.resume')
            .map((c) => c.params)
            .toList();
        expect(resumeParams, isNotEmpty);
        // Zero unscoped `{}` calls!
        expect(resumeParams.every((p) => p.containsKey('conv_id')), isTrue);
        final Set<int?> resumedIds =
            resumeParams.map((p) => (p['conv_id'] as num?)?.toInt()).toSet();
        expect(resumedIds, containsAll(<int>[101, 202, 203]));
        expect(resumedIds.contains(305), isFalse);
      },
    );

    testWidgets(
      'OS foreground resume while MuseSpace is open fires 0 calls to 5929 and 0 loadHistory fanouts',
      (WidgetTester tester) async {
        final _SpyRpcClient rpc = _SpyRpcClient();
        final ChatVisibilityGate gate =
            ChatVisibilityGate(initialVisibleConvId: 101)..setBotSpaceOpen(true);
        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            chatVisibilityGateProvider.overrideWithValue(gate),
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(_mkWorkspace(), rpc: rpc),
            ),
            accountProvider.overrideWith(
              (Ref ref) => AccountNotifier(
                const AccountState.empty().copyWith(
                  accountName: 'qa',
                  enrolled: true,
                  primaryHost: '127.0.0.1',
                  primaryPort: 19000,
                ),
                rpc: rpc,
              ),
            ),
          ],
        );
        addTearDown(container.dispose);
        container.read(phoneFullScreenConvIdProvider.notifier).state = 101;
        container.read(chatProvider.notifier).selectConversation(101);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const BotFlowPortableApp(),
          ),
        );
        await tester.pump(const Duration(milliseconds: 120));
        rpc.calls.clear();

        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.inactive);
        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.hidden);
        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.paused);
        await tester.pump();
        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.hidden);
        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.inactive);
        tester.binding.handleAppLifecycleStateChanged(AppLifecycleState.resumed);
        await tester.pump(const Duration(milliseconds: 150));

        expect(gate.botSpaceOpen, isTrue);
        expect(gate.isChatForegroundVisible, isFalse);
        expect(
          rpc.calls.where((c) => c.method == 'chat.stream.resume'),
          isEmpty,
        );
        expect(
          rpc.calls.where((c) => c.method == 'chat.msg.history'),
          isEmpty,
        );
      },
    );
  });

  group('[R2 P1-2] Session/Dialog perspective conv resolution & direct.active priority', () {
    testWidgets(
      'Tapping Session resolves active dm_bot/group via presence/stream/fallback and tapping Dialog restores dm_human',
      (WidgetTester tester) async {
        final _SpyRpcClient rpc = _SpyRpcClient();
        final ChatVisibilityGate gate =
            ChatVisibilityGate(initialVisibleConvId: 101);
        final WorkspaceNotifier wsNotifier =
            WorkspaceNotifier(_mkWorkspace(), rpc: rpc);
        final PresenceNotifier presenceNotifier =
            PresenceNotifier(const PresenceState.empty());
        presenceNotifier.syncFromTurnStream(
          botId: 7,
          code: BotPresenceCode.streaming,
          convId: 203,
          turnId: 90,
        );

        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            chatVisibilityGateProvider.overrideWithValue(gate),
            workspaceProvider.overrideWith((Ref ref) => wsNotifier),
            presenceProvider.overrideWith((Ref ref) => presenceNotifier),
          ],
        );
        addTearDown(container.dispose);

        final List<int> selectedIds = <int>[];
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: ChatPerspectivePopover(
                  activeConvId: 101,
                  onSelectConversation: (ConversationItem next) {
                    selectedIds.add(next.id);
                    wsNotifier.selectConversation(next.id);
                  },
                ),
              ),
            ),
          ),
        );
        await tester.pump(const Duration(milliseconds: 120));

        // Tap Session -> resolves presence activeConvId (203), updates gate & resumes 203.
        await tester.tap(find.text('Session'));
        await tester.pump(const Duration(milliseconds: 120));

        expect(selectedIds, equals(<int>[203]));
        expect(gate.perspective, equals(ChatPerspective.session));
        expect(gate.visibleConvIds, equals(<int>{203}));
        expect(
          rpc.calls.any(
            (c) => c.method == 'chat.stream.resume' && c.params['conv_id'] == 203,
          ),
          isTrue,
        );

        // Tap 会话 (Dialog) -> restores anchorBot's dm_human (101).
        await tester.tap(find.text('会话'));
        await tester.pump(const Duration(milliseconds: 120));

        expect(selectedIds, equals(<int>[203, 101]));
        expect(gate.perspective, equals(ChatPerspective.dialog));
        expect(gate.visibleConvIds, equals(<int>{101}));
      },
    );

    test(
      'resolveConversationForPerspectiveSwitch falls back to active stream then first non-dissolved dm_bot/group',
      () {
        final WorkspaceState ws = _mkWorkspace();
        final BotItem bot7 = ws.botById(7)!;
        final List<ConversationItem> owned = listBotOwnedConvs(ws, 1, 7);

        // Active stream on 202 when presenceActiveConvId is null.
        final ChatState chatWithActive202 = const ChatState.empty().copyWith(
          streamsByConv: const <int, TurnStreamSnapshot>{
            202: TurnStreamSnapshot(
              convId: 202,
              botId: 7,
              turnId: 5,
              active: true,
              phase: 'streaming',
              startedAtMs: 100,
            ),
          },
          activeConvId: 101,
        );
        final ConversationItem? byStream =
            resolveConversationForPerspectiveSwitch(
          next: ChatPerspective.session,
          ws: ws,
          activeConvId: 101,
          anchorBot: bot7,
          ownedConvs: owned,
          presenceActiveConvId: null,
          chatState: chatWithActive202,
        );
        expect(byStream?.id, equals(202));

        // Idle fallback -> first non-dissolved dm_bot/group (202).
        final ConversationItem? byFallback =
            resolveConversationForPerspectiveSwitch(
          next: ChatPerspective.session,
          ws: ws,
          activeConvId: 101,
          anchorBot: bot7,
          ownedConvs: owned,
          presenceActiveConvId: null,
          chatState: const ChatState.empty(),
        );
        expect(byFallback?.id, equals(202));
      },
    );

    testWidgets(
      'Bot视角 does not let terminal dm_human snapshot shadow active dm_bot LiveTurnStreamBubble',
      (WidgetTester tester) async {
        final WorkspaceState ws =
            _mkWorkspace(perspective: ChatPerspective.bot, selectedConvId: 101);
        final BotItem bot7 = ws.botById(7)!;
        const TurnStreamSnapshot terminalDirect = TurnStreamSnapshot(
          convId: 101,
          botId: 7,
          turnId: 10,
          active: false,
          phase: 'cancelled',
          content: 'old-cancelled-direct',
          startedAtMs: 1000,
        );
        const TurnStreamSnapshot activeDmBot = TurnStreamSnapshot(
          convId: 202,
          botId: 7,
          turnId: 11,
          active: true,
          phase: 'streaming',
          content: 'live-dm-bot-stream-body',
          startedAtMs: 2000,
        );
        final ChatState stateWithBoth = const ChatState.empty().copyWith(
          streamsByConv: const <int, TurnStreamSnapshot>{
            101: terminalDirect,
            202: activeDmBot,
          },
          activeConvId: 101,
        );

        // Pure helper prioritizes active dm_bot over terminal direct.
        final TurnStreamSnapshot? resolved =
            resolveEffectiveLiveStreamForPerspective(
          chatState: stateWithBoth,
          ws: ws,
          activeConvId: 101,
          perspective: ChatPerspective.bot,
          anchorBot: bot7,
        );
        expect(resolved?.convId, equals(202));
        expect(resolved?.active, isTrue);

        // When no owned stream is active, falls back to terminal direct.
        final ChatState terminalOnly = const ChatState.empty().copyWith(
          streamsByConv: const <int, TurnStreamSnapshot>{101: terminalDirect},
          activeConvId: 101,
        );
        expect(
          resolveEffectiveLiveStreamForPerspective(
            chatState: terminalOnly,
            ws: ws,
            activeConvId: 101,
            perspective: ChatPerspective.bot,
            anchorBot: bot7,
          )?.convId,
          equals(101),
        );

        // Widget verification: ChatMessageList renders the active dm_bot stream bubble.
        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            workspaceProvider.overrideWith(
              (Ref ref) => WorkspaceNotifier(ws),
            ),
            chatProvider.overrideWith(
              (Ref ref) => ChatNotifier(stateWithBoth),
            ),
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
        await tester.pump();

        expect(find.textContaining('live-dm-bot-stream-body'), findsOneWidget);
      },
    );
  });
}

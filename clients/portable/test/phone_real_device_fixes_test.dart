import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_approval_activity_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/layouts/phone/phone_worker_sheets.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/primary_session_hydrator.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/chat_composer_bar.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';

import 'support/test_fixtures.dart';

class _BotConvMismatchRpc implements PortableRpcClient {
  _BotConvMismatchRpc({
    this.returnConvInList = true,
    this.throwOnConvList = false,
    this.failConvListResponse = false,
    this.convListGate,
  });

  final bool returnConvInList;
  final bool throwOnConvList;
  final bool failConvListResponse;
  final Completer<void>? convListGate;
  final List<({String method, Map<String, Object?> params})> calls =
      <({String method, Map<String, Object?> params})>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add((method: method, params: Map<String, Object?>.from(params)));
    final int resolved = linkId ?? PrimaryConnector.resolveLinkId(method);

    if (resolved == BfRpcIds.chatConvList) {
      if (convListGate != null) {
        await convListGate!.future;
      }
      if (throwOnConvList) {
        throw StateError('transient network error on chat.conv.list');
      }
      if (failConvListResponse) {
        return <String, Object?>{
          'ok': false,
          'error_code': -1001,
          'error': 'TEMPORARY_UNAVAILABLE',
        };
      }
      if (!returnConvInList) {
        return <String, Object?>{'ok': true, 'items': <Object?>[]};
      }
      return <String, Object?>{
        'ok': true,
        'items': <Object?>[
          <String, Object?>{
            'id': 11,
            'proj_id': 9,
            'kind': 'dm_human',
            'title': 'Manager',
            'dissolved': false,
            'member_bot_ids': <int>[16],
          },
        ],
      };
    }

    if (resolved == BfRpcIds.chatConvCreate) {
      return <String, Object?>{
        'ok': true,
        'id': 11,
        'conv_id': 11,
      };
    }

    if (resolved == BfRpcIds.chatMsgHistory) {
      final int convId = (params['conv_id'] as num?)?.toInt() ?? 0;
      if (convId != 11) {
        return <String, Object?>{
          'ok': false,
          'error_code': -1004,
          'error': 'DM_NOT_FOUND',
        };
      }
      return <String, Object?>{
        'ok': true,
        'has_more': false,
        'items': <Object?>[
          <String, Object?>{
            'id': 501,
            'conv_id': 11,
            'conv_seq': 1,
            'sender_type': 'assistant',
            'body_text': '来自真实会话 #11 的历史消息',
            'created_ms': 1700000000000,
          },
        ],
      };
    }

    if (resolved == BfRpcIds.chatMsgSend) {
      final int convId = (params['conv_id'] as num?)?.toInt() ?? 0;
      if (convId != 11) {
        return <String, Object?>{
          'ok': false,
          'error_code': -1004,
          'error': 'DM_NOT_FOUND',
        };
      }
      return <String, Object?>{
        'ok': true,
        'msg_id': 502,
        'conv_seq': 2,
        'turn_id': 77,
        'queue_state': 'SENT',
      };
    }

    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

void main() {
  group('P0 DEFECT-T3-CHAT-SEND-1: bot.id != conv.id resolution', () {
    testWidgets(
      'opening bot (bot.id=16) resolves real conv.id=11 via chat.conv.list, loads history, and sends via conv_id=11 without DM_NOT_FOUND',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _BotConvMismatchRpc rpc = _BotConvMismatchRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              workspaceProvider.overrideWith(
                (Ref ref) => WorkspaceNotifier(
                  const WorkspaceState(
                    projects: <ProjectItem>[
                      ProjectItem(
                        id: 9,
                        name: 'test',
                        managerBotId: 16,
                        stages: <ProjectStage>[],
                      ),
                    ],
                    groups: <BotGroupItem>[
                      BotGroupItem(id: 91, projId: 9, name: '核心', sortOrder: 1),
                    ],
                    bots: <BotItem>[
                      BotItem(
                        id: 16,
                        projId: 9,
                        groupId: 91,
                        name: 'Manager',
                        roleTitle: '项目管理',
                        vendorId: 'claude',
                        modelId: 'claude-sonnet-4-5',
                        permMode: 'default',
                        execDeviceId: 'dev-mac-m4',
                        bindEpoch: 1,
                        accentColorValue: 0xFF2563EB,
                        isManager: true,
                      ),
                    ],
                    // Intentionally empty conversations so PhoneShell must resolve via chat.conv.list!
                    conversations: <ConversationItem>[],
                    selectedProjectId: 9,
                    selectedBotId: 16,
                    selectedConvId: null,
                  ),
                  rpc: rpc,
                ),
              ),
              chatProvider.overrideWith(
                (Ref ref) => ChatNotifier(const ChatState.empty(), rpc: rpc),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        container.read(phoneTabIndexProvider.notifier).state = 0; // Bots tab
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const PhoneShell(),
            ),
          ),
        );
        await tester.pumpUiFrames();

        // Tap Manager (bot.id=16) in Bots tab (redundant top bot_chip row removed).
        expect(find.byKey(const Key('bot_chip_16')), findsNothing);
        await tester.tap(find.byKey(const Key('bot_row_16')));
        await tester.pumpUiFrames();

        // Fullscreen chat opened with convId=11 (NOT 16!) and loaded history from #11.
        expect(container.read(phoneFullScreenConvIdProvider), equals(11));
        expect(find.byKey(const Key('phone_fullscreen_chat')), findsOneWidget);
        expect(
          find.textContaining('来自真实会话 #11 的历史消息', findRichText: true),
          findsOneWidget,
        );

        // Send a message through composer -> must hit chat.msg.send with conv_id=11.
        await tester.enterText(
          find.byKey(const Key('chat_composer_input_11')),
          '验证真实 conv_id 发送',
        );
        await tester.pump();
        await tester.tap(find.byKey(const Key('composer_send_btn')));
        await tester.pumpUiFrames();

        final ({String method, Map<String, Object?> params}) sendCall =
            rpc.calls.lastWhere(
          (({String method, Map<String, Object?> params}) c) =>
              c.method == 'chat.msg.send',
        );
        expect(sendCall.params['conv_id'], equals(11));
        expect(find.byKey(const Key('composer_send_error_banner')), findsNothing);
        expect(container.read(chatProvider).lastSendError, isNull);
        expect(
          find.textContaining('验证真实 conv_id 发送', findRichText: true),
          findsOneWidget,
        );
      },
    );

    test('resolveOrEnsureDirectConvId falls back to chat.conv.create when list is empty',
        () async {
      final _BotConvMismatchRpc rpc =
          _BotConvMismatchRpc(returnConvInList: false);
      final WorkspaceNotifier notifier = WorkspaceNotifier(
        const WorkspaceState(
          projects: <ProjectItem>[
            ProjectItem(id: 9, name: 'test', managerBotId: 16, stages: <ProjectStage>[]),
          ],
          groups: <BotGroupItem>[],
          bots: <BotItem>[
            BotItem(
              id: 16,
              projId: 9,
              groupId: 0,
              name: 'Manager',
              roleTitle: '管理',
              vendorId: 'claude',
              modelId: 'claude-sonnet-4-5',
              permMode: 'default',
              execDeviceId: 'dev-mac-m4',
              bindEpoch: 1,
              accentColorValue: 0xFF2563EB,
              isManager: true,
            ),
          ],
          conversations: <ConversationItem>[],
          selectedProjectId: 9,
          selectedBotId: 16,
        ),
        rpc: rpc,
      );
      final int resolved =
          await notifier.resolveOrEnsureDirectConvId(notifier.snapshotState.bots.first);
      expect(resolved, equals(11));
      expect(rpc.calls.any((c) => c.method == 'chat.conv.list'), isTrue);
      expect(rpc.calls.any((c) => c.method == 'chat.conv.create'), isTrue);
      expect(notifier.snapshotState.botById(16)?.dmConvId, equals(11));
    });

    test(
      'P1-2(a): transient chat.conv.list error (throw or ok=false) throws cleanly and NEVER calls chat.conv.create',
      () async {
        const BotItem mgr = BotItem(
          id: 16,
          projId: 9,
          groupId: 0,
          name: 'Manager',
          roleTitle: '管理',
          vendorId: 'claude',
          modelId: 'claude-sonnet-4-5',
          permMode: 'default',
          execDeviceId: 'dev-mac-m4',
          bindEpoch: 1,
          accentColorValue: 0xFF2563EB,
          isManager: true,
        );
        const WorkspaceState initial = WorkspaceState(
          projects: <ProjectItem>[
            ProjectItem(id: 9, name: 'test', managerBotId: 16, stages: <ProjectStage>[]),
          ],
          groups: <BotGroupItem>[],
          bots: <BotItem>[mgr],
          conversations: <ConversationItem>[],
          selectedProjectId: 9,
          selectedBotId: 16,
        );

        // Case 1: chat.conv.list throws a transient exception.
        final _BotConvMismatchRpc throwingRpc =
            _BotConvMismatchRpc(throwOnConvList: true);
        final WorkspaceNotifier throwingNotifier =
            WorkspaceNotifier(initial, rpc: throwingRpc);
        await expectLater(
          throwingNotifier.resolveOrEnsureDirectConvId(mgr),
          throwsA(isA<StateError>()),
        );
        expect(
          throwingRpc.calls.where((c) => c.method == 'chat.conv.list').length,
          equals(1),
        );
        expect(
          throwingRpc.calls.any((c) => c.method == 'chat.conv.create'),
          isFalse,
        );

        // Case 2: chat.conv.list returns ok=false / error_code != 0.
        final _BotConvMismatchRpc errorRespRpc =
            _BotConvMismatchRpc(failConvListResponse: true);
        final WorkspaceNotifier errorRespNotifier =
            WorkspaceNotifier(initial, rpc: errorRespRpc);
        await expectLater(
          errorRespNotifier.resolveOrEnsureDirectConvId(mgr),
          throwsA(isA<StateError>()),
        );
        expect(
          errorRespRpc.calls.where((c) => c.method == 'chat.conv.list').length,
          equals(1),
        );
        expect(
          errorRespRpc.calls.any((c) => c.method == 'chat.conv.create'),
          isFalse,
        );
      },
    );

    test(
      'P1-2(b): concurrent resolveOrEnsureDirectConvId calls for same botId dedup into ONE RPC sequence',
      () async {
        final Completer<void> gate = Completer<void>();
        final _BotConvMismatchRpc rpc = _BotConvMismatchRpc(
          returnConvInList: false,
          convListGate: gate,
        );
        const BotItem mgr = BotItem(
          id: 16,
          projId: 9,
          groupId: 0,
          name: 'Manager',
          roleTitle: '管理',
          vendorId: 'claude',
          modelId: 'claude-sonnet-4-5',
          permMode: 'default',
          execDeviceId: 'dev-mac-m4',
          bindEpoch: 1,
          accentColorValue: 0xFF2563EB,
          isManager: true,
        );
        final WorkspaceNotifier notifier = WorkspaceNotifier(
          const WorkspaceState(
            projects: <ProjectItem>[
              ProjectItem(id: 9, name: 'test', managerBotId: 16, stages: <ProjectStage>[]),
            ],
            groups: <BotGroupItem>[],
            bots: <BotItem>[mgr],
            conversations: <ConversationItem>[],
            selectedProjectId: 9,
            selectedBotId: 16,
          ),
          rpc: rpc,
        );

        final Future<int> f1 = notifier.resolveOrEnsureDirectConvId(mgr);
        final Future<int> f2 = notifier.resolveOrEnsureDirectConvId(mgr);
        final Future<int> f3 = notifier.resolveOrEnsureDirectConvId(mgr);
        gate.complete();

        final List<int> results = await Future.wait<int>(<Future<int>>[f1, f2, f3]);
        expect(results, equals(<int>[11, 11, 11]));
        expect(
          rpc.calls.where((c) => c.method == 'chat.conv.list').length,
          equals(1),
        );
        expect(
          rpc.calls.where((c) => c.method == 'chat.conv.create').length,
          equals(1),
        );
      },
    );

    test(
      'P1-3: bot 研发 never cross-matches 研发·1 owned by another botId in title or single-conv fallback',
      () {
        const BotItem devBot = BotItem(
          id: 10,
          projId: 9,
          groupId: 91,
          name: '研发',
          roleTitle: '研发',
          vendorId: 'claude',
          modelId: 'claude-sonnet-4-5',
          permMode: 'default',
          execDeviceId: 'dev-mac-m4',
          bindEpoch: 1,
          accentColorValue: 0xFF2563EB,
        );
        const BotItem devWorker1 = BotItem(
          id: 20,
          projId: 9,
          groupId: 91,
          name: '研发·1',
          roleTitle: '研发分身',
          vendorId: 'claude',
          modelId: 'claude-sonnet-4-5',
          permMode: 'default',
          execDeviceId: 'dev-mac-m4',
          bindEpoch: 1,
          accentColorValue: 0xFF2563EB,
        );
        const WorkspaceState ws = WorkspaceState(
          projects: <ProjectItem>[
            ProjectItem(id: 9, name: 'test', managerBotId: 10, stages: <ProjectStage>[]),
          ],
          groups: <BotGroupItem>[],
          bots: <BotItem>[devBot, devWorker1],
          conversations: <ConversationItem>[
            // Only one dm_human conv in project 9, explicitly owned by botId=20, with title containing '研发'.
            ConversationItem(
              id: 99,
              projId: 9,
              title: '研发·1',
              isGroup: false,
              kind: 'dm_human',
              memberBotIds: <int>[20],
            ),
          ],
          selectedProjectId: 9,
          selectedBotId: 10,
        );

        expect(ws.findDirectConvIdForBot(devBot), isNull);
        expect(ws.resolveDirectConvId(devBot), equals(10));
        expect(ws.findDirectConvIdForBot(devWorker1), equals(99));
        expect(ws.resolveDirectConvId(devWorker1), equals(99));

        // Legacy conv with empty memberBotIds remains eligible for title fallback.
        const WorkspaceState legacyWs = WorkspaceState(
          projects: <ProjectItem>[
            ProjectItem(id: 9, name: 'test', managerBotId: 10, stages: <ProjectStage>[]),
          ],
          groups: <BotGroupItem>[],
          bots: <BotItem>[devBot],
          conversations: <ConversationItem>[
            ConversationItem(
              id: 88,
              projId: 9,
              title: '研发',
              isGroup: false,
              kind: 'dm_human',
              memberBotIds: <int>[],
            ),
          ],
          selectedProjectId: 9,
          selectedBotId: 10,
        );
        expect(legacyWs.findDirectConvIdForBot(devBot), equals(88));
        expect(legacyWs.resolveDirectConvId(devBot), equals(88));
      },
    );
  });

  group('P1 ARCH-PHONE-SETTINGS-SPLIT: Tab 4 设备 vs 1-tap Left Drawer Settings', () {
    testWidgets(
      'Tab 4 renders purely online cluster computers with zero app settings, and top-left button opens pure-solid Left Settings Drawer',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const PhoneShell(),
            ),
          ),
        );
        await tester.pumpUiFrames();

        // Dock Tab 4 label is purely「设备」, top-left 1-tap drawer restored, zero top-right gear.
        expect(find.byKey(const Key('topbar_drawer_btn')), findsOneWidget);
        expect(find.byKey(const Key('topbar_settings_btn')), findsNothing);
        expect(
          find.descendant(
            of: find.byKey(const Key('nav_me_devices')),
            matching: find.text('设备'),
          ),
          findsOneWidget,
        );

        // Tap Tab 4 -> renders pure Devices view with computer cards & remote entry, ZERO settings cards.
        await tester.tap(find.byKey(const Key('nav_me_devices')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('phone_me_devices_tab')), findsOneWidget);
        expect(find.byKey(const Key('phone_devices_grid')), findsOneWidget);
        expect(find.byKey(const Key('phone_device_card_dev-mac-m4')), findsOneWidget);
        expect(find.byKey(const Key('phone_device_connect_btn_dev-mac-m4')), findsOneWidget);
        expect(find.byKey(const Key('me_theme_pill_control')), findsNothing);
        expect(find.byKey(const Key('quota_accordion_card')), findsNothing);
        expect(find.byKey(const Key('me_asr_tile')), findsNothing);
        expect(find.byKey(const Key('me_vault_tile')), findsNothing);

        // Tap top-left drawer button -> opens pure-solid PhoneLeftDrawer with all settings cards.
        await tester.tap(find.byKey(const Key('topbar_drawer_btn')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('left_drawer_panel')), findsOneWidget);
        expect(find.byKey(const Key('drawer_account_header')), findsOneWidget);
        expect(find.byKey(const Key('quota_accordion_card')), findsOneWidget);
        expect(find.byKey(const Key('drawer_theme_pill_control')), findsOneWidget);
      },
    );
  });

  group('P2 DEFECT-PORTABLE-PROGRESS-1: Project completion calculation', () {
    test('parses Desktop numeric stages {done, total, status} and computes exact percent matching Desktop',
        () {
      final List<ProjectItem> projects = CoreHydrationMapper.parseProjects(
        <String, Object?>{
          'items': <Object?>[
            <String, Object?>{
              'id': 1,
              'name': 'BotFlow',
              'manager_bot_id': 101,
              'stages_json':
                  '[{"id":"s1","name":"核心","done":2,"total":5,"status":"doing"}]',
            },
            <String, Object?>{
              'id': 2,
              'name': 'StatusOnly',
              'manager_bot_id': 102,
              'stages': <Object?>[
                <String, Object?>{'id': 'a', 'title': '设计', 'status': 'done'},
                <String, Object?>{'id': 'b', 'title': '开发', 'status': 'done'},
                <String, Object?>{'id': 'c', 'title': '验收', 'status': 'doing'},
                <String, Object?>{'id': 'd', 'title': '发布', 'status': 'todo'},
                <String, Object?>{'id': 'e', 'title': '归档', 'status': 'todo'},
              ],
            },
            <String, Object?>{
              'id': 3,
              'name': 'TasksOnly',
              'manager_bot_id': 103,
              'stages': <Object?>[],
            },
          ],
        },
      );

      expect(projects[0].computeProgress(doneTasks: 135, totalTasks: 144).percent, equals(40));
      expect(projects[1].computeProgress().percent, equals(40));
      expect(projects[2].computeProgress(doneTasks: 135, totalTasks: 144).percent, equals(94));
      expect(BfSegmentedProgressBar.litBlocksForPercent(40, segments: 5), equals(2));
    });
  });

  group('P2 DEFECT-T3-COMPOSER-CLIP-1, DECISION-OVERLAP-1, QUOTA-TEXT-1', () {
    testWidgets(
      'mobile chat composer toolbar renders model, perm, gallery, and context ring at 360dp with 0 overflow',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(360, 800);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        const BotItem longModelBot = BotItem(
          id: 16,
          projId: 9,
          groupId: 91,
          name: 'Manager',
          roleTitle: '主控',
          vendorId: 'agy',
          modelId: 'gemini-2.5-pro-preview',
          reasoningTier: 'xhigh',
          permMode: 'default',
          execDeviceId: 'dev-mac-m4',
          bindEpoch: 1,
          accentColorValue: 0xFF7C3AED,
          dmConvId: 11,
        );
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(
                body: Align(
                  alignment: Alignment.bottomCenter,
                  child: ChatComposerBar(
                    bot: longModelBot,
                    convId: 11,
                    v21MobileStyle: true,
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        expect(tester.takeException(), isNull);
        expect(find.byKey(const Key('phone_composer_controls_scroll')), findsOneWidget);
        expect(find.byKey(const Key('composer_model_perm_btn')), findsOneWidget);
        expect(find.byKey(const Key('composer_perm_btn')), findsOneWidget);
        // Gallery is folded inside '+' attach sheet on mobile (zero duplicate pill).
        expect(find.byKey(const Key('composer_gallery_btn')), findsNothing);
        expect(find.byKey(const Key('composer_attach_btn')), findsOneWidget);
        expect(find.byType(ContextRingIndicator), findsOneWidget);

        // Tapping '+' opens anchored floating Add Context popover cleanly (not a bottom sheet).
        await tester.tap(find.byKey(const Key('composer_attach_btn')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('composer_add_context_popover')), findsOneWidget);
        expect(find.byKey(const Key('composer_attach_gallery_item')), findsOneWidget);
        expect(find.byKey(const Key('composer_attach_file_item')), findsOneWidget);
        expect(find.byKey(const Key('composer_ctx_mention_item')), findsOneWidget);
        expect(find.byKey(const Key('composer_ctx_slash_item')), findsOneWidget);
        Navigator.of(tester.element(find.byKey(const Key('composer_add_context_popover')))).pop();
        await tester.pumpUiFrames();

        // Context ring stays fully inside the 360dp viewport.
        final Rect ringRect = tester.getRect(find.byType(ContextRingIndicator));
        expect(ringRect.right, lessThanOrEqualTo(360.0));
      },
    );

    testWidgets(
      'decision card header separates 待决策 badge and title with zero horizontal overlap',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(360, 800);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        container.read(todosTasksProvider.notifier).replaceState(
              container.read(todosTasksProvider).copyWith(
                decisions: const <PendingDecisionItem>[
                  PendingDecisionItem(
                    id: 'dec-overlap-1',
                    projId: 1,
                    title: '很长的跨机架构方案决策标题用于验证待决策徽章绝不重叠',
                    prompt: '请选择 A 或 B',
                    options: <String>['方案 A', '方案 B'],
                    botName: '主控',
                  ),
                ],
              ),
            );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: PhoneApprovalActivityTab(onEnterTakeover: (_) {}),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        await tester.tap(find.byKey(const Key('approval_subtab_decisions')));
        await tester.pumpUiFrames();

        final Rect badgeRect =
            tester.getRect(find.byKey(const Key('decision_badge_dec-overlap-1')));
        final Rect titleRect =
            tester.getRect(find.byKey(const Key('decision_title_dec-overlap-1')));
        expect(badgeRect.right, lessThanOrEqualTo(titleRect.left));
        expect(titleRect.left - badgeRect.right, greaterThanOrEqualTo(7.5));
      },
    );

    testWidgets(
      'PhoneSpawnWorkerSheet displays 项目活跃上限 7 个 when workerQuotaMax is null',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);
        expect(container.read(workspaceProvider).workerQuotaMax, isNull);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(body: PhoneSpawnWorkerSheet()),
            ),
          ),
        );
        await tester.pumpUiFrames();

        expect(find.textContaining('项目活跃上限 7 个'), findsOneWidget);
      },
    );
  });
}

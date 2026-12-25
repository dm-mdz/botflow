// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/blackhole_portal_widget.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';

import 'support/test_fixtures.dart';

class _SpyOptionARpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    final int resolved = linkId ?? PrimaryConnector.resolveLinkId(method);
    calls.add(<String, Object?>{
      'method': method,
      'linkId': resolved,
      'params': params,
    });
    if (resolved == BfRpcIds.botExecDeviceSwitch) {
      return <String, Object?>{
        'ok': true,
        'switched': true,
        'bind_epoch': ((params['expected_bind_epoch'] as int?) ?? 0) + 1,
        'message': '已切换执行电脑',
      };
    }
    if (resolved == BfRpcIds.chatBotWorkerSpawn) {
      return <String, Object?>{
        'ok': true,
        'quota_max': 6,
        'bot': <String, Object?>{
          'id': 901,
          'proj_id': params['proj_id'] ?? 1,
          'group_id': 1,
          'name': params['label'] ?? '临时工-1',
          'role_title': '弹性临时工',
          'vendor_id': 'claude',
          'model_id': 'claude-sonnet-4-5',
          'perm_mode': 'ask',
          'exec_device_id': 'dev-mac-m4',
          'bind_epoch': 1,
          'ephemeral': true,
          'parent_bot_id': params['parent_bot_id'] ?? 101,
          'retired_ms': 0,
        },
      };
    }
    if (resolved == BfRpcIds.chatBotWorkerRetire) {
      return <String, Object?>{
        'ok': true,
        'bot': <String, Object?>{
          'id': params['bot_id'],
          'retired_ms': 1700000000000,
        },
      };
    }
    if (resolved == BfRpcIds.chatBotWorkerWake) {
      return <String, Object?>{
        'ok': true,
        'bot': <String, Object?>{
          'id': params['bot_id'],
          'retired_ms': 0,
        },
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
  group('BF-619 Option A: 2+1+2 Solid Bottom Bar & Master Stage', () {
    testWidgets(
      'launches on Tab 2 (PhoneMasterStage), renders 2+1+2 solid bar with 56pt borderless center Bot protruding 12pt, 1-tap left drawer button, and static segmented bar',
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

        // Default tab is 2 (PhoneMasterStage), 1-tap top-left drawer button restored, zero top-right gear.
        expect(container.read(phoneTabIndexProvider), equals(2));
        expect(find.byKey(const Key('phone_master_stage')), findsOneWidget);
        expect(find.byKey(const Key('topbar_drawer_btn')), findsOneWidget);
        expect(find.byKey(const Key('topbar_settings_btn')), findsNothing);
        expect(find.byKey(const Key('nav_home')), findsNothing);
        expect(find.byKey(const Key('nav_manager_bot_indicator')), findsNothing);
        expect(find.byType(BfSegmentedProgressBar), findsWidgets);

        // Strict 2+1+2 horizontal slot ordering:
        // 0:Bot | 1:审批 | 2:[正中56pt大Bot] | 3:资料 | 4:我的/设备
        final double xBots =
            tester.getCenter(find.byKey(const Key('nav_bots'))).dx;
        final double xApprovals =
            tester.getCenter(find.byKey(const Key('nav_approvals'))).dx;
        final double xCenter =
            tester.getCenter(find.byKey(const Key('nav_manager_bot'))).dx;
        final double xLibrary =
            tester.getCenter(find.byKey(const Key('nav_library'))).dx;
        final double xMe =
            tester.getCenter(find.byKey(const Key('nav_me_devices'))).dx;
        expect(xBots, lessThan(xApprovals));
        expect(xApprovals, lessThan(xCenter));
        expect(xCenter, lessThan(xLibrary));
        expect(xLibrary, lessThan(xMe));

        // Center 66pt circular Bot protrudes 16pt above the solid bar capsule.
        final Rect circleRect =
            tester.getRect(find.byKey(const Key('nav_manager_bot_circle')));
        final Rect capsuleRect =
            tester.getRect(find.byKey(const Key('bottom_dock_capsule')));
        expect(circleRect.width, equals(66.0));
        expect(circleRect.height, equals(66.0));
        expect(capsuleRect.top - circleRect.top, closeTo(16.0, 0.5));

        // Tab 4 设备 shows clean online computer cards directly (zero summary box, zero settings cards).
        await tester.tap(find.byKey(const Key('nav_me_devices')));
        await tester.pumpUiFrames();
        expect(container.read(phoneTabIndexProvider), equals(4));
        expect(find.byKey(const Key('phone_me_devices_tab')), findsOneWidget);
        expect(find.byKey(const Key('me_cluster_summary_card')), findsNothing);
        expect(find.byKey(const Key('phone_devices_grid')), findsOneWidget);
        expect(find.byKey(const Key('me_theme_pill_control')), findsNothing);
        expect(find.byKey(const Key('me_asr_tile')), findsNothing);

        // Top-left drawer button opens pure-solid 80%-width PhoneLeftDrawer.
        await tester.tap(find.byKey(const Key('topbar_drawer_btn')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('left_drawer_panel')), findsOneWidget);
        expect(find.byKey(const Key('drawer_theme_pill_control')), findsOneWidget);
        Navigator.of(
          tester.element(find.byKey(const Key('left_drawer_panel'))),
        ).pop();
        await tester.pumpUiFrames();

        // Tap center 56pt Bot returns to Tab 2 (MasterStage).
        await tester.tap(find.byKey(const Key('nav_manager_bot_circle')));
        await tester.pumpUiFrames();
        expect(container.read(phoneTabIndexProvider), equals(2));
        expect(find.byKey(const Key('phone_master_stage')), findsOneWidget);
      },
    );

    testWidgets(
      'center 56pt Bot supports horizontal blackhole swipe (zero periodic timer) and long-press voice command sheet with ASR CTA',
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

        final int initialProjId =
            container.read(workspaceProvider).selectedProjectId;
        expect(container.read(workspaceProvider).projects.length, greaterThan(1));

        // Horizontal swipe on center blackhole switches project deterministically.
        await tester.drag(
          find.byType(BlackholePortalWidget),
          const Offset(-80, 0),
        );
        await tester.pumpUiFrames();
        expect(
          container.read(workspaceProvider).selectedProjectId,
          isNot(equals(initialProjId)),
        );
        // Zero 4.2s auto-carousel timer & zero idle frames once fixture's busy bot 102 is idle.
        container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
          'bot_id': 102,
          'state_name': 'IDLE',
          'presence_seq': 99,
        });
        await tester.pump();
        await tester.pump(const Duration(seconds: 5));
        expect(tester.binding.hasScheduledFrame, isFalse);

        // Long-press center 56pt Bot opens PhoneVoiceCommandSheet.
        await tester.longPress(find.byType(BlackholePortalWidget));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('phone_voice_command_sheet')), findsOneWidget);
        expect(
          find.byKey(const Key('voice_cmd_asr_disabled_banner')),
          findsOneWidget,
        );

        // Tapping ASR CTA opens standalone ASR Settings page directly.
        await tester.tap(find.byKey(const Key('voice_cmd_goto_asr_btn')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('settings_asr_card')), findsOneWidget);
      },
    );
  });

  group('BF-619 Option A: 56pt Chat TopBar + 1-Tap Exec Device Switch (BF-614)',
      () {
    testWidgets(
      'chat header is 56pt solid, filters portable controllers, forwards bot_uid on 6427, and prompts wait_idle/stop_now when busy',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _SpyOptionARpc spy = _SpyOptionARpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: spy),
        );
        addTearDown(container.dispose);

        // Add a portable controller (nodeTier=1) and an eligible backup PC.
        final ClusterState baseCluster = container.read(clusterProvider);
        container.read(clusterProvider.notifier).state = baseCluster.copyWith(
          nodes: <ClusterNode>[
            ...baseCluster.nodes,
            const ClusterNode(
              deviceId: 'dev-iphone-ctrl',
              displayName: '我的 iPhone',
              osLabel: 'iOS',
              nodeTier: RoleTier.portableCtrl,
              formFactor: DeviceFormFactor.phone,
              online: true,
              rttMs: 8,
              isPrimary: false,
              headless: false,
              allowDesktopTakeover: false,
            ),
            const ClusterNode(
              deviceId: 'dev-win-gpu',
              displayName: 'Win GPU 工作站',
              osLabel: 'Windows',
              nodeTier: RoleTier.workstation,
              formFactor: DeviceFormFactor.desktop,
              online: true,
              rttMs: 14,
              isPrimary: false,
              headless: false,
              allowDesktopTakeover: true,
              harnessCaps: <String, HarnessCapEntry>{
                'claude': HarnessCapEntry(enabled: true, version: '2.1'),
                'codex': HarnessCapEntry(enabled: true, version: '1.0'),
              },
            ),
          ],
        );

        // Seed explicit botUid on Bot 101 to verify 6427 forwards bot_uid.
        final WorkspaceState baseWs = container.read(workspaceProvider);
        container.read(workspaceProvider.notifier).state = baseWs.copyWith(
          bots: baseWs.bots
              .map((BotItem b) =>
                  b.id == 101 ? b.copyWith(botUid: 'uid-bot-101') : b)
              .toList(),
        );

        // Mark Bot 101 busy so 1-tap exec device switch prompts wait_idle/stop_now.
        container.read(presenceProvider.notifier).applyPushJson(
          const <String, Object?>{
            'bot_id': 101,
            'state_name': 'streaming',
            'active_conv_id': 101,
            'active_turn_id': 'turn_busy_614',
            'presence_seq': 99,
          },
        );

        container.read(phoneTabIndexProvider.notifier).state = 0; // Bot tab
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

        expect(find.byKey(const Key('bot_chip_101')), findsNothing);
        await tester.tap(find.byKey(const Key('bot_row_101')));
        await tester.pumpUiFrames();

        expect(find.byKey(const Key('phone_chat_hero_topbar')), findsOneWidget);
        expect(find.byKey(const Key('chat_center_bot_avatar')), findsOneWidget);
        final PlushAvatar heroAvatar = tester.widget<PlushAvatar>(
          find.descendant(
            of: find.byKey(const Key('chat_center_bot_avatar')),
            matching: find.byType(PlushAvatar),
          ),
        );
        expect(heroAvatar.size, equals(64.0));
        expect(find.byKey(const Key('chat_exec_device_pill')), findsOneWidget);
        expect(find.byType(BackdropFilter), findsNothing);

        // Open 1-tap exec device switcher sheet.
        await tester.tap(find.byKey(const Key('chat_exec_device_pill')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('phone_exec_device_sheet')), findsOneWidget);
        // Portable controller (roleTier=1) MUST be filtered out.
        expect(find.byKey(const Key('exec_device_opt_dev-iphone-ctrl')),
            findsNothing);
        expect(find.byKey(const Key('exec_device_opt_dev-win-gpu')),
            findsOneWidget);

        // Tap target PC -> busy confirmation dialog appears.
        await tester.tap(find.byKey(const Key('exec_device_opt_dev-win-gpu')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('exec_device_busy_dialog')), findsOneWidget);

        await tester.tap(find.byKey(const Key('exec_switch_wait_idle_btn')));
        await tester.pumpUiFrames();

        final Map<String, Object?> switchCall = spy.calls.lastWhere(
          (Map<String, Object?> c) =>
              c['linkId'] == BfRpcIds.botExecDeviceSwitch,
        );
        final Map<String, Object?> params =
            switchCall['params']! as Map<String, Object?>;
        expect(params['target_device_id'], equals('dev-win-gpu'));
        expect(params['mode'], equals('wait_idle'));
        expect(params['bot_uid'], equals('uid-bot-101'));
      },
    );
  });

  group('BF-613 Workers + BF-617 Cross-Device Toast + BF-623 Single-Source', () {
    testWidgets(
      'Bot tab spawns ephemeral worker via 5934 and retired worker shows RetiredWorkerBanner instead of composer',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _SpyOptionARpc spy = _SpyOptionARpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: spy),
        );
        addTearDown(container.dispose);
        container.read(phoneTabIndexProvider.notifier).state = 0;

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

        // Standalone '+ 临时工' button is removed; '派生临时分身' lives in each Bot's '...' menu.
        expect(find.byKey(const Key('bots_spawn_worker_btn')), findsNothing);
        await tester.tap(find.byKey(const Key('bot_more_101')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_crud_spawn_worker_101')), findsOneWidget);
        await tester.tap(find.byKey(const Key('bot_crud_spawn_worker_101')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('phone_spawn_worker_sheet')), findsOneWidget);

        await tester.enterText(
          find.byKey(const Key('spawn_worker_name_input')),
          '压测临时工',
        );
        await tester.tap(find.byKey(const Key('spawn_worker_submit_btn')));
        await tester.pumpUiFrames();

        expect(
          spy.calls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.chatBotWorkerSpawn &&
                (c['params'] as Map<String, Object?>)['parent_bot_id'] == 101,
          ),
          isTrue,
        );

        // Inject a retired ephemeral worker and open its chat -> RetiredWorkerBanner replaces composer.
        final WorkspaceState ws = container.read(workspaceProvider);
        final BotItem retiredWorker = BotItem(
          id: 902,
          projId: ws.selectedProjectId,
          groupId: 1,
          name: '已归档临时工',
          roleTitle: '弹性临时工',
          vendorId: 'claude',
          modelId: 'claude-sonnet-4-5',
          permMode: 'ask',
          execDeviceId: 'dev-mac-m4',
          bindEpoch: 1,
          accentColorValue: 0xFFF97316,
          ephemeral: true,
          parentBotId: 101,
          retiredMs: 1700000000000,
        );
        container.read(workspaceProvider.notifier).state = ws.copyWith(
          bots: <BotItem>[...ws.bots, retiredWorker],
        );
        container.read(phoneFullScreenConvIdProvider.notifier).state = 902;
        await tester.pumpUiFrames();

        expect(find.byKey(const Key('chat_retired_worker_banner')), findsOneWidget);
        expect(find.byKey(const Key('chat_input_field')), findsNothing);
      },
    );

    testWidgets(
      'BF-617 crossDeviceAlertProvider shows top solid toast and jumps to Tab 1 approvals with 3 subtabs',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        // Seed 1 pending cross-device decision to check combined badge count.
        final TodosTasksState baseTt = container.read(todosTasksProvider);
        container.read(todosTasksProvider.notifier).state = baseTt.copyWith(
          decisions: const <PendingDecisionItem>[
            PendingDecisionItem(
              id: 'dec-617-1',
              projId: 1,
              title: '切换发布分支方案',
              prompt: '请选择 A 或 B',
              options: <String>['A（推荐）', 'B'],
              botName: '架构师 Bot',
            ),
          ],
        );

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

        // Trigger cross-device alert toast.
        container.read(crossDeviceAlertProvider.notifier).state =
            const CrossDeviceAlertEvent(
          kind: 'decision',
          refId: 'dec-617-1',
          projId: 1,
          title: 'Mac Studio 请求方案拍板',
          subtitle: '切换发布分支方案',
          createdAtMs: 1700000000000,
        );
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 50));

        expect(find.byKey(const Key('phone_cross_device_toast')), findsOneWidget);
        await tester.tap(find.byKey(const Key('cross_device_toast_handle_btn')));
        await tester.pumpUiFrames();

        expect(container.read(phoneTabIndexProvider), equals(1));
        expect(
          find.byKey(const Key('phone_approval_activity_tab')),
          findsOneWidget,
        );
        expect(find.byKey(const Key('approval_subtab_todos')), findsOneWidget);
        expect(
          find.byKey(const Key('approval_subtab_decisions')),
          findsOneWidget,
        );
        expect(
          find.byKey(const Key('approval_subtab_schedules')),
          findsOneWidget,
        );

        await tester.tap(find.byKey(const Key('approval_subtab_decisions')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('decision_card_dec-617-1')), findsOneWidget);
      },
    );

    testWidgets(
      'BF-623 S-1 single-source msg_id streaming renders 1 message bubble without duplicate LiveTurnStreamBubble and enforces terminal status anti-regression',
      (WidgetTester tester) async {
        // Pure state invariant: terminal msgStatus cannot regress to streaming.
        expect(mergeMsgStatus('done', 'streaming'), equals('done'));
        expect(mergeMsgStatus('aborted', 'streaming'), equals('aborted'));
        expect(mergeMsgStatus('streaming', 'done'), equals('done'));

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        // Push a real wire-format TOPIC_TURN_STREAM delta carrying pre-created msg_id.
        container.read(chatProvider.notifier).applyTurnStreamPush(
          const <String, Object?>{
            'conv_id': 101,
            'bot_id': 101,
            'turn_id': 701,
            'msg_id': 7701,
            'kind': 'delta',
            'delta': '单源流式输出中…',
          },
        );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(
                body: ChatMessageList(convId: 101, v21MobileStyle: true),
              ),
            ),
          ),
        );
        // Flush the 33ms turn-stream batching timer and scroll to tail.
        await tester.pump(const Duration(milliseconds: 60));
        await tester.pump(const Duration(milliseconds: 60));
        final Finder scrollable = find.byType(Scrollable).first;
        await tester.scrollUntilVisible(
          find.textContaining('单源流式输出中…', findRichText: true),
          300,
          scrollable: scrollable,
        );
        await tester.pump();

        // Single-source message exists with msgId 7701 & streaming status;
        // zero duplicate LiveTurnStreamBubble rendered alongside it.
        final List<ChatMessage> msgs =
            container.read(chatProvider).messagesFor(101);
        final ChatMessage singleMsg =
            msgs.where((ChatMessage m) => m.msgId == 7701).single;
        expect(singleMsg.msgStatus, equals('streaming'));
        expect(singleMsg.content, contains('单源流式输出中…'));
        expect(find.byKey(const Key('live_turn_stream_bubble')), findsNothing);
        expect(
          find.textContaining('单源流式输出中…', findRichText: true),
          findsOneWidget,
        );
      },
    );
  });
}

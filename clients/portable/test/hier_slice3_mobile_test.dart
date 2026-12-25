// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_bots_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_bots_worker_widgets.dart';
import 'package:botflow_portable/layouts/phone/phone_chrome.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/primary_session_hydrator.dart';
import 'package:botflow_portable/shared/state/workspace_push_helpers.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';

import 'support/test_fixtures.dart';

class _HierSpyRpc implements PortableRpcClient {
  _HierSpyRpc({
    this.projCreateResp,
    this.botListResp,
  });

  final Map<String, Object?>? projCreateResp;
  final Map<String, Object?>? botListResp;
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];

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
    if (linkId == BfRpcIds.chatProjCreate) {
      return projCreateResp ??
          const <String, Object?>{
            'ok': true,
            'id': 55,
            'manager_bot_id': 5501,
            'dm_conv_id': 55010,
          };
    }
    if (linkId == BfRpcIds.chatBotList) {
      return botListResp ?? const <String, Object?>{'ok': true, 'items': <Object?>[]};
    }
    if (linkId == BfRpcIds.chatBotCreate) {
      return const <String, Object?>{
        'ok': true,
        'id': 8801,
        'dm_conv_id': 88010,
      };
    }
    if (linkId == BfRpcIds.chatHandoffTrigger) {
      return const <String, Object?>{'ok': true};
    }
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

BotItem _mkBot({
  required int id,
  required String name,
  int projId = 1,
  int groupId = 1,
  bool isManager = false,
  String orgRole = BotItem.orgRoleWorker,
  bool ephemeral = false,
  int? parentBotId,
  String botUid = '',
  String parentBotUid = '',
}) {
  return BotItem(
    id: id,
    projId: projId,
    groupId: groupId,
    name: name,
    roleTitle: isManager ? '一级项目管理' : (orgRole == 'foreman' ? '工头' : '岗位成员'),
    vendorId: 'claude',
    modelId: 'claude-sonnet-4-5',
    permMode: 'default',
    execDeviceId: 'dev-mac-m4',
    bindEpoch: 1,
    isManager: isManager,
    orgRole: orgRole,
    ephemeral: ephemeral,
    botUid: botUid,
    parentBotId: parentBotId,
    parentBotUid: parentBotUid,
    dmConvId: id * 10,
  );
}

void main() {
  group('Slice 3 Model, Hydrator, P0-1 Dedup & RPC Plumbing', () {
    test('BotItem orgRole, isProjectDirector & isForeman invariants', () {
      const ProjectItem proj = ProjectItem(
        id: 1,
        name: 'BotFlow',
        managerBotId: 101,
        stages: <ProjectStage>[],
      );
      final BotItem director =
          _mkBot(id: 101, name: '一级项目管理', isManager: true, orgRole: 'foreman');
      final BotItem foreman =
          _mkBot(id: 102, name: '波次工头', orgRole: BotItem.orgRoleForeman);
      final BotItem worker = _mkBot(id: 103, name: '研发岗位');
      final BotItem temp = _mkBot(
        id: 104,
        name: '研发-2',
        ephemeral: true,
        parentBotId: 102,
        orgRole: BotItem.orgRoleForeman,
      );

      expect(director.isProjectDirector(proj), isTrue);
      expect(director.isForeman, isFalse);
      expect(foreman.isProjectDirector(proj), isFalse);
      expect(foreman.isForeman, isTrue);
      expect(worker.isForeman, isFalse);
      expect(temp.isTemp, isTrue);
      expect(temp.isForeman, isFalse);
    });

    test('CoreHydrationMapper.parseBots & push patcher hydrate org_role safely', () {
      final List<BotItem> parsed = CoreHydrationMapper.parseBots(
        1,
        101,
        const <String, Object?>{
          'bots': <Object?>[
            <String, Object?>{'id': 101, 'name': '总监', 'org_role': 'foreman'},
            <String, Object?>{'id': 102, 'name': '波次工头', 'org_role': 'foreman'},
            <String, Object?>{'id': 103, 'name': '研发'},
            <String, Object?>{
              'id': 104,
              'name': '临时工',
              'ephemeral': 1,
              'org_role': 'foreman',
            },
          ],
        },
      );
      expect(parsed[0].isManager, isTrue);
      expect(parsed[0].orgRole, equals('worker'));
      expect(parsed[0].isForeman, isFalse);
      expect(parsed[1].orgRole, equals('foreman'));
      expect(parsed[1].isForeman, isTrue);
      expect(parsed[2].orgRole, equals('worker'));
      expect(parsed[2].isForeman, isFalse);
      expect(parsed[3].ephemeral, isTrue);
      expect(parsed[3].orgRole, equals('worker'));
      expect(parsed[3].isForeman, isFalse);

      final BotItem? promoted = patchBotFromPushPayload(
        bots: parsed,
        payload: const <String, Object?>{'bot_id': 103, 'org_role': 'foreman'},
      );
      expect(promoted, isNotNull);
      expect(promoted!.isForeman, isTrue);

      final BotItem? blockedMgr = patchBotFromPushPayload(
        bots: parsed,
        payload: const <String, Object?>{'bot_id': 101, 'org_role': 'foreman'},
      );
      expect(blockedMgr!.isForeman, isFalse);
    });

    test('P0-1 createProject deduplicates when server returns manager_bot_id > 0 and keeps legacy fallback for 0', () async {
      final _HierSpyRpc modernRpc = _HierSpyRpc(
        projCreateResp: const <String, Object?>{
          'ok': true,
          'id': 77,
          'manager_bot_id': 7701,
          'dm_conv_id': 77010,
        },
        botListResp: const <String, Object?>{
          'ok': true,
          'bots': <Object?>[
            <String, Object?>{
              'id': 7701,
              'name': '一级项目管理',
              'role_title': '一级项目管理',
              'vendor': 'claude',
              'model': 'claude-sonnet-4-5',
              'dm_conv_id': 77010,
            },
          ],
        },
      );
      final WorkspaceNotifier notifier =
          WorkspaceNotifier(const WorkspaceState.empty(), rpc: modernRpc);
      final ProjectItem? proj = await notifier.createProject(name: 'BotFlow');
      expect(proj, isNotNull);
      expect(proj!.id, equals(77));
      expect(proj.managerBotId, equals(7701));
      expect(
        modernRpc.calls.any((Map<String, Object?> c) => c['linkId'] == BfRpcIds.chatBotCreate),
        isFalse,
      );
      expect(
        modernRpc.calls.any((Map<String, Object?> c) => c['linkId'] == BfRpcIds.chatProjUpdate),
        isFalse,
      );
      expect(notifier.snapshotState.bots.length, equals(1));
      expect(notifier.snapshotState.bots.first.id, equals(7701));
      expect(notifier.snapshotState.bots.first.isManager, isTrue);

      // Legacy server returning manager_bot_id == 0 triggers client fallback.
      final _HierSpyRpc legacyRpc = _HierSpyRpc(
        projCreateResp: const <String, Object?>{
          'ok': true,
          'id': 88,
          'manager_bot_id': 0,
        },
      );
      final WorkspaceNotifier legacyNotifier =
          WorkspaceNotifier(const WorkspaceState.empty(), rpc: legacyRpc);
      final ProjectItem? legacyProj =
          await legacyNotifier.createProject(name: 'Legacy');
      expect(legacyProj, isNotNull);
      expect(legacyProj!.managerBotId, equals(8801));
      expect(
        legacyRpc.calls.any((Map<String, Object?> c) => c['linkId'] == BfRpcIds.chatBotCreate),
        isTrue,
      );
      expect(
        legacyRpc.calls.any((Map<String, Object?> c) => c['linkId'] == BfRpcIds.chatProjUpdate),
        isTrue,
      );
    });

    test('setBotOrgRole & switchBotSession dispatch exact frozen RPC payloads', () async {
      final _HierSpyRpc spy = _HierSpyRpc();
      final WorkspaceNotifier notifier = WorkspaceNotifier(
        WorkspaceState(
          projects: const <ProjectItem>[
            ProjectItem(
              id: 1,
              name: 'BotFlow',
              managerBotId: 101,
              stages: <ProjectStage>[],
            ),
          ],
          groups: const <BotGroupItem>[],
          bots: <BotItem>[
            _mkBot(id: 101, name: '一级项目管理', isManager: true),
            _mkBot(id: 102, name: '核心研发'),
            _mkBot(id: 104, name: '分身-1', ephemeral: true, parentBotId: 102),
          ],
          selectedProjectId: 1,
          selectedBotId: 101,
        ),
        rpc: spy,
      );

      // Immutability guards: Tier-1 and temp bots cannot become foreman.
      expect(await notifier.setBotOrgRole(101, 'foreman'), isFalse);
      expect(await notifier.setBotOrgRole(104, 'foreman'), isFalse);
      expect(spy.calls, isEmpty);

      // Permanent worker toggles to foreman and back.
      expect(await notifier.setBotOrgRole(102, 'foreman'), isTrue);
      expect(notifier.snapshotState.botById(102)!.isForeman, isTrue);
      expect(spy.calls.last['linkId'], equals(BfRpcIds.chatBotUpdate));
      expect(
        (spy.calls.last['params'] as Map<String, Object?>)['org_role'],
        equals('foreman'),
      );

      // Dual-mode Session Switch calls 5931 chat.handoff.trigger.
      final SessionSwitchResult resHandoff = await notifier.switchBotSession(
        101,
        mode: 'handoff',
        clearRedlines: true,
        forceCancel: false,
      );
      expect(resHandoff.ok, isTrue);
      final Map<String, Object?> p1 =
          spy.calls.last['params']! as Map<String, Object?>;
      expect(spy.calls.last['linkId'], equals(BfRpcIds.chatHandoffTrigger));
      expect(p1['mode'], equals('handoff'));
      expect(p1['skip_summary'], isFalse);
      expect(p1['clear_redlines'], isFalse);
      expect(p1['defer_after_turn'], isTrue);
      expect(p1['force_cancel'], isFalse);

      final SessionSwitchResult resCleanForce = await notifier.switchBotSession(
        102,
        mode: 'clean',
        clearRedlines: true,
        forceCancel: true,
      );
      expect(resCleanForce.ok, isTrue);
      final Map<String, Object?> p2 =
          spy.calls.last['params']! as Map<String, Object?>;
      expect(p2['mode'], equals('clean'));
      expect(p2['skip_summary'], isTrue);
      expect(p2['clear_redlines'], isTrue);
      expect(p2['defer_after_turn'], isFalse);
      expect(p2['force_cancel'], isTrue);
    });
  });

  group('Slice 3 UI: Tier-1 Star/Leaf, Foreman Style, Menu & Dual-Mode Session Sheet', () {
    testWidgets('PlushAvatar renders star badge ONLY when isManager && showManagerStar are both true', (
      WidgetTester tester,
    ) async {
      await tester.pumpWidget(
        MaterialApp(
          theme: buildBotFlowTheme(Brightness.light),
          home: const Scaffold(
            body: Row(
              children: <Widget>[
                SizedBox(
                  key: Key('avatar_tier1_default'),
                  child: PlushAvatar(
                    accentColor: Color(0xFF4D8DFF),
                    label: '一级项目管理',
                    isManager: true,
                    showStatus: false,
                  ),
                ),
                SizedBox(
                  key: Key('avatar_tier1_optin'),
                  child: PlushAvatar(
                    accentColor: Color(0xFF4D8DFF),
                    label: '一级项目管理',
                    isManager: true,
                    showManagerStar: true,
                    showStatus: false,
                  ),
                ),
                SizedBox(
                  key: Key('avatar_worker'),
                  child: PlushAvatar(
                    accentColor: Color(0xFF0D9488),
                    label: '工头',
                    isManager: false,
                    showManagerStar: true,
                    showStatus: false,
                  ),
                ),
              ],
            ),
          ),
        ),
      );
      await tester.pump();
      expect(
        find.descendant(
          of: find.byKey(const Key('avatar_tier1_default')),
          matching: find.byKey(const Key('plush_manager_star_badge')),
        ),
        findsNothing,
      );
      expect(
        find.descendant(
          of: find.byKey(const Key('avatar_tier1_optin')),
          matching: find.byKey(const Key('plush_manager_star_badge')),
        ),
        findsOneWidget,
      );
      expect(
        find.descendant(
          of: find.byKey(const Key('avatar_worker')),
          matching: find.byKey(const Key('plush_manager_star_badge')),
        ),
        findsNothing,
      );
    });

    testWidgets(
      'PhoneBotsTab pins Tier-1 at #1 with star+leaf, renders Foreman below without star + collapsible children, and enforces menu + dual-mode Session Switch',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _HierSpyRpc spy = _HierSpyRpc();
        final WorkspaceState ws = WorkspaceState(
          projects: const <ProjectItem>[
            ProjectItem(
              id: 1,
              name: 'BotFlow',
              managerBotId: 101,
              stages: <ProjectStage>[],
            ),
            ProjectItem(
              id: 2,
              name: 'Release',
              managerBotId: 201,
              stages: <ProjectStage>[],
            ),
          ],
          groups: const <BotGroupItem>[
            BotGroupItem(id: 1, projId: 1, name: '核心研发', sortOrder: 1),
          ],
          bots: <BotItem>[
            // Deliberately place worker/foreman before director in raw list to verify Tier-1 pinning!
            _mkBot(id: 103, name: '核心研发', groupId: 1),
            _mkBot(
              id: 102,
              name: '波次工头',
              groupId: 1,
              orgRole: BotItem.orgRoleForeman,
            ),
            _mkBot(
              id: 104,
              name: '工头分身-1',
              groupId: 1,
              ephemeral: true,
              parentBotId: 102,
            ),
            _mkBot(id: 101, name: '项目总监', groupId: 1, isManager: true),
            _mkBot(
              id: 105,
              name: '直派分身-1',
              groupId: 1,
              ephemeral: true,
              parentBotId: 101,
            ),
            _mkBot(id: 201, name: '发布主控', projId: 2, groupId: 2, isManager: true),
          ],
          selectedProjectId: 1,
          selectedBotId: 101,
        );

        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            ...buildTestFixtureOverrides(rpcClient: spy),
            workspaceProvider.overrideWith(
              (Ref _) => WorkspaceNotifier(ws, rpc: spy),
            ),
            presenceProvider.overrideWith(
              (Ref _) => PresenceNotifier(
                const PresenceState(
                  entries: <int, BotPresenceEntry>{
                    101: BotPresenceEntry(
                      botId: 101,
                      status: BotPresenceStatus.idle,
                      presenceSeq: 1,
                      execDeviceId: 'dev-mac-m4',
                    ),
                    102: BotPresenceEntry(
                      botId: 102,
                      status: BotPresenceStatus.streaming,
                      presenceSeq: 2,
                      execDeviceId: 'dev-mac-m4',
                      canStop: true,
                    ),
                  },
                ),
              ),
            ),
          ],
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: PhoneBotsTab(
                  onOpenBotChat: (_) {},
                  onOpenGroupChat: (_) {},
                  onOpenBotSpace: (_) {},
                ),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        // 1. Slot ordering: Tier-1 (101) pinned above Tier-2 Foreman (102) above Tier-3 worker (103).
        final double yDirector =
            tester.getTopLeft(find.byKey(const Key('bot_row_101'))).dy;
        final double yForeman =
            tester.getTopLeft(find.byKey(const Key('bot_row_102'))).dy;
        final double yWorker =
            tester.getTopLeft(find.byKey(const Key('bot_row_103'))).dy;
        expect(yDirector, lessThan(yForeman));
        expect(yForeman, lessThan(yWorker));

        // 2. Tier-1 is ALWAYS a strict leaf (0 chevron), has 32pt avatar with star badge,
        // petite '一级管理' badge, zero bulky '空闲' pill, and sleek compact row height.
        expect(find.byKey(const Key('phone_tree_foreman_toggle_101')), findsNothing);
        expect(find.byKey(const Key('phone_tree_lead_toggle_101')), findsNothing);
        expect(
          find.descendant(
            of: find.byKey(const Key('bot_row_101')),
            matching: find.byKey(const Key('plush_manager_star_badge')),
          ),
          findsOneWidget,
        );
        expect(
          find.descendant(
            of: find.byKey(const Key('bot_row_101')),
            matching: find.text('一级管理'),
          ),
          findsOneWidget,
        );
        expect(
          find.descendant(
            of: find.byKey(const Key('bot_row_101')),
            matching: find.text('空闲'),
          ),
          findsNothing,
        );
        final PlushAvatar tier1Avatar = tester.widget<PlushAvatar>(
          find.descendant(
            of: find.byKey(const Key('bot_row_101')),
            matching: find.byType(PlushAvatar),
          ),
        );
        expect(tier1Avatar.size, equals(32.0));
        expect(
          tester.getSize(find.byKey(const Key('bot_row_101'))).height,
          lessThanOrEqualTo(56.0),
        );

        // 3. Tier-2 Foreman has manager-style container, petite '二级管理' badge, NO star badge,
        // 44x44 collapsible chevron for its children (103 & 104), and ephemeral shows '临时' + 26pt avatar.
        expect(find.byKey(const Key('foreman_row_container_102')), findsOneWidget);
        expect(
          find.descendant(
            of: find.byKey(const Key('bot_row_102')),
            matching: find.byKey(const Key('plush_manager_star_badge')),
          ),
          findsNothing,
        );
        expect(
          find.descendant(
            of: find.byKey(const Key('bot_row_102')),
            matching: find.text('二级管理'),
          ),
          findsOneWidget,
        );
        expect(
          find.descendant(
            of: find.byKey(const Key('worker_bot_row_104')),
            matching: find.text('临时'),
          ),
          findsOneWidget,
        );
        final PlushAvatar tempAvatar = tester.widget<PlushAvatar>(
          find.descendant(
            of: find.byKey(const Key('worker_bot_row_104')),
            matching: find.byType(PlushAvatar),
          ),
        );
        expect(tempAvatar.size, equals(26.0));
        final Finder foremanToggle =
            find.byKey(const Key('phone_tree_foreman_toggle_102'));
        expect(foremanToggle, findsOneWidget);
        expect(tester.getSize(foremanToggle).width, greaterThanOrEqualTo(44.0));
        expect(tester.getSize(foremanToggle).height, greaterThanOrEqualTo(44.0));
        expect(find.byKey(const Key('worker_bot_row_104')), findsOneWidget);
        await tester.tap(foremanToggle);
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('worker_bot_row_104')), findsNothing);
        // Re-expand Foreman.
        await tester.tap(foremanToggle);
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('worker_bot_row_104')), findsOneWidget);

        // 4. Tier-1 '...' anchored floating popover: compact Desktop-identical width,
        // hides set_manager/toggle_foreman/move_group/hide/delete/lock-banner,
        // keeps edit, switch_session & fork_bot, and verifies 1:1 Desktop icon parity.
        await tester.tap(find.byKey(const Key('bot_more_101')));
        await tester.pumpUiFrames();
        expect(
          tester.getSize(find.byKey(const Key('bot_crud_sheet_101'))).width,
          lessThanOrEqualTo(240.0),
        );
        expect(find.byKey(const Key('bot_crud_edit_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_switch_session_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_fork_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_move_group_101')), findsNothing);
        expect(find.byKey(const Key('bot_crud_set_manager_101')), findsNothing);
        expect(find.byKey(const Key('bot_crud_toggle_foreman_101')), findsNothing);
        expect(find.byKey(const Key('bot_crud_hide_101')), findsNothing);
        expect(find.byKey(const Key('bot_crud_delete_101')), findsNothing);
        expect(find.byKey(const Key('bot_crud_tier1_immutable_hint_101')), findsNothing);
        expect(
          tester
              .widget<BfLinearIcon>(
                find.descendant(
                  of: find.byKey(const Key('bot_crud_pin_101')),
                  matching: find.byType(BfLinearIcon),
                ),
              )
              .kind,
          equals(BfIconKind.pin),
        );
        expect(
          tester
              .widget<BfLinearIcon>(
                find.descendant(
                  of: find.byKey(const Key('bot_crud_pause_101')),
                  matching: find.byType(BfLinearIcon),
                ),
              )
              .kind,
          equals(BfIconKind.pause),
        );
        expect(
          tester
              .widget<BfLinearIcon>(
                find
                    .descendant(
                      of: find.byKey(const Key('bot_crud_switch_session_101')),
                      matching: find.byType(BfLinearIcon),
                    )
                    .first,
              )
              .kind,
          equals(BfIconKind.refresh),
        );

        // Open idle dual-mode Session Switch sheet from Tier-1 menu -> clean mode.
        await tester.tap(find.byKey(const Key('bot_crud_switch_session_101')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('session_switch_sheet_101')), findsOneWidget);
        expect(find.byKey(const Key('session_switch_busy_panel')), findsNothing);
        await tester.tap(find.byKey(const Key('session_switch_mode_clean')));
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('session_switch_confirm_btn')));
        await tester.pumpUiFrames();
        expect(
          spy.calls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.chatHandoffTrigger &&
                (c['params'] as Map<String, Object?>)['bot_id'] == 101 &&
                (c['params'] as Map<String, Object?>)['mode'] == 'clean' &&
                (c['params'] as Map<String, Object?>)['clear_redlines'] == true &&
                (c['params'] as Map<String, Object?>)['force_cancel'] == false,
          ),
          isTrue,
        );

        // 5. Busy Bot (102 Foreman) '...' menu: shows '取消二级管理' (shield) & '从侧栏隐藏' (eyeOff)
        // + busy dual-mode Session Switch (D-5 Option A).
        await tester.tap(find.byKey(const Key('bot_more_102')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_crud_toggle_foreman_102')), findsOneWidget);
        expect(find.text('取消二级管理'), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_set_manager_102')), findsNothing);
        expect(
          tester
              .widget<BfLinearIcon>(
                find.descendant(
                  of: find.byKey(const Key('bot_crud_hide_102')),
                  matching: find.byType(BfLinearIcon),
                ),
              )
              .kind,
          equals(BfIconKind.eyeOff),
        );
        expect(
          tester
              .widget<BfLinearIcon>(
                find.descendant(
                  of: find.byKey(const Key('bot_crud_delete_102')),
                  matching: find.byType(BfLinearIcon),
                ),
              )
              .kind,
          equals(BfIconKind.trash),
        );
        await tester.tap(find.byKey(const Key('bot_crud_switch_session_102')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('session_switch_busy_panel')), findsOneWidget);
        expect(find.byKey(const Key('session_switch_busy_defer')), findsOneWidget);
        expect(find.byKey(const Key('session_switch_busy_force')), findsOneWidget);
        await tester.tap(find.byKey(const Key('session_switch_busy_force')));
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('session_switch_confirm_btn')));
        await tester.pumpUiFrames();
        expect(
          spy.calls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.chatHandoffTrigger &&
                (c['params'] as Map<String, Object?>)['bot_id'] == 102 &&
                (c['params'] as Map<String, Object?>)['mode'] == 'handoff' &&
                (c['params'] as Map<String, Object?>)['force_cancel'] == true &&
                (c['params'] as Map<String, Object?>)['defer_after_turn'] == false,
          ),
          isTrue,
        );

        // 6. Active temp clone (104) '...' menu: has '更换 Session', '归档收缩' (archive), NEVER '设为工头'.
        await tester.tap(find.byKey(const Key('bot_more_104')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_crud_switch_session_104')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_retire_worker_104')), findsOneWidget);
        expect(
          tester
              .widget<BfLinearIcon>(
                find.descendant(
                  of: find.byKey(const Key('bot_crud_retire_worker_104')),
                  matching: find.byType(BfLinearIcon),
                ),
              )
              .kind,
          equals(BfIconKind.archive),
        );
        expect(find.byKey(const Key('bot_crud_toggle_foreman_104')), findsNothing);
        expect(find.byKey(const Key('bot_crud_set_manager_104')), findsNothing);
        Navigator.of(tester.element(find.byKey(const Key('bot_crud_sheet_104')))).pop();
        await tester.pumpUiFrames();
      },
    );
  });

  group('Slice 3 Bonus Polish: Topbar Fused Project Capsule on 360dp', () {
    testWidgets('renders "BotFlow" completely without truncation or RenderFlex overflow at 360dp', (
      WidgetTester tester,
    ) async {
      tester.view.physicalSize = const Size(360, 780);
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
            home: Scaffold(
              body: PhoneTopBar(
                tabIndex: 0,
                projectTitle: 'BotFlow',
                todoCount: 1,
                selectedTodoCount: 0,
                onOpenDrawer: () {},
                onToggleProjectPopover: () {},
                onTapBell: () {},
                onToggleQuickAddPopover: () {},
                onBatchApprove: () {},
              ),
            ),
          ),
        ),
      );
      await tester.pumpUiFrames();
      expect(tester.takeException(), isNull);

      final Finder titleFinder = find.descendant(
        of: find.byKey(const Key('topbar_fused_capsule')),
        matching: find.text('BotFlow'),
      );
      expect(titleFinder, findsOneWidget);
      final Text titleWidget = tester.widget<Text>(titleFinder);
      final Size renderedSize = tester.getSize(titleFinder);
      final TextPainter tp = TextPainter(
        text: TextSpan(text: 'BotFlow', style: titleWidget.style),
        maxLines: 1,
        textDirection: TextDirection.ltr,
      )..layout();
      final double naturalWidth = tp.width;
      tp.dispose();
      // Rendered box width must fit full "BotFlow" width without ellipsis truncation!
      expect(renderedSize.width, greaterThanOrEqualTo(naturalWidth - 0.5));

      // Also verify an extra-long title safely ellipsizes with 0 RenderFlex overflow at 360dp.
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: Scaffold(
              body: PhoneTopBar(
                tabIndex: 0,
                projectTitle: 'BotFlow 超长跨端协作项目名称防溢出测试',
                todoCount: 2,
                selectedTodoCount: 0,
                onOpenDrawer: () {},
                onToggleProjectPopover: () {},
                onTapBell: () {},
                onToggleQuickAddPopover: () {},
                onBatchApprove: () {},
              ),
            ),
          ),
        ),
      );
      await tester.pumpUiFrames();
      expect(tester.takeException(), isNull);
    });
  });

  group('BF-626 Mobile Tier-3 parent_bot_uid Nesting & Move Submenu Parity', () {
    test(
      'updateBot parentBotUid RPC + setBotOrgRole cleanup + push clear + ProjectBotHierarchy precedence',
      () async {
        final _HierSpyRpc spy = _HierSpyRpc();
        const ProjectItem proj = ProjectItem(
          id: 1,
          name: 'BotFlow',
          managerBotId: 101,
          stages: <ProjectStage>[],
        );
        final WorkspaceNotifier notifier = WorkspaceNotifier(
          WorkspaceState(
            projects: const <ProjectItem>[proj],
            groups: const <BotGroupItem>[
              BotGroupItem(id: 11, projId: 1, name: '研发组', sortOrder: 1),
              BotGroupItem(id: 12, projId: 1, name: '测试组', sortOrder: 2),
            ],
            bots: <BotItem>[
              _mkBot(id: 101, name: '一级项目管理', groupId: 0, isManager: true, botUid: 'uid-dir'),
              _mkBot(
                id: 102,
                name: '研发工头',
                groupId: 11,
                orgRole: BotItem.orgRoleForeman,
                botUid: 'uid-f1',
              ),
              _mkBot(
                id: 103,
                name: '测试工头',
                groupId: 12,
                orgRole: BotItem.orgRoleForeman,
                botUid: 'uid-f2',
              ),
              _mkBot(
                id: 104,
                name: '后端研发',
                groupId: 11,
                botUid: 'uid-w1',
              ),
              _mkBot(
                id: 105,
                name: '独立顾问',
                groupId: 0,
                botUid: 'uid-w2',
              ),
              _mkBot(
                id: 106,
                name: '临时工-1',
                groupId: 11,
                ephemeral: true,
                parentBotId: 102,
                parentBotUid: 'uid-f1',
                botUid: 'uid-t1',
              ),
            ],
            selectedProjectId: 1,
            selectedBotId: 101,
          ),
          rpc: spy,
        );

        // 1. Initial precedence: 104 matches f1 via legacy groupId=11; 105 stays direct under project.
        final ProjectBotHierarchy h0 = ProjectBotHierarchy.build(
          proj: proj,
          projBots: notifier.snapshotState.botsForActiveProject,
        );
        expect(h0.foremanWorkers[102]!.map((BotItem b) => b.id), equals(<int>[104]));
        expect(h0.foremanWorkers[103], isEmpty);
        expect(h0.tier3PermanentWorkers.map((BotItem b) => b.id), equals(<int>[105]));

        // 2. Explicit parentBotUid overrides legacy groupId (104 assigned to f2 despite groupId=11).
        expect(
          await notifier.updateBot(botId: 104, parentBotUid: 'uid-f2'),
          isTrue,
        );
        expect(spy.calls.last['linkId'], equals(BfRpcIds.chatBotUpdate));
        expect(
          (spy.calls.last['params']! as Map<String, Object?>)['parent_bot_uid'],
          equals('uid-f2'),
        );
        expect(notifier.snapshotState.botById(104)!.parentBotUid, equals('uid-f2'));
        expect(notifier.snapshotState.botById(104)!.parentBotId, equals(103));
        final ProjectBotHierarchy h1 = ProjectBotHierarchy.build(
          proj: proj,
          projBots: notifier.snapshotState.botsForActiveProject,
        );
        expect(h1.foremanWorkers[102], isEmpty);
        expect(h1.foremanWorkers[103]!.map((BotItem b) => b.id), equals(<int>[104]));

        // 3. Promoting a nested worker to foreman clears its own parentBotUid & parentBotId.
        expect(
          await notifier.updateBot(botId: 105, parentBotUid: 'uid-f1'),
          isTrue,
        );
        expect(notifier.snapshotState.botById(105)!.parentBotUid, equals('uid-f1'));
        expect(await notifier.setBotOrgRole(105, BotItem.orgRoleForeman), isTrue);
        expect(notifier.snapshotState.botById(105)!.isForeman, isTrue);
        expect(notifier.snapshotState.botById(105)!.parentBotUid, isEmpty);
        expect(notifier.snapshotState.botById(105)!.parentBotId, isNull);

        // 4. Demoting a foreman clears permanent children's parentBotUid (keeps ephemeral intact).
        expect(await notifier.setBotOrgRole(103, BotItem.orgRoleWorker), isTrue);
        expect(notifier.snapshotState.botById(103)!.isForeman, isFalse);
        expect(notifier.snapshotState.botById(104)!.parentBotUid, isEmpty);
        expect(notifier.snapshotState.botById(104)!.parentBotId, isNull);

        expect(await notifier.setBotOrgRole(102, BotItem.orgRoleWorker), isTrue);
        expect(notifier.snapshotState.botById(106)!.parentBotUid, equals('uid-f1'));

        // 5. Push update with empty parent_bot_uid & group_id=0 clears both cleanly.
        expect(
          notifier.applyBotUpdatedPush(const <String, Object?>{
            'bot_id': 104,
            'parent_bot_uid': '',
            'group_id': 0,
          }),
          isTrue,
        );
        expect(notifier.snapshotState.botById(104)!.parentBotUid, isEmpty);
        expect(notifier.snapshotState.botById(104)!.parentBotId, isNull);
        expect(notifier.snapshotState.botById(104)!.groupId, equals(0));
      },
    );

    testWidgets(
      'PhoneBotsTab nests Tier-3 Bot under Foreman collapsible drawer and supports ... -> 移至 -> 归属：Foreman / 项目直属',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _HierSpyRpc spy = _HierSpyRpc();
        final WorkspaceState ws = WorkspaceState(
          projects: const <ProjectItem>[
            ProjectItem(
              id: 1,
              name: 'BotFlow',
              managerBotId: 101,
              stages: <ProjectStage>[],
            ),
          ],
          groups: const <BotGroupItem>[
            BotGroupItem(id: 21, projId: 1, name: '研发组', sortOrder: 1),
          ],
          bots: <BotItem>[
            _mkBot(
              id: 101,
              name: '一级项目管理',
              groupId: 0,
              isManager: true,
              botUid: 'uid-dir',
            ),
            _mkBot(
              id: 102,
              name: '波次工头',
              groupId: 0,
              orgRole: BotItem.orgRoleForeman,
              botUid: 'uid-foreman-1',
            ),
            _mkBot(
              id: 103,
              name: '已归属后端',
              groupId: 0,
              botUid: 'uid-worker-nested',
              parentBotUid: 'uid-foreman-1',
            ),
            _mkBot(
              id: 104,
              name: '直属设计师',
              groupId: 21,
              botUid: 'uid-worker-direct',
            ),
          ],
          selectedProjectId: 1,
          selectedBotId: 101,
        );

        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            ...buildTestFixtureOverrides(rpcClient: spy),
            workspaceProvider.overrideWith(
              (Ref _) => WorkspaceNotifier(ws, rpc: spy),
            ),
          ],
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: PhoneBotsTab(
                  onOpenBotChat: (_) {},
                  onOpenGroupChat: (_) {},
                  onOpenBotSpace: (_) {},
                ),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        // 1. Bot 103 (parentBotUid == 'uid-foreman-1') is nested inside Foreman 102's drawer,
        //    while Bot 104 (groupId=21, parentBotUid='') stays outside as a direct Tier-3 Bot.
        expect(find.byKey(const Key('phone_tree_foreman_toggle_102')), findsOneWidget);
        expect(find.byKey(const Key('bot_row_103')), findsOneWidget);
        expect(find.byKey(const Key('bot_row_104')), findsOneWidget);

        await tester.tap(find.byKey(const Key('phone_tree_foreman_toggle_102')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_row_103')), findsNothing);
        expect(find.byKey(const Key('bot_row_104')), findsOneWidget);

        // Re-expand Foreman 102.
        await tester.tap(find.byKey(const Key('phone_tree_foreman_toggle_102')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_row_103')), findsOneWidget);

        // 2. Tap '...' -> '移至' -> '归属：波次工头' on Bot 104.
        await tester.tap(find.byKey(const Key('bot_more_104')));
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('bot_crud_move_group_104')));
        await tester.pumpUiFrames();

        expect(find.byKey(const Key('move_to_foreman_102')), findsOneWidget);
        expect(find.text('归属：波次工头'), findsOneWidget);
        expect(find.byKey(const Key('move_to_project_direct')), findsOneWidget);
        expect(find.text('项目直属'), findsOneWidget);
        // Currently direct -> '项目直属' has checkmark, Foreman 102 does not.
        expect(
          find.descendant(
            of: find.byKey(const Key('move_to_project_direct')),
            matching: find.byWidgetPredicate(
              (Widget w) => w is BfLinearIcon && w.kind == BfIconKind.check,
            ),
          ),
          findsOneWidget,
        );
        expect(
          find.descendant(
            of: find.byKey(const Key('move_to_foreman_102')),
            matching: find.byWidgetPredicate(
              (Widget w) => w is BfLinearIcon && w.kind == BfIconKind.check,
            ),
          ),
          findsNothing,
        );

        await tester.tap(find.byKey(const Key('move_to_foreman_102')));
        await tester.pumpUiFrames();

        expect(
          spy.calls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.chatBotUpdate &&
                (c['params']! as Map<String, Object?>)['bot_id'] == 104 &&
                (c['params']! as Map<String, Object?>)['parent_bot_uid'] ==
                    'uid-foreman-1',
          ),
          isTrue,
        );
        expect(
          container.read(workspaceProvider).botById(104)!.parentBotUid,
          equals('uid-foreman-1'),
        );

        // Collapse Foreman 102 -> BOTH Bot 103 and newly assigned Bot 104 fold inside!
        await tester.tap(find.byKey(const Key('phone_tree_foreman_toggle_102')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_row_103')), findsNothing);
        expect(find.byKey(const Key('bot_row_104')), findsNothing);

        // Re-expand Foreman 102.
        await tester.tap(find.byKey(const Key('phone_tree_foreman_toggle_102')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_row_104')), findsOneWidget);

        // 3. Re-open Bot 104 '...' -> '移至' -> verify checkmark on '归属：波次工头', then tap '项目直属'.
        await tester.tap(find.byKey(const Key('bot_more_104')));
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('bot_crud_move_group_104')));
        await tester.pumpUiFrames();
        expect(
          find.descendant(
            of: find.byKey(const Key('move_to_foreman_102')),
            matching: find.byWidgetPredicate(
              (Widget w) => w is BfLinearIcon && w.kind == BfIconKind.check,
            ),
          ),
          findsOneWidget,
        );
        expect(
          find.descendant(
            of: find.byKey(const Key('move_to_project_direct')),
            matching: find.byWidgetPredicate(
              (Widget w) => w is BfLinearIcon && w.kind == BfIconKind.check,
            ),
          ),
          findsNothing,
        );

        await tester.tap(find.byKey(const Key('move_to_project_direct')));
        await tester.pumpUiFrames();

        expect(
          spy.calls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.chatBotUpdate &&
                (c['params']! as Map<String, Object?>)['bot_id'] == 104 &&
                (c['params']! as Map<String, Object?>)['parent_bot_uid'] == '' &&
                (c['params']! as Map<String, Object?>)['group_id'] == 0,
          ),
          isTrue,
        );
        expect(
          container.read(workspaceProvider).botById(104)!.parentBotUid,
          isEmpty,
        );
        expect(
          container.read(workspaceProvider).botById(104)!.groupId,
          equals(0),
        );

        // Collapsing Foreman 102 hides 103 but keeps detached 104 visible under project!
        await tester.tap(find.byKey(const Key('phone_tree_foreman_toggle_102')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_row_103')), findsNothing);
        expect(find.byKey(const Key('bot_row_104')), findsOneWidget);

        // 4. Foreman 102's own '移至' submenu hides Foreman assignment rows (only shows groups).
        await tester.tap(find.byKey(const Key('bot_more_102')));
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('bot_crud_move_group_102')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('move_to_foreman_102')), findsNothing);
        expect(find.byKey(const Key('move_to_project_direct')), findsNothing);
        expect(find.byKey(const Key('move_to_group_0')), findsOneWidget);
      },
    );
  });
}

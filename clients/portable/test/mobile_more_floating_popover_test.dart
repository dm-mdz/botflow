// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';

import 'support/test_fixtures.dart';

class _PopoverSpyRpc implements PortableRpcClient {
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
    if (linkId == BfRpcIds.chatBotCreate) {
      return const <String, Object?>{
        'ok': true,
        'id': 901,
        'bot_id': 901,
        'dm_conv_id': 901,
      };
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

WorkspaceState _buildPopoverWorkspace() {
  return const WorkspaceState(
    projects: <ProjectItem>[
      ProjectItem(
        id: 1,
        name: 'BotFlow',
        stages: <ProjectStage>[],
        managerBotId: 101,
      ),
    ],
    groups: <BotGroupItem>[
      BotGroupItem(id: 21, projId: 1, name: '研发组', sortOrder: 1),
      BotGroupItem(id: 22, projId: 1, name: '测试组', sortOrder: 2),
    ],
    bots: <BotItem>[
      BotItem(
        id: 101,
        projId: 1,
        groupId: 0,
        name: '总监·mac',
        roleTitle: '一级项目管理',
        vendorId: 'agy',
        modelId: 'gemini-3-pro',
        permMode: 'default',
        execDeviceId: 'dev-win',
        bindEpoch: 1,
        accentColorValue: 0xFF3B82F6,
        isManager: true,
        dmConvId: 501,
      ),
      BotItem(
        id: 102,
        projId: 1,
        groupId: 21,
        name: '核心C研发',
        roleTitle: '研发',
        vendorId: 'agy',
        modelId: 'claude-sonnet',
        permMode: 'default',
        execDeviceId: 'dev-win',
        bindEpoch: 1,
        accentColorValue: 0xFF10B981,
        orgRole: BotItem.orgRoleForeman,
        dmConvId: 502,
      ),
      BotItem(
        id: 103,
        projId: 1,
        groupId: 21,
        name: '架构师',
        roleTitle: '架构',
        vendorId: 'agy',
        modelId: 'gemini-3-pro',
        permMode: 'default',
        execDeviceId: 'dev-win',
        bindEpoch: 1,
        accentColorValue: 0xFF8B5CF6,
        orgRole: BotItem.orgRoleWorker,
        dmConvId: 503,
      ),
      BotItem(
        id: 104,
        projId: 1,
        groupId: 21,
        name: '临时工·1',
        roleTitle: '弹性临时工',
        vendorId: 'agy',
        modelId: 'gemini-3-flash',
        permMode: 'default',
        execDeviceId: 'dev-win',
        bindEpoch: 1,
        accentColorValue: 0xFFF59E0B,
        ephemeral: true,
        parentBotId: 103,
        dmConvId: 504,
      ),
      BotItem(
        id: 105,
        projId: 1,
        groupId: 22,
        name: '底部Bot·A',
        roleTitle: 'QA',
        vendorId: 'agy',
        modelId: 'gemini-3-flash',
        permMode: 'default',
        execDeviceId: 'dev-win',
        bindEpoch: 1,
        accentColorValue: 0xFF06B6D4,
        orgRole: BotItem.orgRoleWorker,
        dmConvId: 505,
      ),
      BotItem(
        id: 106,
        projId: 1,
        groupId: 22,
        name: '底部Bot·B',
        roleTitle: 'QA',
        vendorId: 'agy',
        modelId: 'gemini-3-flash',
        permMode: 'default',
        execDeviceId: 'dev-win',
        bindEpoch: 1,
        accentColorValue: 0xFFEC4899,
        orgRole: BotItem.orgRoleWorker,
        dmConvId: 506,
      ),
      BotItem(
        id: 107,
        projId: 1,
        groupId: 22,
        name: '底部Bot·C',
        roleTitle: 'QA',
        vendorId: 'agy',
        modelId: 'gemini-3-flash',
        permMode: 'default',
        execDeviceId: 'dev-win',
        bindEpoch: 1,
        accentColorValue: 0xFF6366F1,
        orgRole: BotItem.orgRoleWorker,
        dmConvId: 507,
      ),
    ],
    conversations: <ConversationItem>[
      ConversationItem(
        id: 501,
        projId: 1,
        title: '总监·mac',
        isGroup: false,
        kind: 'dm_human',
        memberBotIds: <int>[101],
      ),
      ConversationItem(
        id: 502,
        projId: 1,
        title: '核心C研发',
        isGroup: false,
        kind: 'dm_human',
        memberBotIds: <int>[102],
      ),
      ConversationItem(
        id: 503,
        projId: 1,
        title: '架构师',
        isGroup: false,
        kind: 'dm_human',
        memberBotIds: <int>[103],
      ),
      ConversationItem(
        id: 504,
        projId: 1,
        title: '临时工·1',
        isGroup: false,
        kind: 'dm_human',
        memberBotIds: <int>[104],
      ),
      ConversationItem(
        id: 505,
        projId: 1,
        title: '底部Bot·A',
        isGroup: false,
        kind: 'dm_human',
        memberBotIds: <int>[105],
      ),
      ConversationItem(
        id: 506,
        projId: 1,
        title: '底部Bot·B',
        isGroup: false,
        kind: 'dm_human',
        memberBotIds: <int>[106],
      ),
      ConversationItem(
        id: 507,
        projId: 1,
        title: '底部Bot·C',
        isGroup: false,
        kind: 'dm_human',
        memberBotIds: <int>[107],
      ),
    ],
    selectedProjectId: 1,
    selectedBotId: 101,
    selectedConvId: 501,
  );
}

void main() {
  group('Mobile Bot ... Anchored Floating Popover (Desktop 1:1 Parity)', () {
    testWidgets(
      'opens compact floating popover anchored near clicked ... button, dismisses on outside tap, and aligns Tier-1 Director left of Tier-3 workers',
      (WidgetTester tester) async {
        const Size viewport = Size(390, 844);
        tester.view.physicalSize = viewport;
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _PopoverSpyRpc spy = _PopoverSpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            ...buildTestFixtureOverrides(rpcClient: spy),
            workspaceProvider.overrideWith(
              (Ref _) => WorkspaceNotifier(_buildPopoverWorkspace(), rpc: spy),
            ),
          ],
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

        // Hierarchy visual alignment: Tier-1 Director avatar sits strictly left of Tier-3 Bot avatar.
        final double directorAvatarX = tester
            .getTopLeft(
              find.descendant(
                of: find.byKey(const Key('bot_row_101')),
                matching: find.byType(PlushAvatar),
              ),
            )
            .dx;
        final double tier3AvatarX = tester
            .getTopLeft(
              find.descendant(
                of: find.byKey(const Key('bot_row_103')),
                matching: find.byType(PlushAvatar),
              ),
            )
            .dx;
        expect(directorAvatarX, lessThan(tier3AvatarX));

        // 1. Open Tier-1 Director '...' popover.
        final Finder more101 = find.byKey(const Key('bot_more_101'));
        final Rect btnRect101 = tester.getRect(more101);
        await tester.tap(more101);
        await tester.pumpUiFrames();

        final Finder popover101 = find.byKey(const Key('bot_crud_sheet_101'));
        expect(popover101, findsOneWidget);
        final Rect popRect101 = tester.getRect(popover101);

        // Compact floating popover (NOT full-width bottom sheet, NO Divider widgets).
        expect(popRect101.width, lessThanOrEqualTo(240.0));
        expect(popRect101.width, greaterThanOrEqualTo(190.0));
        expect(
          find.descendant(of: popover101, matching: find.byType(Divider)),
          findsNothing,
        );
        // Anchored near right edge of clicked '...' button & strictly inside viewport bounds.
        expect(
          (popRect101.right - btnRect101.right).abs(),
          lessThanOrEqualTo(16.0),
        );
        expect(popRect101.left, greaterThanOrEqualTo(12.0));
        expect(popRect101.right, lessThanOrEqualTo(viewport.width - 12.0));
        expect(popRect101.top, greaterThanOrEqualTo(0.0));
        expect(popRect101.bottom, lessThanOrEqualTo(viewport.height - 12.0));

        // Desktop Panel [2] 1:1 parity for Tier-1 Director:
        expect(find.byKey(const Key('bot_crud_detail_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_pin_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_move_group_101')), findsNothing);
        expect(find.byKey(const Key('bot_crud_mark_read_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_new_group_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_edit_101')), findsOneWidget);
        expect(
          find.byKey(const Key('bot_crud_switch_session_101')),
          findsOneWidget,
        );
        expect(find.byKey(const Key('bot_crud_fork_101')), findsOneWidget);
        expect(
          find.byKey(const Key('bot_crud_spawn_worker_101')),
          findsOneWidget,
        );
        expect(find.byKey(const Key('bot_crud_pause_101')), findsOneWidget);
        expect(
          find.byKey(const Key('bot_crud_toggle_foreman_101')),
          findsNothing,
        );
        expect(
          find.byKey(const Key('bot_crud_copy_conv_id_101')),
          findsOneWidget,
        );
        expect(find.byKey(const Key('bot_crud_hide_101')), findsNothing);
        expect(find.byKey(const Key('bot_crud_delete_101')), findsNothing);
        expect(
          find.byKey(const Key('bot_crud_tier1_immutable_hint_101')),
          findsNothing,
        );

        // Tap outside dismisses the floating popover cleanly.
        await tester.tapAt(const Offset(16, 16));
        await tester.pumpUiFrames();
        expect(popover101, findsNothing);
      },
    );

    testWidgets(
      'non-Director Bot supports 1:1 Desktop actions (分叉 Bot RPC, inline 移至分组 popover, 设为二级管理, 隐藏, 删除) and flips upward inside viewport for bottom-row items',
      (WidgetTester tester) async {
        const Size viewport = Size(390, 844);
        tester.view.physicalSize = viewport;
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _PopoverSpyRpc spy = _PopoverSpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            ...buildTestFixtureOverrides(rpcClient: spy),
            workspaceProvider.overrideWith(
              (Ref _) => WorkspaceNotifier(_buildPopoverWorkspace(), rpc: spy),
            ),
          ],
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

        // 1. Open Bot 103 ('架构师') floating popover -> verify Desktop Panel [4] 1:1 items & icons.
        await tester.tap(find.byKey(const Key('bot_more_103')));
        await tester.pumpUiFrames();

        final Finder popover103 = find.byKey(const Key('bot_crud_sheet_103'));
        expect(popover103, findsOneWidget);
        expect(
          find.byKey(const Key('bot_crud_move_group_103')),
          findsOneWidget,
        );
        expect(find.byKey(const Key('bot_crud_fork_103')), findsOneWidget);
        expect(
          find.byKey(const Key('bot_crud_toggle_foreman_103')),
          findsOneWidget,
        );
        expect(find.text('设为二级管理'), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_hide_103')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_delete_103')), findsOneWidget);
        expect(find.text('删除'), findsOneWidget);

        // Tap '移至' -> switches inline inside SAME compact floating popover (no modal bottom sheet).
        await tester.tap(find.byKey(const Key('bot_crud_move_group_103')));
        await tester.pumpUiFrames();
        expect(
          find.byKey(const Key('bot_move_group_sheet_103')),
          findsOneWidget,
        );
        expect(tester.getSize(popover103).width, lessThanOrEqualTo(240.0));
        expect(find.byKey(const Key('move_to_group_0')), findsOneWidget);
        expect(find.byKey(const Key('move_to_group_22')), findsOneWidget);
        expect(
          find.byKey(const Key('bot_crud_move_new_group_103')),
          findsOneWidget,
        );

        await tester.tap(find.byKey(const Key('move_to_group_22')));
        await tester.pumpUiFrames();
        expect(
          spy.calls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.chatBotUpdate &&
                (c['params'] as Map<String, Object?>)['bot_id'] == 103 &&
                (c['params'] as Map<String, Object?>)['group_id'] == 22,
          ),
          isTrue,
        );

        // 2. Re-open Bot 103 popover -> tap '分叉 Bot' -> sends chat.bot.create with fork_from_bot_id.
        await tester.tap(find.byKey(const Key('bot_more_103')));
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('bot_crud_fork_103')));
        await tester.pumpUiFrames();
        expect(
          spy.calls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.chatBotCreate &&
                (c['params'] as Map<String, Object?>)['fork_from_bot_id'] ==
                    103 &&
                (c['params'] as Map<String, Object?>)['name'] == '架构师（分叉）',
          ),
          isTrue,
        );

        // 3. Bottom-row item (Bot 107) -> floating popover flips cleanly upward & stays inside viewport.
        final Finder more107 = find.byKey(const Key('bot_more_107'));
        await tester.scrollUntilVisible(
          more107,
          120.0,
          scrollable: find
              .descendant(
                of: find.byKey(const Key('bots_tab_list')),
                matching: find.byType(Scrollable),
              )
              .first,
        );
        await tester.pumpUiFrames();
        final Rect btnRect107 = tester.getRect(more107);
        await tester.tap(more107);
        await tester.pumpUiFrames();

        final Finder popover107 = find.byKey(const Key('bot_crud_sheet_107'));
        expect(popover107, findsOneWidget);
        final Rect popRect107 = tester.getRect(popover107);
        expect(popRect107.width, lessThanOrEqualTo(240.0));
        expect(popRect107.left, greaterThanOrEqualTo(12.0));
        expect(popRect107.right, lessThanOrEqualTo(viewport.width - 12.0));
        expect(popRect107.top, greaterThanOrEqualTo(0.0));
        expect(popRect107.bottom, lessThanOrEqualTo(viewport.height - 12.0));
        if (btnRect107.bottom > viewport.height * 0.55) {
          expect(popRect107.top, lessThan(btnRect107.top));
        }

        // Dismiss cleanly.
        await tester.tapAt(const Offset(16, 16));
        await tester.pumpUiFrames();
        expect(popover107, findsNothing);
      },
    );

    testWidgets(
      'ephemeral temp worker (104) floating popover shows 归档收缩 + 删除 and hides 派生临时分身 / 设为二级管理',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _PopoverSpyRpc spy = _PopoverSpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            ...buildTestFixtureOverrides(rpcClient: spy),
            workspaceProvider.overrideWith(
              (Ref _) => WorkspaceNotifier(_buildPopoverWorkspace(), rpc: spy),
            ),
          ],
        );
        addTearDown(container.dispose);
        container.read(phoneTabIndexProvider.notifier).state = 0;

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.dark),
              home: const PhoneShell(),
            ),
          ),
        );
        await tester.pumpUiFrames();

        await tester.tap(find.byKey(const Key('bot_more_104')));
        await tester.pumpUiFrames();

        final Finder popover104 = find.byKey(const Key('bot_crud_sheet_104'));
        expect(popover104, findsOneWidget);
        expect(tester.getSize(popover104).width, lessThanOrEqualTo(240.0));
        expect(
          find.byKey(const Key('bot_crud_retire_worker_104')),
          findsOneWidget,
        );
        expect(find.byKey(const Key('bot_crud_delete_104')), findsOneWidget);
        expect(
          find.byKey(const Key('bot_crud_spawn_worker_104')),
          findsNothing,
        );
        expect(
          find.byKey(const Key('bot_crud_toggle_foreman_104')),
          findsNothing,
        );
        expect(find.byKey(const Key('bot_crud_hide_104')), findsNothing);
      },
    );
  });
}

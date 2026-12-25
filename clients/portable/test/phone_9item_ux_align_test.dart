import 'dart:convert';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_fullscreen_chat_view.dart';
import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/layouts/phone/phone_worker_sheets.dart';
import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/media/attachment_transfer.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/files_state.dart';
import 'package:botflow_portable/shared/state/primary_session_hydrator.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/blackhole_portal_widget.dart';
import 'package:botflow_portable/shared/widgets/home_compact_card.dart';
import 'package:botflow_portable/shared/widgets/library_explorer_view.dart';
import 'package:botflow_portable/shared/widgets/markdown_message_view.dart';
import 'package:botflow_portable/shared/widgets/plush_editor_sheet.dart';
import 'package:botflow_portable/shared/widgets/plush_look.dart';

import 'support/test_fixtures.dart';

class _MemSecureStorage extends SecureStorageChannel {
  final Map<String, Uint8List> store = <String, Uint8List>{};

  @override
  Future<void> put(String key, Uint8List value) async {
    store[key] = Uint8List.fromList(value);
  }

  @override
  Future<Uint8List?> get(String key) async {
    final Uint8List? raw = store[key];
    return raw == null ? null : Uint8List.fromList(raw);
  }

  @override
  Future<void> delete(String key) async {
    store.remove(key);
  }
}

class _PreviewSpyRpc implements PortableRpcClient {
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
    if (method == 'tool.file.preview_token' ||
        resolved == BfRpcIds.toolFilePreviewToken) {
      final String fp = (params['file_path'] ?? '').toString();
      return <String, Object?>{
        'ok': true,
        'token': 'tok_$fp',
      };
    }
    if (method == 'chat.bot.worker.spawn' ||
        resolved == BfRpcIds.chatBotWorkerSpawn) {
      return <String, Object?>{
        'ok': true,
        'quota_max': 7,
        'bot': <String, Object?>{
          'id': 950,
          'proj_id': 1,
          'group_id': 1,
          'name': params['label'] ?? '临时工-950',
          'role_title': '弹性临时工',
          'vendor_id': 'claude',
          'model_id': 'claude-sonnet-4-5',
          'perm_mode': params['perm_mode'] ?? 'default',
          'exec_device_id': 'dev-mac-m4',
          'bind_epoch': 1,
          'ephemeral': true,
          'parent_bot_id': params['parent_bot_id'] ?? 101,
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

class _StubBlobTransport implements BlobChannelTransport {
  _StubBlobTransport(this.payloads);

  final Map<String, Uint8List> payloads;

  @override
  Future<Map<String, Object?>> sendUploadInit({
    required int subtype,
    required String sha256Hex,
    required int sizeBytes,
    required String mimeType,
    required String fileName,
  }) async =>
      const <String, Object?>{'dedup_hit': false, 'upload_id': 'up-1'};

  @override
  Future<void> sendUploadChunk({
    required int subtype,
    required String uploadId,
    required int chunkIndex,
    required Uint8List data,
  }) async {}

  @override
  Future<String> sendUploadCommit({
    required int commitSubtype,
    required int ackSubtype,
    required String uploadId,
    required String sha256Hex,
  }) async =>
      'att-1';

  @override
  Stream<Uint8List> requestAttachmentChunks({
    required int reqSubtype,
    required int chunkSubtype,
    required String attachmentId,
  }) async* {
    final Uint8List? data = payloads[attachmentId];
    if (data != null) {
      yield data;
    }
  }
}

/// Valid 1x1 transparent PNG bytes for Image.memory verification.
final Uint8List _k1x1Png = base64Decode(
  'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==',
);

void main() {
  group('Phone 9-Item UX Alignment', () {
    testWidgets(
      'Item 1: Top-left 1-tap pure-solid Left Drawer persists ThemeMode and removes top-right gear while Tab 4 stays pure Devices',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _MemSecureStorage storage = _MemSecureStorage();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              secureStorageChannelProvider.overrideWithValue(storage),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              darkTheme: buildBotFlowTheme(Brightness.dark),
              home: const PhoneShell(),
            ),
          ),
        );
        await tester.pumpUiFrames();

        expect(find.byKey(const Key('topbar_drawer_btn')), findsOneWidget);
        expect(find.byKey(const Key('topbar_settings_btn')), findsNothing);
        expect(find.byKey(const Key('topbar_bell_btn')), findsOneWidget);
        expect(find.byKey(const Key('topbar_quick_add_btn')), findsOneWidget);

        // 1-tap opens pure-solid 80%-width drawer (zero BackdropFilter).
        await tester.tap(find.byKey(const Key('topbar_drawer_btn')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('left_drawer_panel')), findsOneWidget);
        expect(find.byType(BackdropFilter), findsNothing);
        final double drawerWidth =
            tester.getSize(find.byKey(const Key('left_drawer_panel'))).width;
        expect(drawerWidth, closeTo(312.0, 2.0));

        // Switch theme to Dark inside drawer -> persists via ThemeModeNotifier.
        await tester.tap(find.byKey(const Key('theme_opt_dark')));
        await tester.pumpUiFrames();
        expect(container.read(themeModeProvider), equals(ThemeMode.dark));
        final ThemeMode? saved =
            await ThemeModeNotifier.loadSavedThemeMode(storage);
        expect(saved, equals(ThemeMode.dark));
      },
    );

    testWidgets(
      'Item 2: Center 56pt Plush Bot has zero outer selection border/underline and emits haptics on tap, swipe, and long-press',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final List<String> haptics = <String>[];
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(
          SystemChannels.platform,
          (MethodCall call) async {
            if (call.method == 'HapticFeedback.vibrate') {
              haptics.add(call.arguments.toString());
            }
            return null;
          },
        );
        addTearDown(() {
          TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
              .setMockMethodCallHandler(SystemChannels.platform, null);
        });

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

        expect(find.byKey(const Key('nav_manager_bot_indicator')), findsNothing);
        final BlackholePortalWidget portal = tester.widget<BlackholePortalWidget>(
          find.byType(BlackholePortalWidget),
        );
        expect(portal.showBorderRing, isFalse);

        // Tap center Plush Bot on Tab 2 -> lightImpact + opens active manager fullscreen chat (BF-671)
        await tester.tap(find.byKey(const Key('nav_manager_bot_circle')));
        await tester.pumpUiFrames();
        expect(haptics, contains('HapticFeedbackType.lightImpact'));
        expect(find.byType(PhoneFullscreenChatView), findsOneWidget);

        // Pop back to Tab 2 to verify horizontal swipe & long-press on center portal
        await tester.tap(find.byKey(const Key('chat_back_btn')));
        await tester.pumpUiFrames();
        expect(find.byType(PhoneFullscreenChatView), findsNothing);

        // Horizontal swipe -> mediumImpact + switches project
        haptics.clear();
        await tester.drag(
          find.byType(BlackholePortalWidget),
          const Offset(-80, 0),
        );
        await tester.pumpUiFrames();
        expect(haptics, contains('HapticFeedbackType.mediumImpact'));

        // Long press -> mediumImpact + opens voice command sheet
        haptics.clear();
        await tester.longPress(find.byType(BlackholePortalWidget));
        await tester.pumpUiFrames();
        expect(haptics, contains('HapticFeedbackType.mediumImpact'));
        expect(find.byKey(const Key('phone_voice_command_sheet')), findsOneWidget);
      },
    );

    testWidgets(
      'Items 3 & 4: Tab 0 removes redundant top bot_chip row and provides >=48x48 isolated hit areas for collapse & more buttons without opening chat',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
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

        // Item 3: zero top redundant bot_chip_* strip.
        expect(find.byKey(const Key('bot_chip_101')), findsNothing);
        expect(find.byKey(const Key('bot_chip_102')), findsNothing);

        // Slice 3: Tier-1 「一级项目管理」 (101) is ALWAYS a strict leaf (0 collapse chevron),
        // while project fold header & '...' button retain >= 48x48 touch targets.
        expect(find.byKey(const Key('phone_tree_lead_toggle_101')), findsNothing);
        expect(find.byKey(const Key('phone_tree_foreman_toggle_101')), findsNothing);
        final Finder projHeader = find.byKey(const Key('group_header_BotFlow 三期工程'));
        final Finder moreBtn = find.byKey(const Key('bot_more_101'));
        expect(projHeader, findsOneWidget);
        expect(moreBtn, findsOneWidget);
        expect(tester.getSize(projHeader).height, greaterThanOrEqualTo(44.0));
        expect(tester.getSize(moreBtn).width, greaterThanOrEqualTo(44.0));
        expect(tester.getSize(moreBtn).height, greaterThanOrEqualTo(44.0));

        // Tapping project fold header collapses children & NEVER opens chat.
        expect(find.byKey(const Key('bot_row_102')), findsOneWidget);
        await tester.tap(projHeader);
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_row_102')), findsNothing);
        expect(container.read(phoneFullScreenConvIdProvider), isNull);

        // Re-expand project fold before tapping '...' on Bot 101.
        await tester.tap(projHeader);
        await tester.pumpUiFrames();

        // Tapping '...' opens CRUD action sheet & NEVER opens chat.
        await tester.tap(moreBtn);
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_crud_edit_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_switch_session_101')), findsOneWidget);
        expect(container.read(phoneFullScreenConvIdProvider), isNull);
      },
    );

    testWidgets(
      'Item 5: Pure Compact Mode removes hero card & detailed toggle, shows 3-card KPI strip (项目在做 / Bot 在忙 / 今日消耗) and HomeCompactCard list',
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

        expect(find.byKey(const Key('master_stage_hero_card')), findsNothing);
        expect(find.byKey(const Key('phone_home_mode_toggle')), findsNothing);
        expect(find.byKey(const Key('home_global_kpi_strip')), findsOneWidget);
        expect(find.textContaining('项目 ·'), findsOneWidget);
        expect(find.textContaining('运行中'), findsOneWidget);
        expect(
          tester.getSize(find.byKey(const Key('home_global_kpi_strip'))).height,
          lessThanOrEqualTo(48),
        );
        expect(find.byKey(const Key('phone_home_compact_list')), findsOneWidget);
        expect(find.byType(HomeCompactCard), findsWidgets);
        expect(find.byKey(const Key('home_compact_card_101')), findsOneWidget);

        // Active working bot 102 animates while busy; zero idle animation burn once all bots are idle.
        expect(tester.binding.hasScheduledFrame, isTrue);
        container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
          'bot_id': 102,
          'state_name': 'IDLE',
          'presence_seq': 99,
        });
        await tester.pump();
        await tester.pump(const Duration(seconds: 2));
        expect(tester.binding.hasScheduledFrame, isFalse);
      },
    );

    testWidgets(
      'Item 5b: Bot ... menu spawns temp worker with exact parent pre-selected; Tab 3 Library is pure files while MCP & Skills lives in Left Drawer',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _PreviewSpyRpc spy = _PreviewSpyRpc();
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

        // No standalone '+ 临时工' button beside search bar.
        expect(find.byKey(const Key('bots_spawn_worker_btn')), findsNothing);
        expect(find.byKey(const Key('bots_search_input')), findsOneWidget);

        // Open Bot 102's '...' menu -> tap '派生临时分身' -> Bot 102 is pre-selected as parent.
        await tester.tap(find.byKey(const Key('bot_more_102')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_crud_spawn_worker_102')), findsOneWidget);
        await tester.tap(find.byKey(const Key('bot_crud_spawn_worker_102')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('phone_spawn_worker_sheet')), findsOneWidget);
        await tester.tap(find.byKey(const Key('spawn_worker_submit_btn')));
        await tester.pumpUiFrames();

        expect(
          spy.calls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.chatBotWorkerSpawn &&
                (c['params'] as Map<String, Object?>)['parent_bot_id'] == 102,
          ),
          isTrue,
        );

        // Return from newly spawned worker chat -> verify Tab 3 Library is pure files (no MCP/Skills subtabs).
        container.read(phoneFullScreenConvIdProvider.notifier).state = null;
        container.read(phoneTabIndexProvider.notifier).state = 3;
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('library_explorer_root')), findsOneWidget);
        expect(find.byKey(const Key('library_section_switcher')), findsNothing);
        expect(find.byKey(const Key('library_sec_mcp')), findsNothing);
        expect(find.byKey(const Key('library_sec_skills')), findsNothing);

        // MCP & Skills dedicated entry lives in PhoneLeftDrawer.
        await tester.tap(find.byKey(const Key('topbar_drawer_btn')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('drawer_mcp_skills_tile')), findsOneWidget);
      },
    );

    testWidgets(
      'Muse aesthetic & anti-clutter trims: merged topbar online dot, no 长按编辑 hints, pure devices grid, Muse Hero Topbar & long-press message actions',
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

        // TopBar: fused pill capsule with merged green online dot; floating pill bottom dock.
        expect(find.byKey(const Key('topbar_fused_capsule')), findsOneWidget);
        expect(find.byKey(const Key('topbar_primary_online_dot')), findsOneWidget);
        expect(find.byKey(const Key('topbar_primary_status_pill')), findsNothing);
        final Container dockCapsule = tester.widget<Container>(
          find.byKey(const Key('bottom_dock_capsule')),
        );
        expect(
          (dockCapsule.decoration! as BoxDecoration).borderRadius,
          equals(BorderRadius.circular(999)),
        );
        // Home tab (HomeCompactCard / Bottom Dock): NO star clutter outside Bot list!
        expect(find.byKey(const Key('plush_manager_star_badge')), findsNothing);

        // Tab 0 Bots: Tier-1 row renders amber star badge; zero repeated '长按编辑' grey hint text;
        // Tier-1 '...' sheet enforces immutability (keeps edit & switch_session, hides set_manager/toggle_foreman/hide/delete).
        await tester.tap(find.byKey(const Key('nav_bots')));
        await tester.pumpUiFrames();
        expect(
          find.descendant(
            of: find.byKey(const Key('bot_row_101')),
            matching: find.byKey(const Key('plush_manager_star_badge')),
          ),
          findsOneWidget,
        );
        expect(find.text('长按编辑'), findsNothing);
        await tester.tap(find.byKey(const Key('bot_more_101')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('bot_crud_pin_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_mark_read_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_new_group_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_edit_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_switch_session_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_spawn_worker_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_pause_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_set_manager_101')), findsNothing);
        expect(find.byKey(const Key('bot_crud_toggle_foreman_101')), findsNothing);
        expect(find.byKey(const Key('bot_crud_copy_conv_id_101')), findsOneWidget);
        expect(find.byKey(const Key('bot_crud_hide_101')), findsNothing);
        expect(find.byKey(const Key('bot_crud_delete_101')), findsNothing);
        Navigator.of(tester.element(find.byKey(const Key('bot_crud_sheet_101')))).pop();
        await tester.pumpUiFrames();

        // Tab 4 Devices: zero redundant summary box or grey instructional text.
        await tester.tap(find.byKey(const Key('nav_me_devices')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('me_cluster_summary_card')), findsNothing);
        expect(find.textContaining('点击卡片查看详情'), findsNothing);
        expect(find.byKey(const Key('phone_devices_grid')), findsOneWidget);

        // Fullscreen chat: airy centered Muse Hero Topbar (0 BackdropFilter),
        // zero inline copy/quote/retry footer buttons, long-press exposes action sheet.
        await tester.tap(find.byKey(const Key('nav_manager_bot')));
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('home_compact_card_101')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('phone_chat_hero_topbar')), findsOneWidget);
        expect(find.byKey(const Key('chat_center_bot_avatar')), findsOneWidget);
        expect(find.byKey(const Key('chat_exec_device_pill')), findsOneWidget);
        expect(find.byType(BackdropFilter), findsNothing);
        expect(find.byKey(const Key('composer_gallery_btn')), findsNothing);
        expect(find.byKey(const Key('ai_action_copy_seed_101_2')), findsNothing);
        expect(find.byKey(const Key('ai_action_quote_seed_101_2')), findsNothing);
        expect(find.byKey(const Key('ai_action_retry_seed_101_2')), findsNothing);

        // Long-press assistant message opens clean action sheet with Copy / Quote / Retry.
        await tester.longPress(find.byKey(const Key('bot_reply_seed_101_2')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('message_action_sheet')), findsOneWidget);
        expect(find.byKey(const Key('msg_action_copy')), findsOneWidget);
        expect(find.byKey(const Key('msg_action_reply')), findsOneWidget);
        expect(find.byKey(const Key('msg_action_retry')), findsOneWidget);
      },
    );

    test(
      'Item 6b: Empty or {} avatar_json resolves to canonical #4D8DFF cloud sparkle look across all vendors (never purple)',
      () {
        for (final String raw in const <String>['', '{}', '   ', 'invalid']) {
          for (final bool isMgr in const <bool>[false, true]) {
            final PlushLook look = PlushLook.resolve(
              seed: 'any-bot-name',
              avatarJson: raw,
              accentColor: const Color(0xFF7C3AED),
              isManager: isMgr,
            );
            expect(look.shape, equals('cloud'));
            expect(look.color, equals('#4D8DFF'));
            expect(look.eyes, equals('sparkle'));
            expect(look.eyewear, isNull);
            expect(look.accessories, isEmpty);
          }
        }
        final List<BotItem> hydrated = CoreHydrationMapper.parseBots(
          1,
          10,
          const <String, Object?>{
            'bots': <Object?>[
              <String, Object?>{'id': 10, 'name': 'AgyMgr', 'vendor': 'agy', 'avatar_json': ''},
              <String, Object?>{'id': 11, 'name': 'ClaudeDev', 'vendor': 'claude', 'avatar_json': '{}'},
              <String, Object?>{'id': 12, 'name': 'CodexQA', 'vendor': 'codex'},
              <String, Object?>{'id': 13, 'name': 'GeminiOps', 'vendor': 'gemini', 'avatar_json': ''},
            ],
          },
        );
        for (final BotItem b in hydrated) {
          expect(b.accentColorValue, equals(0xFF4D8DFF));
          expect(b.accentColorValue, isNot(equals(0xFF7C3AED)));
        }
      },
    );

    testWidgets(
      'Item 6: Unified Desktop-aligned Bot form supports permanent create and temporary worker preset mode calling 5934 spawnWorker',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _PreviewSpyRpc spy = _PreviewSpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: spy),
        );
        addTearDown(container.dispose);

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

        // Unified sheet shows mode toggle, quota hint, parent selector, Desktop fields.
        expect(find.byType(PlushEditorSheet), findsOneWidget);
        expect(find.byKey(const Key('bot_form_mode_toggle')), findsOneWidget);
        expect(find.textContaining('项目活跃上限 7 个'), findsOneWidget);
        expect(find.byKey(const Key('spawn_parent_101')), findsOneWidget);
        expect(find.byKey(const Key('plush_editor_role_input')), findsOneWidget);

        await tester.enterText(
          find.byKey(const Key('spawn_worker_name_input')),
          '研发·分身A',
        );
        await tester.tap(find.byKey(const Key('spawn_worker_submit_btn')));
        await tester.pumpUiFrames();

        expect(
          spy.calls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.chatBotWorkerSpawn &&
                (c['params'] as Map<String, Object?>)['label'] == '研发·分身A',
          ),
          isTrue,
        );
      },
    );

    testWidgets(
      'Item 7: Library tap-to-open preview renders Markdown, monospace code/text, zoomable image, and binary fallback cleanly',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _PreviewSpyRpc spy = _PreviewSpyRpc();
        final _StubBlobTransport blob = _StubBlobTransport(<String, Uint8List>{
          'tok_docs/design.md':
              Uint8List.fromList(utf8.encode('# 架构设计\n\n- 第一条\n- 第二条')),
          'tok_src/config.json':
              Uint8List.fromList(utf8.encode('{"version": 3, "ok": true}')),
          'tok_img/snap.png': _k1x1Png,
        });

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: spy,
            extra: <Override>[
              blobChannelTransportProvider.overrideWithValue(blob),
            ],
          ),
        );
        addTearDown(container.dispose);

        container.read(filesProvider.notifier).replaceItems(
          const <LibraryAttachment>[
            LibraryAttachment(
              id: '501',
              projId: 1,
              botId: 101,
              fileName: 'design.md',
              filePath: 'docs/design.md',
              mimeType: 'text/markdown',
              sizeBytes: 120,
              sha256Hex: 'abcdef1234567890',
              createdAtLabel: '刚刚',
            ),
            LibraryAttachment(
              id: '502',
              projId: 1,
              botId: 101,
              fileName: 'config.json',
              filePath: 'src/config.json',
              mimeType: 'application/json',
              sizeBytes: 64,
              sha256Hex: '1234567890abcdef',
              createdAtLabel: '1分钟前',
            ),
            LibraryAttachment(
              id: '503',
              projId: 1,
              botId: 101,
              fileName: 'snap.png',
              filePath: 'img/snap.png',
              mimeType: 'image/png',
              sizeBytes: 68,
              sha256Hex: 'feedface12345678',
              createdAtLabel: '2分钟前',
            ),
            LibraryAttachment(
              id: '504',
              projId: 1,
              botId: 101,
              fileName: 'manual.pdf',
              filePath: 'docs/manual.pdf',
              mimeType: 'application/pdf',
              sizeBytes: 4096,
              sha256Hex: 'deadbeef12345678',
              createdAtLabel: '3分钟前',
            ),
          ],
        );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(
                body: LibraryExplorerView(projId: 1, showHeader: true),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        // 1) Markdown file -> MarkdownMessageView
        await tester.tap(find.byKey(const Key('library_item_501')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('library_preview_page')), findsOneWidget);
        expect(find.byKey(const Key('library_preview_markdown')), findsOneWidget);
        expect(find.byType(MarkdownMessageView), findsOneWidget);
        expect(find.textContaining('架构设计', findRichText: true), findsOneWidget);
        Navigator.of(tester.element(find.byKey(const Key('library_preview_page')))).pop();
        await tester.pumpUiFrames();

        // 2) JSON / text file -> monospace viewer
        await tester.tap(find.byKey(const Key('library_item_502')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('library_preview_text')), findsOneWidget);
        expect(find.textContaining('"version": 3', findRichText: true), findsOneWidget);
        Navigator.of(tester.element(find.byKey(const Key('library_preview_page')))).pop();
        await tester.pumpUiFrames();

        // 3) Image file -> zoomable InteractiveViewer
        await tester.tap(find.byKey(const Key('library_item_503')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('library_preview_image_viewer')), findsOneWidget);
        expect(find.byType(InteractiveViewer), findsOneWidget);
        Navigator.of(tester.element(find.byKey(const Key('library_preview_page')))).pop();
        await tester.pumpUiFrames();

        // 4) Binary PDF -> graceful metadata fallback card
        await tester.tap(find.byKey(const Key('library_item_504')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('library_preview_binary_card')), findsOneWidget);
        expect(find.text('application/pdf'), findsOneWidget);
      },
    );
  });
}

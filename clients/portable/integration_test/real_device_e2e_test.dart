import 'dart:io';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';

import 'package:botflow_portable/main.dart' as app;
import 'package:botflow_portable/shared/theme/bf_linear_icons.dart';
import 'package:botflow_portable/shared/widgets/blackhole_portal_widget.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';

/// Real-device end-to-end integration test for iPhone 13 & Android (BF-619 Phone Option A).
///
/// Credentials MUST be supplied at invocation time via `--dart-define`
/// (NEVER hardcoded into repository source):
///   --dart-define=BF_ACCT=<account> --dart-define=BF_PASS=<passphrase>
///
/// Optional flags:
///   --dart-define=BF_EXPECT_COLD_LOGIN=true  (asserts BF-373 skipped EnrollScreen)
///   --dart-define=BF_REQUIRE_LOGIN=true      (fails if login screen remains without creds)
Future<void> _pumpSteps(
  WidgetTester tester, {
  int steps = 10,
  Duration step = const Duration(milliseconds: 200),
}) async {
  for (int i = 0; i < steps; i++) {
    await tester.pump(step);
  }
}

Future<bool> _waitForAny(
  WidgetTester tester,
  List<Finder> finders, {
  int maxSteps = 45,
  Duration step = const Duration(milliseconds: 200),
}) async {
  for (int i = 0; i < maxSteps; i++) {
    await tester.pump(step);
    for (final Finder f in finders) {
      if (f.evaluate().isNotEmpty) {
        return true;
      }
    }
  }
  return false;
}

Future<void> _capture(
  IntegrationTestWidgetsFlutterBinding binding,
  WidgetTester tester,
  String name,
  bool surfaceConverted,
) async {
  await _pumpSteps(tester, steps: 4, step: const Duration(milliseconds: 120));
  try {
    if (Platform.isAndroid && !surfaceConverted) {
      await binding.convertFlutterSurfaceToImage();
      await tester.pump(const Duration(milliseconds: 150));
    }
    await binding.takeScreenshot(name);
    debugPrint('[E2E] screenshot=$name');
  } on Object catch (e) {
    // Some headless/XCTest configurations disallow surface conversion twice; log and continue.
    debugPrint('[E2E] screenshot($name) skipped: $e');
  }
}

Future<void> _popTopRoute(WidgetTester tester, Finder anchorFinder) async {
  if (anchorFinder.evaluate().isEmpty) {
    return;
  }
  final BuildContext ctx = tester.element(anchorFinder.first);
  final NavigatorState nav = Navigator.of(ctx);
  if (nav.canPop()) {
    nav.pop();
    await _pumpSteps(tester, steps: 6);
  }
}

void _assertNoUglyM3Widgets(String stage) {
  expect(find.byType(ChoiceChip), findsNothing, reason: '$stage: no ChoiceChip');
  expect(find.byType(FilterChip), findsNothing, reason: '$stage: no FilterChip');
  expect(
    find.byType(SegmentedButton),
    findsNothing,
    reason: '$stage: no SegmentedButton',
  );
  expect(find.byType(Card), findsNothing, reason: '$stage: no raw M3 Card');
  expect(
    find.text('全自动执行'),
    findsNothing,
    reason: '$stage: BF-387 forbidden label 全自动执行',
  );
}

void _assertBf392ChatParity(String stage) {
  expect(
    find.byIcon(Icons.psychology_outlined),
    findsNothing,
    reason: '$stage: BF-392 forbids Icons.psychology_outlined',
  );
  final Finder panels = find.byType(TurnProcessCollapsePanel);
  final Finder liveBubbles = find.byType(LiveTurnStreamBubble);
  final int panelCount = panels.evaluate().length;
  final int liveCount = liveBubbles.evaluate().length;
  if (panelCount > 0) {
    expect(
      find.descendant(
        of: panels,
        matching: find.byWidgetPredicate(
          (Widget w) =>
              w is BfLinearIcon &&
              (w.kind == BfIconKind.chevronRight ||
                  w.kind == BfIconKind.chevronDown),
        ),
      ),
      findsAtLeastNWidgets(panelCount),
      reason: '$stage: BF-392 TurnProcessCollapsePanel must render linear chevron',
    );
  }
  debugPrint(
    '[E2E][BF-392] $stage verified: psychology_outlined=0, '
    'thinkingPanels=$panelCount, liveBubbles=$liveCount',
  );
}

void main() {
  final IntegrationTestWidgetsFlutterBinding binding =
      IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  testWidgets(
    'BotFlow Portable Real-Device E2E (BF-619 Phone Option A)',
    (WidgetTester tester) async {
      const String acctPrimary =
          String.fromEnvironment('BF_ACCT', defaultValue: '');
      const String acctCompat =
          String.fromEnvironment('BF_ACCOUNT', defaultValue: '');
      final String account = acctPrimary.isNotEmpty ? acctPrimary : acctCompat;
      const String passphrase =
          String.fromEnvironment('BF_PASS', defaultValue: '');
      const bool expectColdAutoLogin =
          bool.fromEnvironment('BF_EXPECT_COLD_LOGIN', defaultValue: false);
      const bool requireLogin =
          bool.fromEnvironment('BF_REQUIRE_LOGIN', defaultValue: false);

      bool surfaceConverted = false;
      Future<void> snap(String name) async {
        if (Platform.isAndroid && !surfaceConverted) {
          try {
            await binding.convertFlutterSurfaceToImage();
            surfaceConverted = true;
          } on Object {
            // Proceed to takeScreenshot fallback.
          }
        }
        await _capture(binding, tester, name, surfaceConverted);
      }

      app.main();

      final Finder enrollRoot = find.byKey(const Key('enroll_screen_root'));
      final Finder phoneShell = find.byKey(const Key('phone_shell_root'));
      final Finder phoneMasterStage =
          find.byKey(const Key('phone_master_stage'));
      final Finder tabletRail = find.byKey(const Key('tablet_activity_rail'));

      final bool booted = await _waitForAny(
        tester,
        <Finder>[enrollRoot, phoneShell, phoneMasterStage, tabletRail],
        maxSteps: 60,
      );
      expect(booted, isTrue, reason: 'App should boot into Enroll or Main shell');
      await snap('01_launch');

      // 1. Cold-start auto-login (BF-373) vs Login flow (BF-370)
      if (enrollRoot.evaluate().isEmpty) {
        debugPrint('[E2E][BF-373] Cold-start auto-login active (skipped EnrollScreen)');
      } else {
        expect(
          expectColdAutoLogin,
          isFalse,
          reason: 'BF-373: Expected cold-start auto-login, but landed on EnrollScreen',
        );

        await _waitForAny(
          tester,
          <Finder>[find.byKey(const Key('enroll_primary_badge'))],
          maxSteps: 30,
        );
        if (find.byKey(const Key('enroll_primary_badge')).evaluate().isNotEmpty) {
          expect(find.text('主节点'), findsOneWidget);
          expect(
            find.textContaining('暂未搜索到局域网主电脑'),
            findsNothing,
            reason: 'BF-373: Green primary pill must never coexist with red peerNotFound banner',
          );
          debugPrint('[E2E][BF-370] LAN primary node auto-discovered with 主节点 badge');
        }
        await snap('01b_enroll_discovered');

        if (account.isEmpty || passphrase.isEmpty) {
          expect(
            requireLogin,
            isFalse,
            reason: 'BF_ACCT and BF_PASS must be supplied via --dart-define when BF_REQUIRE_LOGIN=true',
          );
          debugPrint('[E2E] No BF_ACCT/BF_PASS supplied; smoke verified EnrollScreen cleanly');
          return;
        }

        final Finder acctField = find.byKey(const Key('enroll_account_input'));
        final Finder passField =
            find.byKey(const Key('enroll_passphrase_input'));
        final TextEditingController? acctCtrl =
            tester.widget<TextField>(acctField).controller;
        final TextEditingController? passCtrl =
            tester.widget<TextField>(passField).controller;
        expect(acctCtrl, isNotNull, reason: 'Account TextField needs controller');
        expect(
          passCtrl,
          isNotNull,
          reason: 'Passphrase TextField needs controller',
        );
        acctCtrl!.text = account;
        passCtrl!.text = passphrase;
        FocusManager.instance.primaryFocus?.unfocus();
        await _pumpSteps(tester, steps: 3);
        expect(acctCtrl.text, equals(account));
        expect(passCtrl.text, equals(passphrase));
        final Finder submitBtn =
            find.byKey(const Key('enroll_manual_submit_btn'));
        await tester.ensureVisible(submitBtn);
        await tester.tap(submitBtn);

        final bool enteredShell = await _waitForAny(
          tester,
          <Finder>[phoneShell, phoneMasterStage, tabletRail],
          maxSteps: 75,
        );
        expect(
          enteredShell,
          isTrue,
          reason: 'Login should succeed and enter PhoneShell or TabletShell',
        );
        expect(enrollRoot, findsNothing);
        await _pumpSteps(tester, steps: 10);
        await snap('02_after_login');
      }

      // 2. Branch by adaptive form factor (<720dp Phone Option A vs >=720dp Tablet)
      final bool isTablet = tabletRail.evaluate().isNotEmpty;
      debugPrint('[E2E] Active shell=${isTablet ? 'TabletShell' : 'PhoneShell (Option A)'}');

      if (!isTablet) {
        // --- Module 1: Startup on Tab 2 Master Stage & 2+1+2 Solid Bottom Dock ---
        expect(phoneShell, findsOneWidget);
        expect(phoneMasterStage, findsOneWidget);
        expect(find.byKey(const Key('phone_fused_topbar')), findsOneWidget);
        expect(find.byKey(const Key('topbar_drawer_btn')), findsOneWidget);
        expect(find.byKey(const Key('topbar_settings_btn')), findsNothing);
        expect(find.byKey(const Key('nav_home')), findsNothing);

        final Finder navBots = find.byKey(const Key('nav_bots'));
        final Finder navApprovals = find.byKey(const Key('nav_approvals'));
        final Finder navCenter = find.byKey(const Key('nav_manager_bot'));
        final Finder navCenterCircle =
            find.byKey(const Key('nav_manager_bot_circle'));
        final Finder navLibrary = find.byKey(const Key('nav_library'));
        final Finder navMeDevices = find.byKey(const Key('nav_me_devices'));
        final Finder dockCapsule = find.byKey(const Key('bottom_dock_capsule'));

        expect(navBots, findsOneWidget);
        expect(navApprovals, findsOneWidget);
        expect(navCenter, findsOneWidget);
        expect(navCenterCircle, findsOneWidget);
        expect(navLibrary, findsOneWidget);
        expect(navMeDevices, findsOneWidget);
        expect(dockCapsule, findsOneWidget);

        final double xBots = tester.getCenter(navBots).dx;
        final double xApprovals = tester.getCenter(navApprovals).dx;
        final double xCenter = tester.getCenter(navCenter).dx;
        final double xLibrary = tester.getCenter(navLibrary).dx;
        final double xMe = tester.getCenter(navMeDevices).dx;
        expect(xBots, lessThan(xApprovals));
        expect(xApprovals, lessThan(xCenter));
        expect(xCenter, lessThan(xLibrary));
        expect(xLibrary, lessThan(xMe));

        final Rect circleRect = tester.getRect(navCenterCircle);
        final Rect capsuleRect = tester.getRect(dockCapsule);
        expect(circleRect.width, equals(56.0));
        expect(circleRect.height, equals(56.0));
        expect(capsuleRect.top - circleRect.top, closeTo(12.0, 1.0));

        _assertNoUglyM3Widgets('phone_master_stage');
        await snap('03_phone_master_stage');

        // --- Module 2: Center 56pt Plush Bot 3 Gestures (Tap / Swipe / LongPress) ---
        // Gesture 1: Tap center 56pt Bot while on Tab 2 -> stays on MasterStage (scroll-to-top).
        await tester.tap(navCenterCircle);
        await _pumpSteps(tester, steps: 5);
        expect(phoneMasterStage, findsOneWidget);

        // Gesture 2: Horizontal blackhole swipe -> project switch (no crash / no carousel timer).
        final Finder blackhole = find.byType(BlackholePortalWidget);
        expect(blackhole, findsOneWidget);
        await tester.drag(blackhole, const Offset(-80, 0));
        await _pumpSteps(tester, steps: 6);
        await snap('03b_phone_blackhole_swipe');

        // Gesture 3: Long-press center 56pt Bot -> opens PhoneVoiceCommandSheet cleanly.
        await tester.longPress(blackhole);
        await _pumpSteps(tester, steps: 8);
        final Finder voiceSheet =
            find.byKey(const Key('phone_voice_command_sheet'));
        expect(voiceSheet, findsOneWidget);
        expect(find.byKey(const Key('voice_cmd_input')), findsOneWidget);
        expect(find.byKey(const Key('voice_cmd_record_btn')), findsOneWidget);
        await snap('03c_phone_voice_command_sheet');
        await _popTopRoute(tester, voiceSheet);
        expect(voiceSheet, findsNothing);

        // --- Module 3: Tab 0 Bots & Ephemeral Worker Sheet ---
        await tester.tap(navBots);
        await _pumpSteps(tester, steps: 8);
        expect(find.byKey(const Key('bots_tab_list')), findsOneWidget);
        expect(find.byKey(const Key('bots_search_input')), findsOneWidget);
        expect(find.byKey(const Key('bots_spawn_worker_btn')), findsOneWidget);
        expect(find.byKey(const Key('bots_tab_new_bot_btn')), findsNothing);
        _assertNoUglyM3Widgets('phone_bots');

        await tester.tap(find.byKey(const Key('bots_spawn_worker_btn')));
        await _pumpSteps(tester, steps: 6);
        final Finder spawnSheet =
            find.byKey(const Key('phone_spawn_worker_sheet'));
        expect(spawnSheet, findsOneWidget);
        await _popTopRoute(tester, spawnSheet);
        expect(spawnSheet, findsNothing);
        await snap('04_phone_bots');

        // --- Module 4: 56pt Chat TopBar & 1-Tap Exec Device Switch (ONLY in `test -> Manager`) ---
        await tester.tap(find.byKey(const Key('topbar_project_btn')));
        await _pumpSteps(tester, steps: 6);
        final Finder projPopover =
            find.byKey(const Key('phone_project_popover'));
        expect(projPopover, findsOneWidget);

        final Finder testProjectOpt = find.descendant(
          of: projPopover,
          matching: find.byWidgetPredicate(
            (Widget w) => w is Text && w.data?.trim() == 'test',
          ),
        );
        if (testProjectOpt.evaluate().isNotEmpty) {
          await tester.tap(testProjectOpt.first);
          await _pumpSteps(tester, steps: 8);
        } else {
          // Close popover safely without entering any non-test project.
          await tester.tapAt(const Offset(360, 420));
          await _pumpSteps(tester, steps: 5);
        }

        final bool inTestProject = find
            .descendant(
              of: find.byKey(const Key('topbar_project_btn')),
              matching: find.byWidgetPredicate(
                (Widget w) => w is Text && w.data?.trim() == 'test',
              ),
            )
            .evaluate()
            .isNotEmpty;

        if (inTestProject) {
          final Finder managerInBots = find.descendant(
            of: find.byKey(const Key('bots_tab_list')),
            matching: find.byWidgetPredicate(
              (Widget w) => w is Text && w.data?.trim() == 'Manager',
            ),
          );
          if (managerInBots.evaluate().isNotEmpty) {
            await tester.tap(managerInBots.first);
            await _pumpSteps(tester, steps: 10);

            expect(
              find.byKey(const Key('phone_fullscreen_chat')),
              findsOneWidget,
            );
            final Size chatHeaderSize = tester.getSize(
              find.byKey(const Key('phone_chat_compact_topbar')),
            );
            expect(chatHeaderSize.height, equals(56.0));
            expect(
              find.byKey(const Key('chat_exec_device_pill')),
              findsOneWidget,
            );
            expect(
              find.byKey(const Key('chat_composer_capsule')),
              findsOneWidget,
            );
            expect(
              find.byKey(const Key('chat_perspective_btn')),
              findsOneWidget,
            );

            // Open 1-tap exec device switcher sheet & verify read-only then dismiss.
            await tester.tap(find.byKey(const Key('chat_exec_device_pill')));
            await _pumpSteps(tester, steps: 6);
            final Finder execSheet =
                find.byKey(const Key('phone_exec_device_sheet'));
            expect(execSheet, findsOneWidget);
            await snap('05b_phone_exec_device_sheet');
            await _popTopRoute(tester, execSheet);
            expect(execSheet, findsNothing);

            _assertNoUglyM3Widgets('phone_chat');
            _assertBf392ChatParity('phone_chat');
            await snap('05_phone_chat_test_manager');

            await tester.tap(find.byKey(const Key('chat_back_btn')));
            await _pumpSteps(tester, steps: 8);
            expect(phoneShell, findsOneWidget);
          } else {
            debugPrint(
              '[E2E] test project active, but Manager bot not listed; skipping chat entry',
            );
          }
        } else {
          debugPrint(
            '[E2E] Isolated test project not found; skipping chat entry to protect non-test projects',
          );
        }

        // --- Module 5: Tab 1 Approvals & Dynamic Center (3 Sub-tabs) ---
        await tester.tap(navApprovals);
        await _pumpSteps(tester, steps: 8);
        expect(
          find.byKey(const Key('phone_approval_activity_tab')),
          findsOneWidget,
        );
        expect(
          find.byKey(const Key('approval_multiselect_btn')),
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
        await _pumpSteps(tester, steps: 6);
        await tester.tap(find.byKey(const Key('approval_subtab_schedules')));
        await _pumpSteps(tester, steps: 6);
        await tester.tap(find.byKey(const Key('approval_subtab_todos')));
        await _pumpSteps(tester, steps: 6);
        _assertNoUglyM3Widgets('phone_approvals');
        await snap('06_phone_approvals');

        // --- Module 6: Tab 3 Docs / Library ---
        await tester.tap(navLibrary);
        await _pumpSteps(tester, steps: 10);
        expect(find.byKey(const Key('library_tab_header')), findsOneWidget);
        expect(find.byKey(const Key('library_search_input')), findsOneWidget);
        _assertNoUglyM3Widgets('phone_library');
        await snap('07_phone_library');

        // --- Module 7: Tab 4 Devices (Pure Cluster Computers) & Standalone Settings Page ---
        await tester.tap(navMeDevices);
        await _pumpSteps(tester, steps: 8);
        expect(find.byKey(const Key('phone_me_devices_tab')), findsOneWidget);
        expect(
          find.byKey(const Key('me_cluster_summary_card')),
          findsOneWidget,
        );
        expect(
          find.byKey(const Key('me_theme_pill_control')),
          findsNothing,
          reason: 'ARCH-PHONE-SETTINGS-SPLIT: Tab 4 Devices must not host Settings cards',
        );
        _assertNoUglyM3Widgets('phone_devices');
        await snap('08_phone_devices');

        // Open pure-solid 80%-width Left Settings Drawer in 1 tap via top-left button.
        final Finder drawerBtn = find.byKey(const Key('topbar_drawer_btn'));
        expect(drawerBtn, findsOneWidget);
        expect(find.byKey(const Key('topbar_settings_btn')), findsNothing);
        await tester.tap(drawerBtn);
        await _pumpSteps(tester, steps: 8);
        expect(find.byKey(const Key('left_drawer_panel')), findsOneWidget);
        expect(find.byKey(const Key('drawer_account_header')), findsOneWidget);
        expect(find.byKey(const Key('drawer_theme_pill_control')), findsOneWidget);
        _assertNoUglyM3Widgets('phone_left_drawer');
        await snap('08_phone_settings_drawer');

        final Finder asrTile = find.byKey(const Key('drawer_asr_tile'));
        await tester.scrollUntilVisible(
          asrTile,
          200,
          scrollable: find.descendant(
            of: find.byKey(const Key('left_drawer_list')),
            matching: find.byType(Scrollable),
          ),
        );
        await tester.tap(asrTile);
        await _pumpSteps(tester, steps: 8);
        expect(find.byKey(const Key('settings_asr_card')), findsOneWidget);
        expect(
          find.byKey(const Key('settings_asr_enabled_toggle')),
          findsOneWidget,
        );
        expect(
          find.byKey(const Key('settings_asr_mode_segment')),
          findsOneWidget,
        );
        final Finder asrLangDropdown =
            find.byKey(const Key('settings_asr_language'));
        expect(asrLangDropdown, findsOneWidget);
        await tester.tap(asrLangDropdown);
        await _pumpSteps(tester, steps: 6);
        await snap('08b_phone_asr_dropdown');
        // Dismiss dropdown menu, pop ASR subpage, and pop standalone Settings page back to Tab 4.
        await _popTopRoute(tester, asrLangDropdown);
        await _popTopRoute(tester, find.byKey(const Key('settings_asr_card')));
        await _popTopRoute(tester, find.byKey(const Key('phone_settings_page')));
        expect(find.byKey(const Key('phone_me_devices_tab')), findsOneWidget);

        // Return to Tab 2 Master Stage via center 56pt Bot.
        await tester.tap(navCenterCircle);
        await _pumpSteps(tester, steps: 6);
        expect(phoneMasterStage, findsOneWidget);
      } else {
        // --- TABLET (>=720dp): Legacy Flutter tablet shell fallback ---
        expect(find.byKey(const Key('tablet_center_card')), findsOneWidget);
        _assertNoUglyM3Widgets('tablet_chat');
        _assertBf392ChatParity('tablet_chat');
        await snap('03_tablet_chat');

        await tester.tap(find.byKey(const Key('rail_home_btn')));
        await _pumpSteps(tester, steps: 8);
        _assertNoUglyM3Widgets('tablet_home');
        await snap('04_tablet_home');

        await tester.tap(find.byKey(const Key('rail_library_btn')));
        await _pumpSteps(tester, steps: 10);
        _assertNoUglyM3Widgets('tablet_library');
        await snap('05_tablet_library');

        await tester.tap(find.byKey(const Key('rail_approvals_btn')));
        await _pumpSteps(tester, steps: 8);
        _assertNoUglyM3Widgets('tablet_approvals');
        await snap('06_tablet_approvals');

        await tester.tap(find.byKey(const Key('rail_brand_btn')));
        await _pumpSteps(tester, steps: 8);
        _assertNoUglyM3Widgets('tablet_chat_final');
        _assertBf392ChatParity('tablet_chat_final');
        await snap('07_tablet_chat_return');
      }

      debugPrint('[E2E] ALL REAL-DEVICE ASSERTIONS PASSED');
    },
  );
}

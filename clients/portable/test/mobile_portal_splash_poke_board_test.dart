// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_bottom_dock.dart';
import 'package:botflow_portable/layouts/phone/phone_master_stage.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/theme/bf_theme_tokens.dart';
import 'package:botflow_portable/shared/widgets/blackhole_portal_widget.dart';
import 'package:botflow_portable/shared/widgets/home_compact_card.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';
import 'package:botflow_portable/shared/widgets/startup_splash_overlay.dart';

import 'support/test_fixtures.dart';

void main() {
  group('FIX 1 — PlushAvatar root Overlay poke bubble (zero occlusion & zero leaks)', () {
    testWidgets(
      'flips bubble below top-edge avatar inside clipped SafeArea header and cleans up on dispose',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final ValueNotifier<bool> mountedAvatar = ValueNotifier<bool>(true);
        addTearDown(mountedAvatar.dispose);

        await tester.pumpWidget(
          MediaQuery(
            data: const MediaQueryData(
              size: Size(390, 844),
              padding: EdgeInsets.only(top: 44, bottom: 34),
            ),
            child: MaterialApp(
              home: Scaffold(
                body: ValueListenableBuilder<bool>(
                  valueListenable: mountedAvatar,
                  builder: (BuildContext context, bool show, Widget? _) {
                    if (!show) {
                      return const SizedBox.shrink();
                    }
                    return SafeArea(
                      child: ClipRect(
                        child: Container(
                          height: 48,
                          alignment: Alignment.centerLeft,
                          padding: const EdgeInsets.only(left: 8),
                          child: const PlushAvatar(
                            accentColor: Color(0xFF3A82F6),
                            label: 'TopBarBot',
                            size: 36,
                            interactive: true,
                          ),
                        ),
                      ),
                    );
                  },
                ),
              ),
            ),
          ),
        );

        final Finder target = find.byKey(const Key('plush_poke_target_TopBarBot'));
        final Rect avatarRect = tester.getRect(target);

        await tester.tap(target);
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 180));

        final Finder bubble = find.byKey(const Key('plush_poke_bubble'));
        expect(bubble, findsOneWidget);

        // Must flip cleanly BELOW the top-edge avatar and stay inside horizontal screen bounds.
        final Rect bubbleRect = tester.getRect(bubble);
        expect(bubbleRect.top, greaterThanOrEqualTo(avatarRect.bottom));
        expect(bubbleRect.left, greaterThanOrEqualTo(12.0));
        expect(bubbleRect.right, lessThanOrEqualTo(378.0));

        // Disposing the avatar immediately removes the root OverlayEntry (zero leaks).
        mountedAvatar.value = false;
        await tester.pump();
        await tester.pump();
        expect(find.byKey(const Key('plush_poke_bubble')), findsNothing);
      },
    );

    testWidgets(
      'places bubble above centered avatar and auto-dismisses after 1800ms',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        await tester.pumpWidget(
          const MaterialApp(
            home: Scaffold(
              body: Center(
                child: PlushAvatar(
                  accentColor: Color(0xFFF2762B),
                  label: 'MidBot',
                  size: 48,
                  interactive: true,
                ),
              ),
            ),
          ),
        );

        final Finder target = find.byKey(const Key('plush_poke_target_MidBot'));
        final Rect avatarRect = tester.getRect(target);

        await tester.tap(target);
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 180));

        final Finder bubble = find.byKey(const Key('plush_poke_bubble'));
        expect(bubble, findsOneWidget);
        final Rect bubbleRect = tester.getRect(bubble);
        expect(bubbleRect.bottom, lessThanOrEqualTo(avatarRect.top));

        // Auto-removes after 1800ms with zero lingering frames.
        await tester.pump(const Duration(milliseconds: 1700));
        expect(find.byKey(const Key('plush_poke_bubble')), findsNothing);
        expect(tester.binding.hasScheduledFrame, isFalse);
      },
    );
  });

  group('FIX 2 — BF-090 Portal-Queue Launch Splash', () {
    test('PortalSplashEngine keeps portals in portrait viewport and runs full queue emerge/depart cycle', () {
      final PortalSplashEngine engine = PortalSplashEngine(reduceMotion: false);
      engine.updateViewport(const Size(390, 844));
      expect(engine.geometry.arePortalsInsideViewport(), isTrue);

      bool observedSquash = false;
      for (int i = 0; i < 340; i++) {
        engine.advance(32.0);
        for (final SplashBotActor b in engine.bots) {
          if (b.sx < 0.92 && b.sy > 1.05) {
            observedSquash = true;
          }
        }
      }
      expect(engine.leftPortalEverOpened, isTrue);
      expect(engine.rightPortalEverOpened, isTrue);
      expect(engine.emergedCount, greaterThanOrEqualTo(4));
      expect(engine.departedCount, greaterThanOrEqualTo(1));
      expect(observedSquash, isTrue);

      engine.triggerExit();
      for (int i = 0; i < 10; i++) {
        engine.advance(32.0);
      }
      expect(engine.completed, isTrue);
      expect(engine.fade, 0.0);
      expect(engine.leftPortal, 0.0);
      expect(engine.rightPortal, 0.0);
    });

    testWidgets(
      'StartupSplashOverlay renders portal stage, ignores pointers on dismiss, stops ticker and unmounts',
      (WidgetTester tester) async {
        final ValueNotifier<bool> visible = ValueNotifier<bool>(true);
        addTearDown(visible.dispose);

        await tester.pumpWidget(
          MaterialApp(
            home: ValueListenableBuilder<bool>(
              valueListenable: visible,
              builder: (BuildContext context, bool v, Widget? _) {
                return Stack(
                  children: <Widget>[
                    const Scaffold(body: Center(child: Text('HomeStage'))),
                    StartupSplashOverlay(visible: v),
                  ],
                );
              },
            ),
          ),
        );
        await tester.pump();
        for (int i = 0; i < 8; i++) {
          await tester.pump(const Duration(milliseconds: 50));
        }

        expect(find.byKey(const Key('startup_splash_overlay')), findsOneWidget);
        expect(find.byKey(const Key('startup_splash_stage_canvas')), findsOneWidget);
        expect(find.byKey(const ValueKey<String>('startup_splash_bot_0')), findsOneWidget);

        visible.value = false;
        await tester.pump();
        for (int i = 0; i < 7; i++) {
          await tester.pump(const Duration(milliseconds: 50));
        }

        expect(find.byKey(const Key('startup_splash_overlay')), findsNothing);
        expect(find.text('HomeStage'), findsOneWidget);
        expect(tester.binding.hasScheduledFrame, isFalse);
      },
    );

    testWidgets(
      'P1 regression: 0x0 pre-layout visible true->false dismisses cleanly with 0 tickers and never resurrects on resize to 390x844',
      (WidgetTester tester) async {
        final ValueNotifier<bool> visible = ValueNotifier<bool>(true);
        final ValueNotifier<Size> boxSize = ValueNotifier<Size>(Size.zero);
        addTearDown(visible.dispose);
        addTearDown(boxSize.dispose);

        await tester.pumpWidget(
          MaterialApp(
            home: ValueListenableBuilder<Size>(
              valueListenable: boxSize,
              builder: (BuildContext context, Size sz, Widget? _) {
                return Center(
                  child: SizedBox(
                    width: sz.width,
                    height: sz.height,
                    child: ValueListenableBuilder<bool>(
                      valueListenable: visible,
                      builder: (BuildContext context, bool v, Widget? _) {
                        return Stack(
                          children: <Widget>[
                            const ColoredBox(color: Colors.white),
                            StartupSplashOverlay(visible: v),
                          ],
                        );
                      },
                    ),
                  ),
                );
              },
            ),
          ),
        );
        await tester.pump();
        // Pre-layout 0x0 viewport MUST NOT run a 60fps ticker.
        expect(tester.binding.hasScheduledFrame, isFalse);

        // (a) Dismissing while 0x0 immediately unmounts to SizedBox.shrink() with 0 active tickers.
        visible.value = false;
        await tester.pump();
        expect(find.byKey(const Key('startup_splash_overlay')), findsNothing);
        expect(tester.binding.hasScheduledFrame, isFalse);

        // (b) Resizing to 390x844 after dismissal MUST NEVER resurrect an opaque splash.
        boxSize.value = const Size(390, 844);
        await tester.pump();
        expect(find.byKey(const Key('startup_splash_overlay')), findsNothing);
        expect(tester.binding.hasScheduledFrame, isFalse);
      },
    );

    testWidgets(
      'P1 regression: reduceMotion static splash burns 0 idle frames and exits cleanly on visible: false',
      (WidgetTester tester) async {
        final ValueNotifier<bool> visible = ValueNotifier<bool>(true);
        addTearDown(visible.dispose);

        await tester.pumpWidget(
          MediaQuery(
            data: const MediaQueryData(
              size: Size(390, 844),
              disableAnimations: true,
            ),
            child: MaterialApp(
              home: ValueListenableBuilder<bool>(
                valueListenable: visible,
                builder: (BuildContext context, bool v, Widget? _) {
                  return Stack(
                    children: <Widget>[
                      const Scaffold(body: Center(child: Text('ReducedStage'))),
                      StartupSplashOverlay(visible: v),
                    ],
                  );
                },
              ),
            ),
          ),
        );
        await tester.pump();
        expect(find.byKey(const Key('startup_splash_overlay')), findsOneWidget);
        expect(find.byKey(const ValueKey<String>('startup_splash_bot_0')), findsOneWidget);
        // Static reduceMotion splash must not schedule idle 60fps ticks.
        expect(tester.binding.hasScheduledFrame, isFalse);

        visible.value = false;
        await tester.pump();
        for (int i = 0; i < 7; i++) {
          await tester.pump(const Duration(milliseconds: 50));
        }
        expect(find.byKey(const Key('startup_splash_overlay')), findsNothing);
        expect(find.text('ReducedStage'), findsOneWidget);
        expect(tester.binding.hasScheduledFrame, isFalse);
      },
    );
  });

  group('FIX 3 — Featured Center Bot Blackhole Squeeze & Jelly Bounce Motion', () {
    testWidgets(
      'plays jelly bounce on tap, live stretch on drag, directional blackhole squeeze on swipe/project change, with 0 idle frames',
      (WidgetTester tester) async {
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        int tapCount = 0;
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                bottomNavigationBar: PhoneFloatingBottomDock(
                  selectedIndex: 2,
                  onSelectTab: (_) {},
                  onReselectMaster: () => tapCount += 1,
                  todoCount: 0,
                ),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();
        expect(tester.binding.hasScheduledFrame, isFalse);

        // 1. Tap fires Q-bouncy jelly spring transform then settles with 0 idle frames.
        await tester.tap(find.byKey(const Key('blackhole_portal_carousel')));
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 70));
        final Transform tapTransform = tester.widget<Transform>(
          find.byKey(const Key('blackhole_portal_motion_transform')),
        );
        expect(tapTransform.transform.isIdentity(), isFalse);
        expect(tapCount, 1);

        await tester.pumpUiFrames();
        expect(tester.binding.hasScheduledFrame, isFalse);

        // 2. Interactive drag crosses touch slop (18px), applies live elastic stretch/tilt,
        // and snaps back cleanly when released below swipe threshold.
        final Offset center = tester.getCenter(find.byKey(const Key('blackhole_portal_carousel')));
        final TestGesture drag = await tester.startGesture(center);
        await drag.moveBy(const Offset(-20, 0));
        await drag.moveBy(const Offset(-2, 0));
        await tester.pump();
        final Transform dragTransform = tester.widget<Transform>(
          find.byKey(const Key('blackhole_portal_motion_transform')),
        );
        expect(dragTransform.transform.isIdentity(), isFalse);
        await drag.up();
        await tester.pumpUiFrames();
        expect(tester.binding.hasScheduledFrame, isFalse);

        // 3. Swipe switches project and plays blackhole squeeze transition, settling to 0 idle frames.
        final int beforeProjId = container.read(workspaceProvider).selectedProjectId;
        await tester.drag(find.byType(BlackholePortalWidget), const Offset(-80, 0));
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 90));
        expect(
          container.read(workspaceProvider).selectedProjectId,
          isNot(equals(beforeProjId)),
        );
        final Transform squeezeTransform = tester.widget<Transform>(
          find.byKey(const Key('blackhole_portal_motion_transform')),
        );
        expect(squeezeTransform.transform.isIdentity(), isFalse);

        await tester.pumpUiFrames();
        expect(tester.binding.hasScheduledFrame, isFalse);

        // 4. External project dropdown switch also triggers blackhole squeeze transition.
        container.read(workspaceProvider.notifier).selectProject(beforeProjId);
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 90));
        final Transform externalSwitchTransform = tester.widget<Transform>(
          find.byKey(const Key('blackhole_portal_motion_transform')),
        );
        expect(externalSwitchTransform.transform.isIdentity(), isFalse);

        await tester.pumpUiFrames();
        expect(tester.binding.hasScheduledFrame, isFalse);
      },
    );
  });

  group('FIX 4 — Decluttered Mobile Board (PhoneMasterStage + HomeCompactCard)', () {
    testWidgets(
      'renders slim single-line summary bar and clean 3-row project cards without noisy badges',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        int switchedTab = -1;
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
                body: PhoneMasterStage(
                  onOpenBotChat: (_) {},
                  onOpenGroupChat: (_) {},
                  onOpenBotSpace: (_) {},
                  onSwitchTab: (int tab) => switchedTab = tab,
                ),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        final Finder strip = find.byKey(const Key('home_global_kpi_strip'));
        expect(strip, findsOneWidget);
        expect(tester.getSize(strip).height, lessThanOrEqualTo(48));
        expect(find.textContaining('项目 ·'), findsOneWidget);
        expect(find.textContaining('运行中'), findsOneWidget);
        expect(find.textContaining('进行中 '), findsNothing);

        final int pendingCount = container.read(todosTasksProvider).todos.length +
            container.read(todosTasksProvider).decisions.length;
        if (pendingCount > 0) {
          await tester.tap(find.byKey(const Key('master_stage_approval_banner')));
          await tester.pump();
          expect(switchedTab, 1);
        }

        expect(find.byType(HomeCompactCard), findsWidgets);
      },
    );
  });
}

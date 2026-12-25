import 'dart:io';
import 'dart:typed_data';

import 'package:botflow_portable/layouts/phone/phone_approval_activity_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_bots_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_drawer.dart';
import 'package:botflow_portable/layouts/phone/phone_master_stage.dart';
import 'package:botflow_portable/layouts/phone/phone_me_devices_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_metrics.dart';
import 'package:botflow_portable/layouts/phone/phone_settings_page.dart';
import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/main.dart';
import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/theme/bf_theme_tokens.dart';
import 'package:botflow_portable/shared/widgets/app_version_update_card.dart';
import 'package:botflow_portable/shared/widgets/drawer_subpages.dart';
import 'package:botflow_portable/shared/widgets/library_vault_views.dart';
import 'package:flutter/foundation.dart' show debugDefaultTargetPlatformOverride;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/rendering.dart' show HitTestEntry, HitTestResult;
import 'package:flutter/services.dart' show SystemUiOverlayStyle;
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

class _InMemorySecureStorage extends SecureStorageChannel {
  final Map<String, Uint8List> _store = <String, Uint8List>{};

  @override
  Future<void> put(String key, Uint8List bytes) async =>
      _store[key] = Uint8List.fromList(bytes);

  @override
  Future<Uint8List?> get(String key) async => _store[key];

  @override
  Future<void> delete(String key) async => _store.remove(key);

  @override
  Future<bool> contains(String key) async => _store.containsKey(key);
}

void _bindViewport(
  WidgetTester tester,
  Size logicalSize,
  double dpr, {
  TargetPlatform platform = TargetPlatform.android,
  FakeViewPadding? padding,
}) {
  debugDefaultTargetPlatformOverride = platform;
  tester.view.physicalSize =
      Size(logicalSize.width * dpr, logicalSize.height * dpr);
  tester.view.devicePixelRatio = dpr;
  if (padding != null) {
    tester.view.padding = padding;
    tester.view.viewPadding = padding;
  }
  addTearDown(() {
    debugDefaultTargetPlatformOverride = null;
    tester.view.resetPhysicalSize();
    tester.view.resetDevicePixelRatio();
    tester.view.resetPadding();
    tester.view.resetViewPadding();
  });
}

Widget _wrapMedia({
  required Widget child,
  required Size size,
  required double dpr,
  required double bottomPadding,
  double topPadding = 24,
  double textScale = 1.0,
  Brightness brightness = Brightness.dark,
  ThemeMode themeMode = ThemeMode.dark,
}) {
  return ProviderScope(
    key: UniqueKey(),
    overrides: buildTestFixtureOverrides(
      extra: <Override>[
        secureStorageChannelProvider.overrideWithValue(_InMemorySecureStorage()),
        preloadedThemeModeProvider.overrideWithValue(themeMode),
      ],
    ),
    child: MediaQuery(
      data: MediaQueryData(
        size: size,
        devicePixelRatio: dpr,
        padding: EdgeInsets.only(top: topPadding, bottom: bottomPadding),
        viewPadding: EdgeInsets.only(top: topPadding, bottom: bottomPadding),
        textScaler: TextScaler.linear(textScale),
        platformBrightness: brightness,
      ),
      child: MaterialApp(
        debugShowCheckedModeBanner: false,
        themeMode: themeMode,
        theme: buildBotFlowTheme(Brightness.light),
        darkTheme: buildBotFlowTheme(Brightness.dark),
        home: child,
      ),
    ),
  );
}

Future<void> _scrollToMaxExtent(WidgetTester tester, Finder scrollable) async {
  expect(scrollable, findsAtLeastNWidgets(1));
  final ScrollableState state = tester.state<ScrollableState>(scrollable.first);
  if (state.position.maxScrollExtent > 0) {
    state.position.jumpTo(state.position.maxScrollExtent);
    await tester.pumpUiFrames();
    if (state.position.maxScrollExtent > state.position.pixels) {
      state.position.jumpTo(state.position.maxScrollExtent);
      await tester.pumpUiFrames();
    }
  }
}

void _checkHitTestable(WidgetTester tester, Finder target, {String? reason}) {
  expect(target, findsOneWidget, reason: reason);
  final Offset center = tester.getCenter(target);
  final HitTestResult result = tester.hitTestOnBinding(center);
  final RenderObject targetRo = tester.renderObject(target);
  bool matched = false;
  for (final HitTestEntry entry in result.path) {
    final Object hitTarget = entry.target;
    if (hitTarget == targetRo) {
      matched = true;
      break;
    }
    if (hitTarget is RenderObject) {
      RenderObject? cursor = hitTarget;
      while (cursor != null) {
        if (cursor == targetRo) {
          matched = true;
          break;
        }
        cursor = cursor.parent;
      }
      if (matched) break;
    }
  }
  expect(matched, isTrue, reason: reason ?? 'Target $target not hit-testable');
}

Future<void> _expandDiagAndCheckDrawerReachable(WidgetTester tester) async {
  final Finder listFinder = find.byKey(const Key('left_drawer_list'));
  final Finder listScroll = find.descendant(
    of: listFinder,
    matching: find.byType(Scrollable),
  );
  await tester.scrollUntilVisible(
    find.byKey(const Key('client_diag_toggle')),
    180,
    scrollable: listScroll.first,
  );
  await tester.pumpUiFrames();
  await tester.tap(find.byKey(const Key('client_diag_toggle')));
  await tester.pumpUiFrames();
  await _scrollToMaxExtent(tester, listScroll);

  final Rect listViewport = tester.getRect(listFinder);
  final Finder dividerFinder = find.descendant(
    of: find.byType(PhoneLeftDrawer),
    matching: find.byType(Divider),
  );
  expect(dividerFinder, findsAtLeastNWidgets(1));
  final double dividerTop = tester.getRect(dividerFinder.last).top;
  final double upperBound =
      dividerTop < listViewport.bottom ? dividerTop : listViewport.bottom;

  final Finder copyBtn = find.byKey(const Key('client_diag_copy_btn'));
  expect(copyBtn, findsOneWidget);
  final Rect copyRect = tester.getRect(copyBtn);
  expect(copyRect.bottom, lessThanOrEqualTo(upperBound + 1.0));
  expect(copyRect.top, greaterThanOrEqualTo(listViewport.top - 1.0));
  _checkHitTestable(tester, copyBtn, reason: 'client_diag_copy_btn hit-testable');

  final Finder updateCard = find.byType(AppVersionUpdateCard);
  expect(updateCard, findsOneWidget);
  final Rect updateRect = tester.getRect(updateCard);
  expect(updateRect.bottom, lessThanOrEqualTo(upperBound + 1.0));
  expect(updateRect.top, greaterThanOrEqualTo(listViewport.top - 1.0));
  _checkHitTestable(
    tester,
    find.byKey(const Key('check_update_btn')),
    reason: 'AppVersionUpdateCard refresh button hit-testable',
  );
  expect(tester.takeException(), isNull);
}

SystemUiOverlayStyle _effectiveAppBarOverlayStyle(
  WidgetTester tester,
  Finder appBarFinder,
) {
  final Finder regionFinder = find.descendant(
    of: appBarFinder,
    matching: find.byType(AnnotatedRegion<SystemUiOverlayStyle>),
  );
  expect(regionFinder, findsAtLeastNWidgets(1));
  return tester
      .widget<AnnotatedRegion<SystemUiOverlayStyle>>(regionFinder.first)
      .value;
}

void _checkOverlayStyle(SystemUiOverlayStyle style, Brightness expectedIcon) {
  expect(style.statusBarColor, Colors.transparent);
  expect(style.systemNavigationBarColor, Colors.transparent);
  expect(style.systemNavigationBarDividerColor, Colors.transparent);
  expect(style.statusBarIconBrightness, expectedIcon);
  expect(style.systemNavigationBarIconBrightness, expectedIcon);
  expect(style.systemStatusBarContrastEnforced, isFalse);
  expect(style.systemNavigationBarContrastEnforced, isFalse);
}

Future<void> _verifyAll4ModesOnMountedSurface(
  WidgetTester tester,
  ProviderContainer container, {
  required Finder rootOverlayFinder,
  Finder? appBarFinder,
}) async {
  final List<({Brightness os, ThemeMode app, Brightness expectedIcons})> cases =
      <({Brightness os, ThemeMode app, Brightness expectedIcons})>[
    (os: Brightness.dark, app: ThemeMode.light, expectedIcons: Brightness.dark),
    (os: Brightness.light, app: ThemeMode.dark, expectedIcons: Brightness.light),
    (os: Brightness.dark, app: ThemeMode.system, expectedIcons: Brightness.light),
    (os: Brightness.light, app: ThemeMode.system, expectedIcons: Brightness.dark),
  ];
  for (final c in cases) {
    tester.platformDispatcher.platformBrightnessTestValue = c.os;
    await container.read(themeModeProvider.notifier).setThemeMode(c.app);
    await tester.pumpUiFrames();
    final SystemUiOverlayStyle rootStyle = tester
        .widget<AnnotatedRegion<SystemUiOverlayStyle>>(rootOverlayFinder)
        .value;
    _checkOverlayStyle(rootStyle, c.expectedIcons);
    if (appBarFinder != null) {
      _checkOverlayStyle(
        _effectiveAppBarOverlayStyle(tester, appBarFinder),
        c.expectedIcons,
      );
    }
  }
}

Future<void> _verifyIosUnchangedBotFlowApp(
  WidgetTester tester, {
  required Size size,
  required double dpr,
  required FakeViewPadding padding,
}) async {
  _bindViewport(
    tester,
    size,
    dpr,
    platform: TargetPlatform.iOS,
    padding: padding,
  );
  expect(
    buildBotFlowTheme(Brightness.dark).appBarTheme.systemOverlayStyle,
    isNull,
  );
  expect(
    buildBotFlowTheme(Brightness.light).appBarTheme.systemOverlayStyle,
    isNull,
  );
  expect(isAndroidPortablePlatform(), isFalse);

  await tester.pumpWidget(
    ProviderScope(
      key: UniqueKey(),
      overrides: buildTestFixtureOverrides(
        extra: <Override>[
          secureStorageChannelProvider
              .overrideWithValue(_InMemorySecureStorage()),
        ],
      ),
      child: const BotFlowPortableApp(),
    ),
  );
  await tester.pumpUiFrames();

  expect(find.byKey(const Key('android_root_system_ui_overlay')), findsNothing);
  expect(find.byKey(const Key('phone_shell_nav_inset_backdrop')), findsNothing);
  expect(
    Theme.of(tester.element(find.byType(Navigator).first))
        .appBarTheme
        .systemOverlayStyle,
    isNull,
  );
  expect(
    tester.widget<PhoneMasterStage>(find.byType(PhoneMasterStage)).bottomPadding,
    96,
  );

  await tester.tap(find.byKey(const Key('nav_bots')));
  await tester.pumpUiFrames();
  expect(
    tester.widget<PhoneBotsTab>(find.byType(PhoneBotsTab)).bottomPadding,
    112,
  );

  await tester.tap(find.byKey(const Key('nav_approvals')));
  await tester.pumpUiFrames();
  expect(
    tester
        .widget<PhoneApprovalActivityTab>(find.byType(PhoneApprovalActivityTab))
        .bottomPadding,
    92,
  );
  await tester.tap(find.byKey(const Key('approval_subtab_schedules')));
  await tester.pumpUiFrames();
  expect(
    tester.widget<SchedulesSubView>(find.byType(SchedulesSubView)).bottomPadding,
    14,
  );

  await tester.tap(find.byKey(const Key('nav_library')));
  await tester.pumpUiFrames();
  expect(
    tester
        .widget<LibraryExplorerView>(find.byType(LibraryExplorerView))
        .bottomPadding,
    96,
  );

  await tester.tap(find.byKey(const Key('nav_me_devices')));
  await tester.pumpUiFrames();
  expect(
    tester
        .widget<PhoneMeDevicesTab>(find.byType(PhoneMeDevicesTab))
        .bottomPadding,
    96,
  );
  final GridView devicesGrid = tester.widget<GridView>(
    find.byKey(const Key('phone_devices_grid')),
  );
  final SliverGridDelegateWithFixedCrossAxisCount delegate =
      devicesGrid.gridDelegate as SliverGridDelegateWithFixedCrossAxisCount;
  expect(delegate.mainAxisExtent, 194);

  // Open real PhoneShell._openSubpage (Drawer -> Usage) with 0 Android SafeArea wrapper
  tester.state<ScaffoldState>(find.byType(Scaffold).first).openDrawer();
  await tester.pumpUiFrames();
  final Finder drawerScroll = find.descendant(
    of: find.byKey(const Key('left_drawer_list')),
    matching: find.byType(Scrollable),
  );
  await tester.scrollUntilVisible(
    find.byKey(const Key('drawer_usage_tile')),
    180,
    scrollable: drawerScroll.first,
  );
  await tester.pumpUiFrames();
  await tester.tap(find.byKey(const Key('drawer_usage_tile')));
  await tester.pumpUiFrames();
  expect(find.byType(UsageTrendSubView), findsOneWidget);
  expect(
    find.ancestor(
      of: find.byType(UsageTrendSubView),
      matching: find.byType(SafeArea),
    ),
    findsNothing,
  );

  // Push PhoneSettingsPage + pushed VaultSubView -> 0 Android SafeArea, baseline Row (no Wrap)
  final NavigatorState nav = tester.state<NavigatorState>(
    find.byType(Navigator).first,
  );
  nav.push<void>(
    MaterialPageRoute<void>(builder: (_) => const PhoneSettingsPage()),
  );
  await tester.pumpUiFrames();
  expect(
    find.ancestor(
      of: find.byKey(const Key('phone_settings_list')),
      matching: find.byType(SafeArea),
    ),
    findsNothing,
  );
  final Finder settingsScroll = find.descendant(
    of: find.byKey(const Key('phone_settings_list')),
    matching: find.byType(Scrollable),
  );
  await tester.scrollUntilVisible(
    find.byKey(const Key('me_vault_tile')),
    200,
    scrollable: settingsScroll.first,
  );
  await tester.pumpUiFrames();
  await tester.tap(find.byKey(const Key('me_vault_tile')));
  await tester.pumpUiFrames();
  expect(find.byType(VaultSubView), findsOneWidget);
  expect(
    find.ancestor(
      of: find.byType(VaultSubView),
      matching: find.byType(SafeArea),
    ),
    findsNothing,
  );
  expect(
    find.ancestor(
      of: find.byKey(const Key('vault_bot_fill_term_101')),
      matching: find.byType(Wrap),
    ),
    findsNothing,
  );
  expect(tester.takeException(), isNull);
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  tearDown(() {
    debugDefaultTargetPlatformOverride = null;
  });

  group('TC-HW-01: botFlowSystemUiOverlayStyle unit contract', () {
    test('dark and light styles disable contrast scrims with matching polarity',
        () {
      _checkOverlayStyle(
        botFlowSystemUiOverlayStyle(Brightness.dark),
        Brightness.light,
      );
      expect(
        botFlowSystemUiOverlayStyle(Brightness.dark).statusBarBrightness,
        Brightness.dark,
      );
      _checkOverlayStyle(
        botFlowSystemUiOverlayStyle(Brightness.light),
        Brightness.dark,
      );
      expect(
        botFlowSystemUiOverlayStyle(Brightness.light).statusBarBrightness,
        Brightness.light,
      );
    });
  });

  group('TC-HW-02 (P1.3): ALL 4 ThemeMode/OS combos on root + mounted Settings, Usage & Vault AppBars',
      () {
    testWidgets(
      'OS Dark+App Light, OS Light+App Dark, OS Dark+Auto & OS Light+Auto verified on root, Settings, Usage & Vault',
      (WidgetTester tester) async {
        _bindViewport(tester, const Size(390, 844), 3.0);
        addTearDown(
          tester.platformDispatcher.clearPlatformBrightnessTestValue,
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              secureStorageChannelProvider
                  .overrideWithValue(_InMemorySecureStorage()),
              preloadedThemeModeProvider.overrideWithValue(ThemeMode.light),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const BotFlowPortableApp(),
          ),
        );
        await tester.pumpUiFrames();

        final Finder rootOverlay =
            find.byKey(const Key('android_root_system_ui_overlay'));
        expect(rootOverlay, findsOneWidget);

        // 1. Mounted BotFlowPortableApp root: all 4 combos
        await _verifyAll4ModesOnMountedSurface(
          tester,
          container,
          rootOverlayFinder: rootOverlay,
        );

        // 2. Mounted pushed PhoneSettingsPage AppBar: all 4 combos
        final NavigatorState nav = tester.state<NavigatorState>(
          find.byType(Navigator).first,
        );
        nav.push<void>(
          MaterialPageRoute<void>(builder: (_) => const PhoneSettingsPage()),
        );
        await tester.pumpUiFrames();
        await _verifyAll4ModesOnMountedSurface(
          tester,
          container,
          rootOverlayFinder: rootOverlay,
          appBarFinder: find.byType(AppBar).last,
        );

        // 3. Mounted pushed UsageTrendSubView AppBar: all 4 combos
        final Finder settingsScroll = find.descendant(
          of: find.byKey(const Key('phone_settings_list')),
          matching: find.byType(Scrollable),
        );
        await tester.scrollUntilVisible(
          find.byKey(const Key('me_usage_tile')),
          200,
          scrollable: settingsScroll.first,
        );
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('me_usage_tile')));
        await tester.pumpUiFrames();
        expect(find.byType(UsageTrendSubView), findsOneWidget);
        await _verifyAll4ModesOnMountedSurface(
          tester,
          container,
          rootOverlayFinder: rootOverlay,
          appBarFinder: find.byType(AppBar).last,
        );
        await tester.pageBack();
        await tester.pumpUiFrames();

        // 4. Mounted pushed VaultSubView AppBar: all 4 combos
        await tester.scrollUntilVisible(
          find.byKey(const Key('me_vault_tile')),
          200,
          scrollable: settingsScroll.first,
        );
        await tester.pumpUiFrames();
        await tester.tap(find.byKey(const Key('me_vault_tile')));
        await tester.pumpUiFrames();
        expect(find.byType(VaultSubView), findsOneWidget);
        await _verifyAll4ModesOnMountedSurface(
          tester,
          container,
          rootOverlayFinder: rootOverlay,
          appBarFinder: find.byType(AppBar).last,
        );
        expect(tester.takeException(), isNull);
      },
    );
  });

  group('TC-HW-04: Android XML + MainActivity static hygiene', () {
    test('4 styles.xml & MainActivity enforce contrast-false with 0 OEM hacks',
        () {
      const List<String> stylePaths = <String>[
        'android/app/src/main/res/values/styles.xml',
        'android/app/src/main/res/values-night/styles.xml',
        'android/app/src/main/res/values-v31/styles.xml',
        'android/app/src/main/res/values-night-v31/styles.xml',
      ];
      for (final String rel in stylePaths) {
        final File f = File(rel);
        expect(f.existsSync(), isTrue, reason: 'missing $rel');
        final String xml = f.readAsStringSync();
        expect(
          RegExp(r'android:navigationBarColor">@android:color/transparent')
              .allMatches(xml)
              .length,
          2,
        );
        expect(
          RegExp(r'android:enforceNavigationBarContrast">false')
              .allMatches(xml)
              .length,
          2,
        );
        expect(
          RegExp(r'android:enforceStatusBarContrast">false')
              .allMatches(xml)
              .length,
          2,
        );
      }

      final String kt = File(
        'android/app/src/main/kotlin/io/botflow/mobile/MainActivity.kt',
      ).readAsStringSync();
      expect(
        kt,
        contains('WindowCompat.setDecorFitsSystemWindows(window, false)'),
      );
      expect(kt, contains('window.isNavigationBarContrastEnforced = false'));
      expect(kt, contains('window.isStatusBarContrastEnforced = false'));
      expect(kt, contains('override fun onWindowFocusChanged(hasFocus: Boolean)'));
      expect(kt, isNot(contains('Build.MANUFACTURER')));
      expect(kt, isNot(contains('Build.BRAND')));
      expect(kt.toLowerCase(), isNot(contains('huawei')));
      expect(kt.toLowerCase(), isNot(contains('anco')));

      final String manifest =
          File('android/app/src/main/AndroidManifest.xml').readAsStringSync();
      expect(manifest, isNot(contains('usesCleartextTraffic="true"')));
    });
  });

  group('TC-HW-05 (P2): ALL 6/6 standalone Drawer cells + PhoneShell Drawer w/ hit-tests',
      () {
    testWidgets(
      'PhoneLeftDrawer inside PhoneShell Scaffold reaches copy + update card @ 360x640 + 48dp',
      (WidgetTester tester) async {
        _bindViewport(tester, const Size(360, 640), 2.0);
        await tester.pumpWidget(
          _wrapMedia(
            size: const Size(360, 640),
            dpr: 2.0,
            bottomPadding: 48,
            textScale: 1.3,
            child: const PhoneShell(),
          ),
        );
        await tester.pumpUiFrames();
        tester.state<ScaffoldState>(find.byType(Scaffold).first).openDrawer();
        await tester.pumpUiFrames();
        await _expandDiagAndCheckDrawerReachable(tester);
      },
    );

    for (final ({Size size, double ts}) cfg in <({Size size, double ts})>[
      (size: const Size(360, 640), ts: 1.0),
      (size: const Size(360, 640), ts: 1.3),
      (size: const Size(390, 844), ts: 1.0),
      (size: const Size(390, 844), ts: 1.3),
      (size: const Size(420, 948), ts: 1.0),
      (size: const Size(420, 948), ts: 1.3),
    ]) {
      testWidgets(
        'Standalone PhoneLeftDrawer expanded diag + AppVersionUpdateCard hit-testable @ ${cfg.size} ts=${cfg.ts}',
        (WidgetTester tester) async {
          _bindViewport(tester, cfg.size, 2.0);
          await tester.pumpWidget(
            _wrapMedia(
              size: cfg.size,
              dpr: 2.0,
              bottomPadding: 48,
              textScale: cfg.ts,
              child: Scaffold(
                body: PhoneLeftDrawer(onOpenSubpage: (_, __) {}),
              ),
            ),
          );
          await tester.pumpUiFrames();
          await _expandDiagAndCheckDrawerReachable(tester);
        },
      );
    }
  });

  group('TC-HW-06 (P1.4): Negative iOS phone (390x844) & iPad tablet (820x1180) on real BotFlowPortableApp',
      () {
    testWidgets(
      'BotFlowPortableApp root on iOS phone (390x844, 34dp inset) preserves overlay, 5 tabs, grid extent & pushed subpages',
      (WidgetTester tester) async {
        await _verifyIosUnchangedBotFlowApp(
          tester,
          size: const Size(390, 844),
          dpr: 3.0,
          padding: const FakeViewPadding(top: 141, bottom: 102),
        );
      },
    );

    testWidgets(
      'BotFlowPortableApp root on iPad tablet (820x1180, 20dp inset) preserves overlay, 5 tabs, grid extent & pushed subpages',
      (WidgetTester tester) async {
        await _verifyIosUnchangedBotFlowApp(
          tester,
          size: const Size(820, 1180),
          dpr: 2.0,
          padding: const FakeViewPadding(top: 48, bottom: 40),
        );
      },
    );
  });
}

import 'dart:typed_data';

import 'package:botflow_portable/layouts/phone/phone_approval_activity_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_bots_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_fullscreen_chat_view.dart';
import 'package:botflow_portable/layouts/phone/phone_master_stage.dart';
import 'package:botflow_portable/layouts/phone/phone_me_devices_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_settings_page.dart';
import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/files_state.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/app_version_update_card.dart';
import 'package:botflow_portable/shared/widgets/drawer_subpages.dart';
import 'package:botflow_portable/shared/widgets/library_vault_views.dart';
import 'package:flutter/foundation.dart' show debugDefaultTargetPlatformOverride;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/rendering.dart' show HitTestEntry, HitTestResult;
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

List<Override> _populatedOverrides({ThemeMode themeMode = ThemeMode.dark}) {
  final WorkspaceState baseWs = buildInitialWorkspaceState();
  final List<ProjectItem> projects = <ProjectItem>[
    ...baseWs.projects,
    for (int i = 3; i <= 12; i++)
      ProjectItem(
        id: i,
        name: '多端适配项目 $i',
        managerBotId: 101,
        stages: const <ProjectStage>[
          ProjectStage(id: 's1', title: '导航栏避让验证', completed: true),
        ],
      ),
  ];
  final List<BotItem> bots = <BotItem>[
    ...baseWs.bots,
    for (int i = 1; i <= 10; i++)
      BotItem(
        id: 200 + i,
        projId: 1,
        groupId: 0,
        name: '专项研发 Bot $i',
        roleTitle: '便携端研发',
        vendorId: 'claude',
        modelId: 'claude-sonnet-4-5',
        permMode: 'default',
        execDeviceId: 'dev-mac-m4',
        bindEpoch: 1,
      ),
  ];
  final WorkspaceState denseWs = baseWs.copyWith(projects: projects, bots: bots);

  final TodosTasksState baseTt = buildInitialTodosTasksState();
  final TodosTasksState denseTt = baseTt.copyWith(
    todos: <ApprovalTodoItem>[
      ...baseTt.todos,
      for (int i = 4; i <= 12; i++)
        ApprovalTodoItem(
          todoId: 'todo-dense-$i',
          projId: 1,
          convId: 101,
          botName: '专项研发 Bot $i',
          kind: 'tool_exec',
          title: '待审批用例条目 $i',
          detail: '验证 48dp 三键导航末行完整可见与可点 $i',
          createdAtLabel: '$i 分钟前',
        ),
    ],
    decisions: <PendingDecisionItem>[
      ...baseTt.decisions,
      for (int i = 2; i <= 10; i++)
        PendingDecisionItem(
          id: 'dec-$i',
          projId: 1,
          title: '跨机决策条目 $i',
          prompt: '确认跨设备导航栏避让策略方案 $i',
          options: const <String>['A. 方案一', 'B. 方案二'],
          botName: '架构师 Bot',
        ),
    ],
    schedules: <PortableScheduleItem>[
      ...baseTt.schedules,
      for (int i = 2; i <= 12; i++)
        PortableScheduleItem(
          id: i,
          name: '定时巡检任务 $i',
          cronExpr: '0 ${i % 24} * * *',
          botName: '质检门禁 Bot',
          enabled: true,
        ),
    ],
    vaultItems: <VaultMetadataItem>[
      ...baseTt.vaultItems,
      for (int i = 2; i <= 10; i++)
        VaultMetadataItem(
          id: 'v$i',
          label: '凭据条目 $i',
          scope: '全局项目',
          updatedAtLabel: '$i 天前',
        ),
    ],
  );

  final FilesState baseFiles = buildInitialFilesState();
  final FilesState denseFiles = FilesState(
    items: <LibraryAttachment>[
      ...baseFiles.items,
      for (int i = 4; i <= 14; i++)
        LibraryAttachment(
          id: 'att-dense-$i',
          projId: 1,
          botId: 101,
          fileName: 'dense-report-$i.zip',
          mimeType: 'application/zip',
          sizeBytes: 1024 * i,
          sha256Hex: 'deadbeef00$i',
          createdAtLabel: '$i 小时前',
        ),
    ],
  );

  final ClusterState baseCluster = buildInitialClusterState();
  final ClusterState denseCluster = baseCluster.copyWith(
    nodes: <ClusterNode>[
      ...baseCluster.nodes,
      for (int i = 1; i <= 6; i++)
        ClusterNode(
          deviceId: 'dev-dense-$i',
          displayName: '测试主机节点-$i',
          osLabel: 'Linux x64',
          nodeTier: 20,
          formFactor: DeviceFormFactor.desktop,
          online: true,
          rttMs: 4 + i,
        ),
      for (int i = 1; i <= 4; i++)
        ClusterNode(
          deviceId: 'dev-offline-$i',
          displayName: '离线算力节点-$i',
          osLabel: 'Windows x64',
          nodeTier: 20,
          formFactor: DeviceFormFactor.desktop,
          online: false,
          rttMs: 0,
        ),
    ],
  );

  return buildTestFixtureOverrides(
    extra: <Override>[
      secureStorageChannelProvider.overrideWithValue(_InMemorySecureStorage()),
      preloadedThemeModeProvider.overrideWithValue(themeMode),
      workspaceProvider.overrideWith(
        (Ref ref) => WorkspaceNotifier(
          denseWs,
          rpc: ref.watch(primaryConnectorProvider),
          catalogVendorsReader: () => ref.read(liveCatalogVendorsProvider),
        ),
      ),
      todosTasksProvider.overrideWith(
        (Ref ref) => TodosTasksNotifier(
          denseTt,
          rpc: ref.watch(primaryConnectorProvider),
        ),
      ),
      filesProvider.overrideWith((Ref ref) => FilesNotifier(denseFiles)),
      clusterProvider.overrideWith(
        (Ref ref) => ClusterNotifier(
          denseCluster,
          rpc: ref.watch(primaryConnectorProvider),
        ),
      ),
    ],
  );
}

void _bindAndroidViewport(WidgetTester tester, Size logicalSize, double dpr) {
  debugDefaultTargetPlatformOverride = TargetPlatform.android;
  tester.view.physicalSize =
      Size(logicalSize.width * dpr, logicalSize.height * dpr);
  tester.view.devicePixelRatio = dpr;
  addTearDown(() {
    debugDefaultTargetPlatformOverride = null;
    tester.view.resetPhysicalSize();
    tester.view.resetDevicePixelRatio();
  });
}

Future<void> _scrollToMaxExtent(WidgetTester tester, Finder scrollable) async {
  expect(scrollable, findsAtLeastNWidgets(1));
  final ScrollableState state = tester.state<ScrollableState>(scrollable.first);
  expect(
    state.position.maxScrollExtent,
    greaterThan(0),
    reason: 'Populated list must exceed viewport height and require scrolling',
  );
  for (int i = 0; i < 5; i++) {
    final double target = state.position.maxScrollExtent;
    state.position.jumpTo(target);
    await tester.pumpUiFrames();
    if ((state.position.maxScrollExtent - state.position.pixels).abs() <= 0.5) {
      break;
    }
  }
  expect(
    (state.position.maxScrollExtent - state.position.pixels).abs(),
    lessThanOrEqualTo(0.5),
    reason: 'Scrollable must settle at exact maxScrollExtent',
  );
}

void _checkCardClearAndHitTestable(
  WidgetTester tester,
  Finder cardFinder, {
  required double clearanceTop,
  required String label,
  Finder? hitTarget,
}) {
  expect(cardFinder, findsAtLeastNWidgets(1), reason: '$label card rendered');
  final Finder singleCard = cardFinder.last;
  final Rect cardRect = tester.getRect(singleCard);
  expect(
    cardRect.bottom,
    lessThanOrEqualTo(clearanceTop + 1.0),
    reason:
        '$label full-card bottom=${cardRect.bottom} overlaps clearanceTop=$clearanceTop',
  );
  final Finder target = (hitTarget ?? singleCard).last;
  expect(target, findsAtLeastNWidgets(1), reason: '$label hit target rendered');
  final Offset center = tester.getCenter(target);
  final HitTestResult result = tester.hitTestOnBinding(center);
  final RenderObject targetRo = tester.renderObject(target);
  bool matched = false;
  for (final HitTestEntry entry in result.path) {
    final Object hitObj = entry.target;
    if (hitObj == targetRo) {
      matched = true;
      break;
    }
    if (hitObj is RenderObject) {
      RenderObject? cursor = hitObj;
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
  expect(matched, isTrue, reason: '$label not hit-testable at $center');
}

typedef _MatrixCell = ({
  String label,
  Size size,
  double dpr,
  double inset,
  double ts,
  bool dark,
});

Widget _buildMatrixApp(_MatrixCell cell, Widget home) {
  final ThemeMode mode = cell.dark ? ThemeMode.dark : ThemeMode.light;
  return ProviderScope(
    key: UniqueKey(),
    overrides: _populatedOverrides(themeMode: mode),
    child: MediaQuery(
      data: MediaQueryData(
        size: cell.size,
        devicePixelRatio: cell.dpr,
        padding: EdgeInsets.only(top: 24, bottom: cell.inset),
        viewPadding: EdgeInsets.only(top: 24, bottom: cell.inset),
        textScaler: TextScaler.linear(cell.ts),
        platformBrightness: cell.dark ? Brightness.dark : Brightness.light,
      ),
      child: MaterialApp(
        debugShowCheckedModeBanner: false,
        themeMode: mode,
        theme: buildBotFlowTheme(Brightness.light),
        darkTheme: buildBotFlowTheme(Brightness.dark),
        home: home,
      ),
    ),
  );
}

Future<void> _verifyShellAll5TabsCell(
  WidgetTester tester,
  _MatrixCell cell,
) async {
  _bindAndroidViewport(tester, cell.size, cell.dpr);
  await tester.pumpWidget(_buildMatrixApp(cell, const PhoneShell()));
  await tester.pumpUiFrames();
  expect(tester.takeException(), isNull);

  // Backdrop check
  final Finder backdrop =
      find.byKey(const Key('phone_shell_nav_inset_backdrop'));
  if (cell.inset > 0) {
    expect(backdrop, findsOneWidget);
    expect(tester.widget<ColoredBox>(backdrop).color, BfPalette.bg(cell.dark));
    final Rect bgRect = tester.getRect(backdrop);
    expect(bgRect.height, closeTo(cell.inset, 0.5));
    expect(bgRect.bottom, closeTo(cell.size.height, 0.5));
  } else {
    expect(backdrop, findsNothing);
  }

  final Rect dockRect = tester.getRect(find.byKey(const Key('bottom_dock_bar')));
  if (cell.inset >= 48) {
    expect(dockRect.height, greaterThanOrEqualTo(118.0));
  }
  final double dockTop = dockRect.top;

  // Tab 2: Home (full BfSurfaceCard of last project)
  expect(
    tester.widget<PhoneMasterStage>(find.byType(PhoneMasterStage)).bottomPadding,
    closeTo(96 + cell.inset, 0.1),
  );
  await _scrollToMaxExtent(
    tester,
    find.descendant(
      of: find.byKey(const Key('phone_master_stage')),
      matching: find.byType(Scrollable),
    ),
  );
  _checkCardClearAndHitTestable(
    tester,
    find.ancestor(
      of: find.text('多端适配项目 12'),
      matching: find.byType(BfSurfaceCard),
    ),
    clearanceTop: dockTop,
    label: '${cell.label} Home final project card',
  );

  // Tab 0: Bots (full BfSurfaceCard of last accordion section)
  await tester.tap(find.byKey(const Key('nav_bots')));
  await tester.pumpUiFrames();
  expect(
    tester.widget<PhoneBotsTab>(find.byType(PhoneBotsTab)).bottomPadding,
    closeTo(112 + cell.inset, 0.1),
  );
  await _scrollToMaxExtent(
    tester,
    find.descendant(
      of: find.byKey(const Key('bots_tab_list')),
      matching: find.byType(Scrollable),
    ),
  );
  _checkCardClearAndHitTestable(
    tester,
    find.ancestor(
      of: find.text('多端适配项目 12'),
      matching: find.byType(Column),
    ).first,
    clearanceTop: dockTop,
    label: '${cell.label} Bots final project section',
    hitTarget: find.text('多端适配项目 12'),
  );

  // Tab 1: Approvals — ALL 3 sub-tabs (Inbox, Decisions, Schedules full cards)
  await tester.tap(find.byKey(const Key('nav_approvals')));
  await tester.pumpUiFrames();
  expect(
    tester
        .widget<PhoneApprovalActivityTab>(find.byType(PhoneApprovalActivityTab))
        .bottomPadding,
    closeTo(92 + cell.inset, 0.1),
  );
  await _scrollToMaxExtent(
    tester,
    find.descendant(
      of: find.byType(PhoneApprovalActivityTab),
      matching: find.byType(Scrollable),
    ),
  );
  _checkCardClearAndHitTestable(
    tester,
    find.byKey(const Key('vault_6420_card')),
    clearanceTop: dockTop,
    label: '${cell.label} Approvals Inbox final card',
  );

  await tester.tap(find.byKey(const Key('approval_subtab_decisions')));
  await tester.pumpUiFrames();
  await _scrollToMaxExtent(
    tester,
    find.descendant(
      of: find.byKey(const Key('approval_decisions_list')),
      matching: find.byType(Scrollable),
    ),
  );
  _checkCardClearAndHitTestable(
    tester,
    find.byKey(const Key('decision_card_dec-10')),
    clearanceTop: dockTop,
    label: '${cell.label} Approvals Decisions final card',
  );

  await tester.tap(find.byKey(const Key('approval_subtab_schedules')));
  await tester.pumpUiFrames();
  expect(
    tester.widget<SchedulesSubView>(find.byType(SchedulesSubView)).bottomPadding,
    closeTo(92 + cell.inset, 0.1),
  );
  await _scrollToMaxExtent(
    tester,
    find.descendant(
      of: find.byKey(const Key('schedules_sub_view')),
      matching: find.byType(Scrollable),
    ),
  );
  _checkCardClearAndHitTestable(
    tester,
    find.ancestor(
      of: find.text('定时巡检任务 12'),
      matching: find.byType(BfSurfaceCard),
    ),
    clearanceTop: dockTop,
    label: '${cell.label} Approvals Schedules final card',
  );

  // Tab 3: Docs (full BfSurfaceCard of last file row)
  await tester.tap(find.byKey(const Key('nav_library')));
  await tester.pumpUiFrames();
  expect(
    tester
        .widget<LibraryExplorerView>(find.byType(LibraryExplorerView))
        .bottomPadding,
    closeTo(96 + cell.inset, 0.1),
  );
  await _scrollToMaxExtent(
    tester,
    find.descendant(
      of: find.byKey(const Key('library_files_list')),
      matching: find.byType(Scrollable),
    ),
  );
  _checkCardClearAndHitTestable(
    tester,
    find.ancestor(
      of: find.text('dense-report-14.zip'),
      matching: find.byType(BfSurfaceCard),
    ),
    clearanceTop: dockTop,
    label: '${cell.label} Docs final file card',
  );

  // Tab 4: Devices — expand offline GridView (174+extraCardHeight) + TRUE FINAL portables card
  await tester.tap(find.byKey(const Key('nav_me_devices')));
  await tester.pumpUiFrames();
  expect(
    tester
        .widget<PhoneMeDevicesTab>(find.byType(PhoneMeDevicesTab))
        .bottomPadding,
    closeTo(96 + cell.inset, 0.1),
  );
  final Finder devicesScroll = find.descendant(
    of: find.byType(PhoneMeDevicesTab),
    matching: find.byType(Scrollable),
  );
  await tester.scrollUntilVisible(
    find.byKey(const Key('phone_devices_offline_toggle')),
    200,
    scrollable: devicesScroll.first,
  );
  await tester.pumpUiFrames();
  await tester.tap(find.byKey(const Key('phone_devices_offline_toggle')));
  await tester.pumpUiFrames();
  final double expectedExtra = (cell.ts.clamp(1.0, 2.0) - 1.0) * 44.0;
  final Finder offlineGridFinder = find.descendant(
    of: find.byKey(const Key('phone_devices_offline_section')),
    matching: find.byType(GridView),
  );
  expect(offlineGridFinder, findsOneWidget);
  final SliverGridDelegateWithFixedCrossAxisCount offlineDelegate =
      tester.widget<GridView>(offlineGridFinder).gridDelegate
          as SliverGridDelegateWithFixedCrossAxisCount;
  expect(offlineDelegate.mainAxisExtent, closeTo(174 + expectedExtra, 0.1));
  expect(tester.takeException(), isNull);

  await _scrollToMaxExtent(tester, devicesScroll);
  final Finder portablesCard =
      find.byKey(const Key('phone_devices_portables_card'));
  _checkCardClearAndHitTestable(
    tester,
    portablesCard,
    clearanceTop: dockTop,
    label: '${cell.label} Devices final portables card',
    hitTarget: find.descendant(
      of: portablesCard,
      matching: find.byType(ListTile),
    ),
  );
  expect(tester.takeException(), isNull);
}

Future<void> _verifySettingsUsageVaultCell(
  WidgetTester tester,
  _MatrixCell cell,
) async {
  final double navTop = cell.size.height - cell.inset;
  _bindAndroidViewport(tester, cell.size, cell.dpr);

  await tester.pumpWidget(_buildMatrixApp(cell, const PhoneSettingsPage()));
  await tester.pumpUiFrames();

  // PhoneSettingsPage full final card + check_update_btn
  final Finder settingsScroll = find.descendant(
    of: find.byKey(const Key('phone_settings_list')),
    matching: find.byType(Scrollable),
  );
  await _scrollToMaxExtent(tester, settingsScroll);
  _checkCardClearAndHitTestable(
    tester,
    find.byType(AppVersionUpdateCard),
    clearanceTop: navTop,
    label: '${cell.label} Settings final card',
    hitTarget: find.byKey(const Key('check_update_btn')),
  );
  expect(tester.takeException(), isNull);

  // Usage (BF-702) full final section card + toggle
  await tester.scrollUntilVisible(
    find.byKey(const Key('me_usage_tile')),
    -200,
    scrollable: settingsScroll.first,
  );
  await tester.pumpUiFrames();
  await tester.tap(find.byKey(const Key('me_usage_tile')));
  await tester.pumpUiFrames();
  await _scrollToMaxExtent(
    tester,
    find.descendant(
      of: find.byKey(const Key('usage_trend_sub_view')),
      matching: find.byType(Scrollable),
    ),
  );
  _checkCardClearAndHitTestable(
    tester,
    find.byKey(const Key('usage_daily_rows_section')),
    clearanceTop: navTop,
    label: '${cell.label} Usage final daily section card',
    hitTarget: find.byKey(const Key('usage_daily_rows_toggle')),
  );
  expect(tester.takeException(), isNull);
  await tester.pageBack();
  await tester.pumpUiFrames();

  // Vault (BF-715) TRUE FINAL WRAPPED CONTROL: vault_bot_fill_browser_210 + enclosing Container card
  await tester.scrollUntilVisible(
    find.byKey(const Key('me_vault_tile')),
    200,
    scrollable: settingsScroll.first,
  );
  await tester.pumpUiFrames();
  await tester.tap(find.byKey(const Key('me_vault_tile')));
  await tester.pumpUiFrames();
  await _scrollToMaxExtent(
    tester,
    find.descendant(
      of: find.byType(VaultSubView),
      matching: find.byType(Scrollable),
    ),
  );
  final Finder browserSwitch =
      find.byKey(const Key('vault_bot_fill_browser_210'));
  _checkCardClearAndHitTestable(
    tester,
    find.ancestor(of: browserSwitch, matching: find.byType(Container)).first,
    clearanceTop: navTop,
    label: '${cell.label} Vault final bot card (wrapped browser switch)',
    hitTarget: browserSwitch,
  );
  expect(tester.takeException(), isNull);

  // PhoneFullscreenChatView (Chat route) composer clearance, hit-test & 0 overflow on this cell
  final BotItem bot = buildInitialWorkspaceState().bots.first;
  await tester.pumpWidget(
    _buildMatrixApp(
      cell,
      Scaffold(
        body: PhoneFullscreenChatView(
          bot: bot,
          convId: 101,
          onBack: () {},
          onTapBotSpace: () {},
          onSelectConversation: (_) {},
          onOpenStreamRemote: (_) {},
        ),
      ),
    ),
  );
  await tester.pumpUiFrames();
  _checkCardClearAndHitTestable(
    tester,
    find.byType(TextField).first,
    clearanceTop: navTop,
    label: '${cell.label} PhoneFullscreenChatView composer',
  );
  expect(tester.takeException(), isNull);
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  tearDown(() {
    debugDefaultTargetPlatformOverride = null;
  });

  final List<_MatrixCell> allCells = <_MatrixCell>[
    (label: '360x640@2.0x-0dp-1.0x-dark', size: const Size(360, 640), dpr: 2.0, inset: 0, ts: 1.0, dark: true),
    (label: '360x640@2.0x-18dp-1.3x-light', size: const Size(360, 640), dpr: 2.0, inset: 18, ts: 1.3, dark: false),
    (label: '360x640@2.0x-48dp-1.3x-dark', size: const Size(360, 640), dpr: 2.0, inset: 48, ts: 1.3, dark: true),
    (label: '390x844@3.0x-24dp-1.0x-dark', size: const Size(390, 844), dpr: 3.0, inset: 24, ts: 1.0, dark: true),
    (label: '390x844@3.0x-48dp-1.3x-light', size: const Size(390, 844), dpr: 3.0, inset: 48, ts: 1.3, dark: false),
    (label: '420x948@3.0x-48dp-1.3x-dark', size: const Size(420, 948), dpr: 3.0, inset: 48, ts: 1.3, dark: true),
    (label: '360x792@3.0x-48dp-1.3x-dark', size: const Size(360, 792), dpr: 3.0, inset: 48, ts: 1.3, dark: true),
    (label: '360x792@3.5x-24dp-1.3x-light', size: const Size(360, 792), dpr: 3.5, inset: 24, ts: 1.3, dark: false),
  ];

  group('TC-HW-03 (P1.1): Full 5-tab + Settings/Usage/Vault full-card clearance across ALL 8 matrix cells',
      () {
    for (final _MatrixCell cell in allCells) {
      testWidgets('ALL 5 tabs + backdrop full-card clearance on ${cell.label}',
          (WidgetTester tester) => _verifyShellAll5TabsCell(tester, cell));
      testWidgets('Settings/Usage/Vault full-card clearance on ${cell.label}',
          (WidgetTester tester) => _verifySettingsUsageVaultCell(tester, cell));
    }
  });

  group('TC-HW-03 (P1.2): Single mounted PhoneFullscreenChatView IME 0 -> 320 -> 0',
      () {
    testWidgets(
      'preserves viewPadding & typed draft without remounting across viewInsets.bottom 0->320->0',
      (WidgetTester tester) async {
        const Size viewport = Size(360, 640);
        const double navInset = 48;
        _bindAndroidViewport(tester, viewport, 2.0);
        final ValueNotifier<double> imeInset = ValueNotifier<double>(0);
        addTearDown(imeInset.dispose);

        final BotItem bot = buildInitialWorkspaceState().bots.first;
        await tester.pumpWidget(
          ProviderScope(
            key: UniqueKey(),
            overrides: _populatedOverrides(),
            child: ValueListenableBuilder<double>(
              valueListenable: imeInset,
              builder: (BuildContext _, double kbHeight, Widget? child) {
                final double effectivePaddingBottom =
                    kbHeight > 0 ? 0.0 : navInset;
                return MediaQuery(
                  data: MediaQueryData(
                    size: viewport,
                    devicePixelRatio: 2.0,
                    padding: EdgeInsets.only(
                      top: 24,
                      bottom: effectivePaddingBottom,
                    ),
                    viewPadding: const EdgeInsets.only(
                      top: 24,
                      bottom: navInset,
                    ),
                    viewInsets: EdgeInsets.only(bottom: kbHeight),
                    textScaler: const TextScaler.linear(1.0),
                    platformBrightness: Brightness.dark,
                  ),
                  child: child!,
                );
              },
              child: MaterialApp(
                debugShowCheckedModeBanner: false,
                themeMode: ThemeMode.dark,
                theme: buildBotFlowTheme(Brightness.light),
                darkTheme: buildBotFlowTheme(Brightness.dark),
                home: Scaffold(
                  body: PhoneFullscreenChatView(
                    bot: bot,
                    convId: 101,
                    onBack: () {},
                    onTapBotSpace: () {},
                    onSelectConversation: (_) {},
                    onOpenStreamRemote: (_) {},
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        final State initialChatState =
            tester.state(find.byType(PhoneFullscreenChatView));
        final Finder inputFinder = find.byType(TextField).first;
        await tester.enterText(inputFinder, 'BF-739 IME draft preserved');
        await tester.pumpUiFrames();

        final Rect baselineRect = tester.getRect(inputFinder);
        expect(
          baselineRect.bottom,
          lessThanOrEqualTo(viewport.height - navInset + 1.0),
        );

        imeInset.value = 320;
        await tester.pumpUiFrames();
        expect(
          tester.state(find.byType(PhoneFullscreenChatView)),
          same(initialChatState),
        );
        expect(
          tester.getRect(inputFinder).bottom,
          lessThanOrEqualTo(viewport.height - 320 + 1.0),
        );
        expect(
          tester.widget<TextField>(inputFinder).controller?.text,
          'BF-739 IME draft preserved',
        );
        expect(tester.takeException(), isNull);

        imeInset.value = 0;
        await tester.pumpUiFrames();
        expect(
          tester.state(find.byType(PhoneFullscreenChatView)),
          same(initialChatState),
        );
        expect(
          tester.getRect(inputFinder).bottom,
          closeTo(baselineRect.bottom, 1.0),
        );
        expect(
          tester.widget<TextField>(inputFinder).controller?.text,
          'BF-739 IME draft preserved',
        );
        expect(tester.takeException(), isNull);
      },
    );
  });
}

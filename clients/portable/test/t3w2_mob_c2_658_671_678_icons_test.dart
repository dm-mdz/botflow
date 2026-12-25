import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_bots_row_widgets.dart';
import 'package:botflow_portable/layouts/phone/phone_bots_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_bottom_dock.dart';
import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/shared/proto/gen/vendors.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/conv_unread_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_linear_icons.dart';
import 'package:botflow_portable/shared/widgets/composer_model_popover.dart';

class _CatalogMockRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  Completer<void>? gateFirstDesktopHostLocal;
  int desktopHostLocalCalls = 0;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{'method': method, 'params': params});
    if (method == 'catalog.list') {
      final String dev = (params['device_id'] ?? '').toString();
      if (dev == 'dev_desktop_win_01') {
        return <String, Object?>{
          'ok': true,
          'device_id': 'dev_desktop_win_01',
          'target_device_id': 'dev_desktop_win_01',
          'catalog_source': 'peer_proxy',
          'target_offline': false,
          'vendors': <Object?>[
            <String, Object?>{
              'id': 'agy',
              'label': 'Antigravity',
              'models_live': true,
              'live_models': <Object?>[
                for (int i = 1; i <= 23; i++) <String, Object?>{'id': 'agy-model-$i'},
              ],
            },
          ],
        };
      }
      if (dev == 'desktop-win-01-local') {
        desktopHostLocalCalls += 1;
        if (desktopHostLocalCalls == 1 && gateFirstDesktopHostLocal != null) {
          await gateFirstDesktopHostLocal!.future;
        }
        return <String, Object?>{
          'ok': true,
          'device_id': 'desktop-win-01-local',
          'target_device_id': 'desktop-win-01-local',
          'catalog_source': 'local',
          'target_offline': false,
          'vendors': <Object?>[
            <String, Object?>{
              'id': 'agy',
              'label': 'Antigravity',
              'models_live': true,
              'live_models': <Object?>[
                <String, Object?>{'id': 'desktop-win-01-local-neon-$desktopHostLocalCalls'},
                <String, Object?>{'id': 'desktop-win-01-local-neon-${desktopHostLocalCalls + 1}'},
              ],
            },
          ],
        };
      }
      if (dev == 'macpc-2') {
        return <String, Object?>{
          'ok': true,
          'device_id': 'macpc-2',
          'target_device_id': 'macpc-2',
          'catalog_source': 'peer_proxy',
          'target_offline': false,
          'vendors': <Object?>[
            <String, Object?>{
              'id': 'agy',
              'label': 'Antigravity',
              'models_live': true,
              'live_models': <Object?>[
                <String, Object?>{'id': 'macpc-remote-only-1'},
              ],
            },
          ],
        };
      }
      if (dev.isEmpty) {
        return <String, Object?>{
          'ok': true,
          'catalog_source': 'static_fallback',
          'target_offline': false,
          'vendors': <Object?>[],
        };
      }
      if (dev == 'dev_offline') {
        return <String, Object?>{
          'ok': true,
          'device_id': 'dev_mac',
          'target_device_id': 'dev_offline',
          'catalog_source': 'primary_fallback',
          'target_offline': true,
          'vendors': <Object?>[
            <String, Object?>{
              'id': 'agy',
              'models_live': true,
              'live_models': <Object?>[<String, Object?>{'id': 'mac-fallback-1'}],
            },
          ],
        };
      }
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      <String, Object?>{'ok': true};
}

void main() {
  testWidgets('MOB-S4-C2: BfIconKind.cornerDownLeft renders cleanly without throwing',
      (WidgetTester tester) async {
    await tester.pumpWidget(
      const MaterialApp(
        home: Scaffold(
          body: Center(child: BfLinearIcon(BfIconKind.cornerDownLeft, size: 18)),
        ),
      ),
    );
    expect(find.byType(BfLinearIcon), findsOneWidget);
  });

  test('BF-658-MOBILE: CatalogModelsNotifier routes per-device catalog and handles target_offline & push',
      () async {
    final _CatalogMockRpc rpc = _CatalogMockRpc();
    final CatalogModelsNotifier notifier =
        CatalogModelsNotifier(const CatalogModelsState.empty(), rpc: rpc);

    final bool okDesktopHost = await notifier.refreshFromCatalog(deviceId: 'dev_desktop_win_01');
    expect(okDesktopHost, isTrue);
    final List<VendorSpec> desktopHostVendors =
        notifier.state.resolveVendors(deviceId: 'dev_desktop_win_01');
    final VendorSpec agy = desktopHostVendors.firstWhere((VendorSpec v) => v.id == 'agy');
    expect(agy.models.length, equals(23));
    expect(notifier.state.catalogSourceFor('dev_desktop_win_01'), equals('peer_proxy'));
    expect(notifier.state.isDeviceOffline('dev_desktop_win_01'), isFalse);

    await notifier.refreshFromCatalog(deviceId: 'dev_offline');
    expect(notifier.state.isDeviceOffline('dev_offline'), isTrue);
    expect(notifier.state.catalogSourceFor('dev_offline'), equals('primary_fallback'));

    // TOPIC_ACCT push triggers targeted device refresh.
    final int beforePush = rpc.calls.length;
    notifier.applyAcctPush(<String, Object?>{
      'event': 'catalog_models_updated',
      'device_id': 'dev_desktop_win_01',
      'model_count': 23,
    });
    await Future<void>.delayed(Duration.zero);
    expect(rpc.calls.length, greaterThan(beforePush));
  });

  test(
      'BF-658-MOBILE P1-1: local device_id push updates top-level overlaysByVendor after cold start without remote peer_proxy clobber',
      () async {
    final _CatalogMockRpc rpc = _CatalogMockRpc();
    final CatalogModelsNotifier notifier =
        CatalogModelsNotifier(const CatalogModelsState.empty(), rpc: rpc);

    // (a) Cold-start empty unscoped refresh marks loaded=true with empty overlaysByVendor.
    final bool okCold = await notifier.refreshFromCatalog();
    expect(okCold, isTrue);
    expect(notifier.state.loaded, isTrue);
    expect(notifier.state.overlaysByVendor, isEmpty);

    // (b) Subsequent TOPIC_ACCT catalog_models_updated carrying non-empty local device_id
    // returns catalog_source='local', target_offline=false -> updates BOTH byDeviceId AND top-level.
    notifier.applyAcctPush(<String, Object?>{
      'event': 'catalog_models_updated',
      'device_id': 'desktop-win-01-local',
      'model_count': 2,
    });
    await Future<void>.delayed(Duration.zero);

    final DeviceCatalogSnapshot? localSnap = notifier.state.byDeviceId['desktop-win-01-local'];
    expect(localSnap, isNotNull);
    expect(localSnap!.catalogSource, equals('local'));
    expect(
      localSnap.overlaysByVendor['agy']?.models.map((VendorModelSpec m) => m.id).toList(),
      equals(<String>['desktop-win-01-local-neon-1', 'desktop-win-01-local-neon-2']),
    );
    expect(
      notifier.state.overlaysByVendor['agy']?.models.map((VendorModelSpec m) => m.id).toList(),
      equals(<String>['desktop-win-01-local-neon-1', 'desktop-win-01-local-neon-2']),
    );
    final VendorSpec unscopedAgy =
        notifier.state.resolveVendors().firstWhere((VendorSpec v) => v.id == 'agy');
    expect(
      unscopedAgy.models.map((VendorModelSpec m) => m.id).toList(),
      equals(<String>['desktop-win-01-local-neon-1', 'desktop-win-01-local-neon-2']),
    );

    // (c) Subsequent remote refreshFromCatalog(deviceId:'macpc-2') returning peer_proxy
    // updates byDeviceId['macpc-2'] while NOT clobbering top-level overlaysByVendor.
    final bool okRemote = await notifier.refreshFromCatalog(deviceId: 'macpc-2');
    expect(okRemote, isTrue);
    final DeviceCatalogSnapshot? remoteSnap = notifier.state.byDeviceId['macpc-2'];
    expect(remoteSnap, isNotNull);
    expect(remoteSnap!.catalogSource, equals('peer_proxy'));
    expect(
      remoteSnap.overlaysByVendor['agy']?.models.map((VendorModelSpec m) => m.id).toList(),
      equals(<String>['macpc-remote-only-1']),
    );
    expect(
      notifier.state.overlaysByVendor['agy']?.models.map((VendorModelSpec m) => m.id).toList(),
      equals(<String>['desktop-win-01-local-neon-1', 'desktop-win-01-local-neon-2']),
    );
  });

  testWidgets('BF-669/677 & BF-658: ComposerModelPopover filters managed_only nodes and displays offline hint',
      (WidgetTester tester) async {
    final _CatalogMockRpc rpc = _CatalogMockRpc();
    const BotItem bot = BotItem(
      id: 2,
      projId: 1,
      groupId: 1,
      name: '研发',
      roleTitle: 'Worker',
      vendorId: 'agy',
      modelId: 'mac-fallback-1',
      permMode: 'default',
      execDeviceId: 'dev_offline',
      bindEpoch: 1,
      accentColorValue: 0xFF007AFF,
    );
    const ClusterNode desktopHost = ClusterNode(
      deviceId: 'dev_desktop_win_01',
      displayName: 'desktop-win-01',
      osLabel: 'Windows',
      nodeTier: 10,
      formFactor: DeviceFormFactor.desktop,
      online: true,
      rttMs: 2,
      botCap: 'harness_ready',
      harnessCaps: <String, HarnessCapEntry>{'agy': HarnessCapEntry(enabled: true)},
    );
    const ClusterNode linuxHost = ClusterNode(
      deviceId: 'dev_linux_host_01',
      displayName: 'linux-host-01',
      osLabel: 'Linux',
      nodeTier: 10,
      formFactor: DeviceFormFactor.desktop,
      online: true,
      rttMs: 4,
      botCap: 'managed_only',
    );

    await tester.pumpWidget(
      ProviderScope(
        overrides: <Override>[
          catalogModelsProvider.overrideWith(
            (Ref ref) => CatalogModelsNotifier(const CatalogModelsState.empty(), rpc: rpc),
          ),
          clusterProvider.overrideWith(
            (Ref ref) => ClusterNotifier(
              const ClusterState(
                clusterEpoch: 1,
                primaryDeviceId: 'dev_desktop_win_01',
                nodes: <ClusterNode>[desktopHost, linuxHost],
                managedByBot: <int, Set<String>>{},
                auditEntries: <CrossDeviceAuditEntry>[],
              ),
              rpc: rpc,
            ),
          ),
        ],
        child: const MaterialApp(
          home: Scaffold(body: ComposerModelPopover(bot: bot)),
        ),
      ),
    );
    await tester.pumpAndSettle();
    expect(find.byKey(const Key('composer_catalog_offline_hint')), findsOneWidget);
    await tester.tap(find.byKey(const Key('model_exec_device_toggle')));
    await tester.pumpAndSettle();
    expect(find.byKey(const Key('model_exec_device_opt_dev_desktop_win_01')), findsOneWidget);
    expect(find.byKey(const Key('model_exec_device_opt_dev_linux_host_01')), findsNothing);
  });

  testWidgets('BF-671: PhoneFloatingBottomDock invokes onReselectMaster on Tab-2 re-tap',
      (WidgetTester tester) async {
    int reselectCalls = 0;
    await tester.pumpWidget(
      ProviderScope(
        child: MaterialApp(
          home: Scaffold(
            body: Align(
              alignment: Alignment.bottomCenter,
              child: PhoneFloatingBottomDock(
                selectedIndex: 2,
                todoCount: 0,
                onSelectTab: (_) {},
                onReselectMaster: () => reselectCalls += 1,
              ),
            ),
          ),
        ),
      ),
    );
    await tester.tap(find.byKey(const Key('nav_manager_bot_circle')));
    await tester.pump();
    expect(reselectCalls, equals(1));
  });

  testWidgets('BF-678-MOBILE: ConvUnreadNotifier & PhoneBotDirectoryRow render [busySubCount][4pt][blue dot]',
      (WidgetTester tester) async {
    final ConvUnreadNotifier unread = ConvUnreadNotifier();
    const ConversationItem c1 = ConversationItem(
      id: 101,
      projId: 1,
      title: '工头',
      isGroup: false,
      kind: 'dm_human',
      memberBotIds: <int>[5],
      lastSeq: 10,
    );
    unread.syncConversations(const <ConversationItem>[c1]);
    expect(unread.state.hasUnreadForConv(c1), isFalse);

    final ConversationItem c1New = c1.copyWith(lastSeq: 12);
    expect(unread.state.hasUnreadForConv(c1New), isTrue);
    unread.markRead(101, 12);
    expect(unread.state.hasUnreadForConv(c1New), isFalse);

    const BotItem foreman = BotItem(
      id: 5,
      projId: 1,
      groupId: 1,
      name: '后端架构师',
      roleTitle: '二级管理',
      vendorId: 'agy',
      modelId: 'gemini',
      permMode: 'default',
      execDeviceId: 'dev_desktop_win_01',
      bindEpoch: 1,
      accentColorValue: 0xFF007AFF,
    );

    await tester.pumpWidget(
      ProviderScope(
        child: MaterialApp(
          home: Scaffold(
            body: PhoneBotDirectoryRow(
              bot: foreman,
              isForeman: true,
              busySubCount: 3,
              hasUnread: true,
              onTap: () {},
              onMore: (_) {},
            ),
          ),
        ),
      ),
    );
    await tester.pumpAndSettle();

    final Finder countFinder = find.byKey(const Key('foreman_busy_count_5'));
    final Finder dotFinder = find.byKey(const Key('bot_unread_dot_5'));
    expect(countFinder, findsOneWidget);
    expect(dotFinder, findsOneWidget);
    expect(find.text('3'), findsOneWidget);

    final Rect countRect = tester.getRect(countFinder);
    final Rect dotRect = tester.getRect(dotFinder);
    expect(countRect.right, lessThan(dotRect.left));
    expect((dotRect.left - countRect.right).round(), equals(4));
  });

  test(
      'BF-658-MOBILE P1-2: concurrent second catalog_models_updated push for same device queues follow-up 7937 refresh',
      () async {
    final Completer<void> firstGate = Completer<void>();
    final _CatalogMockRpc rpc = _CatalogMockRpc()..gateFirstDesktopHostLocal = firstGate;
    final CatalogModelsNotifier notifier =
        CatalogModelsNotifier(const CatalogModelsState.empty(), rpc: rpc);

    final Future<bool> firstFuture = notifier.refreshFromCatalog(deviceId: 'desktop-win-01-local');
    await Future<void>.delayed(Duration.zero);
    expect(rpc.desktopHostLocalCalls, equals(1));

    // Concurrent second push arrives while first desktop-win-01-local 7937 call is in-flight.
    notifier.applyAcctPush(<String, Object?>{
      'event': 'catalog_models_updated',
      'device_id': 'desktop-win-01-local',
      'model_count': 2,
    });
    await Future<void>.delayed(Duration.zero);
    expect(rpc.desktopHostLocalCalls, equals(1));

    // Completing the first call automatically drains the queued follow-up refresh.
    firstGate.complete();
    expect(await firstFuture, isTrue);
    await Future<void>.delayed(Duration.zero);
    await Future<void>.delayed(Duration.zero);
    expect(rpc.desktopHostLocalCalls, equals(2));
    expect(
      notifier.state.byDeviceId['desktop-win-01-local']?.overlaysByVendor['agy']?.models
          .map((VendorModelSpec m) => m.id)
          .toList(),
      equals(<String>['desktop-win-01-local-neon-2', 'desktop-win-01-local-neon-3']),
    );
  });

  testWidgets(
      'BF-678-MOBILE P1-3: cold Tab-2 hydration + lastSeq increment immediately shows bot_unread_dot on first Tab-0 mount',
      (WidgetTester tester) async {
    const ProjectItem proj = ProjectItem(
      id: 1,
      name: 'BotFlow',
      managerBotId: 1,
      stages: <ProjectStage>[],
    );
    const BotItem manager = BotItem(
      id: 1,
      projId: 1,
      groupId: 1,
      name: '总监',
      roleTitle: '一级管理',
      vendorId: 'agy',
      modelId: 'gemini',
      permMode: 'default',
      execDeviceId: 'dev_desktop_win_01',
      bindEpoch: 1,
      accentColorValue: 0xFF007AFF,
    );
    const BotItem worker = BotItem(
      id: 5,
      projId: 1,
      groupId: 1,
      name: '后端架构师',
      roleTitle: '二级管理',
      vendorId: 'agy',
      modelId: 'gemini',
      permMode: 'default',
      execDeviceId: 'dev_desktop_win_01',
      bindEpoch: 1,
      accentColorValue: 0xFF007AFF,
    );
    const ConversationItem conv5Initial = ConversationItem(
      id: 101,
      projId: 1,
      title: '后端架构师',
      isGroup: false,
      kind: 'dm_human',
      memberBotIds: <int>[5],
      lastSeq: 10,
    );
    final WorkspaceNotifier wsNotifier = WorkspaceNotifier(
      const WorkspaceState(
        projects: <ProjectItem>[proj],
        groups: <BotGroupItem>[],
        bots: <BotItem>[manager, worker],
        conversations: <ConversationItem>[conv5Initial],
        selectedProjectId: 1,
        selectedBotId: 1,
        selectedConvId: 0,
      ),
    );
    final ProviderContainer container = ProviderContainer(
      overrides: <Override>[
        workspaceProvider.overrideWith((Ref ref) => wsNotifier),
      ],
    );
    addTearDown(container.dispose);

    // Cold mount on Tab 2 (PhoneShell watches convUnreadProvider eagerly).
    await tester.pumpWidget(
      UncontrolledProviderScope(
        container: container,
        child: const MaterialApp(home: PhoneShell()),
      ),
    );
    await tester.pump();
    expect(container.read(phoneTabIndexProvider), equals(2));
    expect(container.read(convUnreadProvider).lastReadSeqByConvId[101], equals(10));

    // New message arrives while user is still on Tab 2 (Tab 0 has NEVER mounted yet).
    wsNotifier.state = wsNotifier.state.copyWith(
      conversations: <ConversationItem>[conv5Initial.copyWith(lastSeq: 12)],
    );
    await tester.pump();

    // Switch to Tab 0 for the very first time -> bot_unread_dot_5 must render immediately.
    container.read(phoneTabIndexProvider.notifier).state = 0;
    await tester.pump();
    expect(find.byType(PhoneBotsTab), findsOneWidget);
    expect(find.byKey(const Key('bot_unread_dot_5')), findsOneWidget);
  });
}

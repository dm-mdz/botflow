import 'dart:convert';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/proto/http_ws_transport.dart';
import 'package:botflow_portable/shared/proto/lan_discovery_service.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/primary_session_helpers.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/enroll_screen.dart';

import 'support/test_fixtures.dart';

class _InMemorySecureStorage extends SecureStorageChannel {
  _InMemorySecureStorage({this.ioDelay = Duration.zero});

  final Duration ioDelay;
  final Map<String, Uint8List> _store = <String, Uint8List>{};

  @override
  Future<void> put(String key, Uint8List bytes) async {
    if (ioDelay > Duration.zero) {
      await Future<void>.delayed(ioDelay);
    }
    _store[key] = Uint8List.fromList(bytes);
  }

  @override
  Future<Uint8List?> get(String key) async {
    if (ioDelay > Duration.zero) {
      await Future<void>.delayed(ioDelay);
    }
    final Uint8List? found = _store[key];
    return found == null ? null : Uint8List.fromList(found);
  }

  @override
  Future<void> delete(String key) async {
    _store.remove(key);
  }

  @override
  Future<bool> contains(String key) async => _store.containsKey(key);
}

class _FailingTransport implements PrimaryTransport {
  _FailingTransport(this.connectionId, this.endpoint);

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  @override
  bool get isClosed => false;
  @override
  String get peerSpkiFingerprint => endpoint.spkiFingerprint;

  @override
  Future<void> closeGracefully() async {}

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {
    throw StateError('SocketException: Connection refused');
  }

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    int frameFlags = 0,
  }) async {
    throw StateError('SocketException: Connection refused');
  }
}

class _AuthRejectedTransport extends _FailingTransport {
  _AuthRejectedTransport(super.connectionId, super.endpoint);

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {
    throw StateError('401 Unauthorized: invalid auth token');
  }
}

class _ChineseAuthRejectedTransport extends _FailingTransport {
  _ChineseAuthRejectedTransport(super.connectionId, super.endpoint);

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {
    throw StateError('登录凭据无效或已过期，请重新登录或扫码连接');
  }
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-370: LAN discovery primary priority & :41689 reachability fallback', () {
    test('parseBeaconDatagram parses role/device_id/primary_device_id/cluster_epoch and ranks primary strictly first', () {
      final List<int> followerBytes = utf8.encode(
        jsonEncode(<String, Object?>{
          'kind': 'bf_lan_beacon',
          'role': 'follower',
          'role_tier': 30,
          'device_id': 'dev-linux-host-01',
          'primary_device_id': 'dev-mac-mini',
          'cluster_epoch': 7,
          'name': 'linux-host-01',
          'port': 41689,
          'account': 'demo_user',
        }),
      );
      final List<int> primaryBytes = utf8.encode(
        jsonEncode(<String, Object?>{
          'kind': 'bf_lan_reply',
          'role': 'primary',
          'role_tier': 30,
          'device_id': 'dev-mac-mini',
          'primary_device_id': 'dev-mac-mini',
          'cluster_epoch': 7,
          'name': 'primary-mac-01',
          'port': 41689,
          'account': 'demo_user',
        }),
      );

      final LanDiscoveredPeer? follower = LanDiscoveryService.parseBeaconDatagram(
        followerBytes,
        sourceIp: '192.168.1.55',
      );
      final LanDiscoveredPeer? primary = LanDiscoveryService.parseBeaconDatagram(
        primaryBytes,
        sourceIp: '192.168.1.88',
      );
      expect(follower, isNotNull);
      expect(primary, isNotNull);
      expect(follower!.isPrimary, isFalse);
      expect(follower.isFollower, isTrue);
      expect(primary!.isPrimary, isTrue);

      final AccountNotifier acct = AccountNotifier(
        const AccountState.empty(),
        rpc: TestPortableRpcClient(),
      );
      // Follower arrives FIRST, primary arrives SECOND: primary must jump to index 0!
      acct.upsertLanPeer(follower);
      expect(acct.state.lanPeers.first.deviceName, equals('linux-host-01'));
      acct.upsertLanPeer(primary);
      expect(acct.state.lanPeers.first.deviceName, equals('primary-mac-01'));
      expect(acct.state.lanPeers.first.isPrimary, isTrue);

      // If primary becomes unreachable on :41689 while follower is reachable, auto-demote unreachable host.
      acct.updateLanPeerReachability('192.168.1.88', false);
      acct.updateLanPeerReachability('192.168.1.55', true);
      expect(acct.state.lanPeers.first.deviceName, equals('linux-host-01'));

      // Once primary recovers reachability, primary immediately retakes index 0.
      acct.updateLanPeerReachability('192.168.1.88', true);
      expect(acct.state.lanPeers.first.deviceName, equals('primary-mac-01'));
    });

    testWidgets('EnrollScreen displays 主节点 badge and auto-selects primary even when follower arrives first', (WidgetTester tester) async {
      final List<String> probedHosts = <String>[];
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          primaryConnectorProvider.overrideWithValue(TestPortableRpcClient()),
          lanDiscoveryServiceProvider.overrideWithValue(
            LanDiscoveryService(enableNetworkSocket: false),
          ),
          lanPeerReachabilityProberProvider.overrideWithValue(
            (LanDiscoveredPeer peer) async {
              probedHosts.add(peer.host);
              return peer.host == '192.168.1.88';
            },
          ),
        ],
      );
      addTearDown(container.dispose);

      // Follower arrives first (reachable=null, probed false); primary arrives second (probed true).
      container.read(accountProvider.notifier).upsertLanPeer(
            const LanDiscoveredPeer(
              deviceName: 'linux-host-01',
              host: '192.168.1.55',
              port: 41689,
              accountHint: 'demo_user',
              spkiFingerprint: '',
              role: 'follower',
            ),
          );
      container.read(accountProvider.notifier).upsertLanPeer(
            const LanDiscoveredPeer(
              deviceName: 'primary-mac-01',
              host: '192.168.1.88',
              port: 41689,
              accountHint: 'demo_user',
              spkiFingerprint: '',
              role: 'primary',
            ),
          );

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: EnrollScreen(standalone: true)),
          ),
        ),
      );
      await tester.pumpUiFrames();

      expect(probedHosts, containsAll(<String>['192.168.1.55', '192.168.1.88']));
      expect(find.textContaining('primary-mac-01'), findsOneWidget);
      expect(find.byKey(const Key('enroll_primary_badge')), findsOneWidget);
      expect(find.text('主节点'), findsOneWidget);
    });
  });

  group('BF-373: Android login state persistence & resilient session restore', () {
    test('PrimarySessionHelpers round-trips saved config under slow hardware KeyStore (>600ms) with mobileStorageTimeout', () async {
      final _InMemorySecureStorage storage = _InMemorySecureStorage(
        ioDelay: const Duration(milliseconds: 650),
      );
      const PrimaryConnectionConfig cfg = PrimaryConnectionConfig(
        host: '192.168.1.88',
        port: 41689,
        authToken: 'tok_bf373_persist',
        accountName: 'demo_user',
      );
      final bool savedOk = await PrimarySessionHelpers.saveConfig(
        storage,
        cfg,
        timeout: PrimarySessionHelpers.mobileStorageTimeout,
      );
      expect(savedOk, isTrue);

      final PrimaryConnectionConfig? loaded =
          await PrimarySessionHelpers.loadSavedConfig(
        storage,
        timeout: PrimarySessionHelpers.mobileStorageTimeout,
      );
      expect(loaded, isNotNull);
      expect(loaded!.host, equals('192.168.1.88'));
      expect(loaded.authToken, equals('tok_bf373_persist'));
      expect(loaded.accountName, equals('demo_user'));
    });

    test('restoreSavedSession keeps enrolled=true and arms reconnect on transient network outage, but returns false on HTTP 401', () async {
      // 1. Transient network unreachable -> MUST stay enrolled & arm reconnecting!
      final _InMemorySecureStorage storage = _InMemorySecureStorage();
      await PrimarySessionHelpers.saveConfig(
        storage,
        const PrimaryConnectionConfig(
          host: '192.168.1.88',
          port: 41689,
          authToken: 'tok_valid_123',
          accountName: 'demo_user',
        ),
      );

      final PrimaryConnector offlineConnector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int connId) async =>
            _FailingTransport(connId, ep),
        ed25519Verifier: ({
          required Uint8List publicKey,
          required Uint8List message,
          required String signatureHex,
        }) =>
            true,
        trustedGroupPublicKey: Uint8List(32),
      );
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          secureStorageChannelProvider.overrideWithValue(storage),
          primaryConnectorProvider.overrideWithValue(offlineConnector),
        ],
      );
      addTearDown(() async {
        await offlineConnector.dispose();
        container.dispose();
      });

      final bool restored = await container
          .read(primarySessionControllerProvider)
          .restoreSavedSession();
      expect(restored, isTrue);
      expect(container.read(accountProvider).enrolled, isTrue);
      expect(container.read(accountProvider).accountName, equals('demo_user'));
      expect(container.read(accountProvider).primaryHost, equals('192.168.1.88'));
      expect(offlineConnector.state.status, equals(PrimaryConnStatus.reconnecting));
      expect(offlineConnector.hasScheduledReconnect, isTrue);

      // 2. Explicit 401 authRejected -> MUST return false and pre-fill accountName!
      final PrimaryConnector authRejectConnector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int connId) async =>
            _AuthRejectedTransport(connId, ep),
        ed25519Verifier: ({
          required Uint8List publicKey,
          required Uint8List message,
          required String signatureHex,
        }) =>
            true,
        trustedGroupPublicKey: Uint8List(32),
      );
      final ProviderContainer container2 = ProviderContainer(
        overrides: <Override>[
          secureStorageChannelProvider.overrideWithValue(storage),
          primaryConnectorProvider.overrideWithValue(authRejectConnector),
        ],
      );
      addTearDown(() async {
        await authRejectConnector.dispose();
        container2.dispose();
      });

      final bool restored2 = await container2
          .read(primarySessionControllerProvider)
          .restoreSavedSession();
      expect(restored2, isFalse);
      expect(container2.read(accountProvider).enrolled, isFalse);
      expect(container2.read(accountProvider).accountName, equals('demo_user'));

      // 3. P-1 regression: pure Chinese 401/expired credential error MUST classify as authRejected & unenroll cleanly!
      for (final String cnMsg in <String>[
        '登录凭据无效或已过期，请重新登录或扫码连接',
        '登录凭据无效或已过期 (HTTP 401 unauthorized)，请重新登录或扫码连接',
        '请求未授权或口令错误',
      ]) {
        final ({EnrollmentErrorKind kind, String message}) cls =
            PrimarySessionHelpers.classifyEnrollmentFailure(
          response: <String, Object?>{'error_message': cnMsg},
          targetHost: '192.168.1.88',
          targetPort: 41689,
        );
        expect(cls.kind, equals(EnrollmentErrorKind.authRejected));
      }

      await PrimarySessionHelpers.saveConfig(
        storage,
        const PrimaryConnectionConfig(
          host: '192.168.1.88',
          port: 41689,
          authToken: 'tok_expired_cn',
          accountName: 'demo_user',
        ),
      );
      final PrimaryConnector cnAuthRejectConnector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int connId) async =>
            _ChineseAuthRejectedTransport(connId, ep),
        ed25519Verifier: ({
          required Uint8List publicKey,
          required Uint8List message,
          required String signatureHex,
        }) =>
            true,
        trustedGroupPublicKey: Uint8List(32),
      );
      final ProviderContainer container3 = ProviderContainer(
        overrides: <Override>[
          secureStorageChannelProvider.overrideWithValue(storage),
          primaryConnectorProvider.overrideWithValue(cnAuthRejectConnector),
        ],
      );
      addTearDown(() async {
        await cnAuthRejectConnector.dispose();
        container3.dispose();
      });

      final bool restored3 = await container3
          .read(primarySessionControllerProvider)
          .restoreSavedSession();
      expect(restored3, isFalse);
      expect(container3.read(accountProvider).enrolled, isFalse);
      expect(container3.read(accountProvider).accountName, equals('demo_user'));
    });
  });

  group('BF-375: Phone UI 1:1 parity with v2.1 & zero native M3 widgets', () {
    void expectNoUglyM3Widgets() {
      expect(find.byType(ChoiceChip), findsNothing);
      expect(find.byType(FilterChip), findsNothing);
      expect(find.byType(SegmentedButton), findsNothing);
      expect(find.byType(Card), findsNothing);
    }

    testWidgets('Tab 0 Home, Topbar Bell sheet, Dock long-press sheet, + Popover, and Drawer align v2.1', (WidgetTester tester) async {
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(),
      );
      addTearDown(container.dispose);
      // Mark Bot 101 busy so tiered busy/idle grid shows both full-width busy card & idle tiles.
      container.read(presenceProvider.notifier).applyPushJson(
        const <String, Object?>{
          'bot_id': 101,
          'state': 'streaming',
          'presence_seq': 99,
        },
      );

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(home: PhoneShell()),
        ),
      );
      await tester.pumpUiFrames();

      expectNoUglyM3Widgets();

      // Master Stage Decluttered Compact Board: slim single-line summary bar + 3-row HomeCompactCard.
      expect(find.byKey(const Key('master_stage_hero_card')), findsNothing);
      expect(find.byKey(const Key('phone_home_mode_toggle')), findsNothing);
      expect(find.byKey(const Key('home_global_kpi_strip')), findsOneWidget);
      expect(find.textContaining('项目 ·'), findsOneWidget);
      expect(find.textContaining('运行中'), findsOneWidget);
      expect(find.byKey(const Key('phone_home_compact_list')), findsOneWidget);
      expect(find.byKey(const Key('home_compact_card_101')), findsOneWidget);
      expect(find.text('群聊协作'), findsNothing);
      expectNoUglyM3Widgets();

      // Topbar bell opens Reminders BottomSheet instead of jumping to Tab 1.
      await tester.tap(find.byKey(const Key('topbar_bell_btn')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('phone_reminders_sheet')), findsOneWidget);
      expect(container.read(phoneTabIndexProvider), equals(2));
      Navigator.of(tester.element(find.byKey(const Key('phone_reminders_sheet')))).pop();
      await tester.pumpUiFrames();

      // Center Manager Bot long-press opens voice command sheet (`BF-619` Option A).
      await tester.longPress(find.byKey(const Key('nav_manager_bot')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('phone_voice_command_sheet')), findsOneWidget);
      Navigator.of(tester.element(find.byKey(const Key('phone_voice_command_sheet')))).pop();
      await tester.pumpUiFrames();

      // Quick-add '+' popover includes '创建 Bot 分组'.
      await tester.tap(find.byKey(const Key('topbar_quick_add_btn')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('quick_add_bot_group')), findsOneWidget);
      // Tap backdrop outside popover to dismiss cleanly.
      await tester.tapAt(const Offset(20, 420));
      await tester.pumpUiFrames();

      // Tab 4 设备 shows clean online computer cards directly (zero redundant summary box).
      await tester.tap(find.byKey(const Key('nav_me_devices')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('me_cluster_summary_card')), findsNothing);
      expect(find.byKey(const Key('phone_devices_grid')), findsOneWidget);
      expect(find.byKey(const Key('me_theme_pill_control')), findsNothing);
      await tester.tap(find.byKey(const Key('topbar_drawer_btn')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('left_drawer_panel')), findsOneWidget);
      expect(find.byKey(const Key('drawer_account_header')), findsOneWidget);
      expect(find.byKey(const Key('drawer_theme_pill_control')), findsOneWidget);
      expectNoUglyM3Widgets();
    });

    testWidgets('Tab 1 Bots, Tab 2 Command Board, Tab 3 Library, Tab 4 Approvals, Phone Chat & Muse align v2.1', (WidgetTester tester) async {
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
          child: const MaterialApp(home: PhoneShell()),
        ),
      );
      await tester.pumpUiFrames();

      // Tab 1 Bot Directory: no extra button bar, clean single '...' action button.
      await tester.tap(find.byKey(const Key('nav_bots')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('bots_tab_new_bot_btn')), findsNothing);
      expect(find.byKey(const Key('bot_more_101')), findsOneWidget);
      expectNoUglyM3Widgets();

      // Tab 2 Master Stage: pure compact mode (zero hero card, zero ChatComposerBar, zero FilterChip/ChoiceChip).
      await tester.tap(find.byKey(const Key('nav_manager_bot')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('master_stage_hero_card')), findsNothing);
      expect(find.byKey(const Key('phone_home_compact_list')), findsOneWidget);
      expect(find.byKey(const Key('home_compact_card_101')), findsOneWidget);
      expect(find.byType(ChatComposerBar), findsNothing);
      expectNoUglyM3Widgets();

      // Tab 3 Library: pure files space (no MCP/Skills subtabs) + import/refresh + search + Bot tag.
      await tester.tap(find.byKey(const Key('nav_library')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('library_section_switcher')), findsNothing);
      expect(find.byKey(const Key('library_tab_header')), findsOneWidget);
      expect(find.byKey(const Key('library_import_btn')), findsOneWidget);
      expect(find.byKey(const Key('library_refresh_btn')), findsOneWidget);
      expect(find.byKey(const Key('library_search_input')), findsOneWidget);
      expectNoUglyM3Widgets();

      // Tab 4 Approvals: checkboxes hidden by default; multi-select toggle reveals cancel pill & select-all.
      await tester.tap(find.byKey(const Key('nav_approvals')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('approval_multiselect_btn')), findsOneWidget);
      expect(find.byKey(const Key('todo_select_check_todo-101')), findsNothing);
      await tester.tap(find.byKey(const Key('approval_multiselect_btn')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('approval_cancel_multi_btn')), findsOneWidget);
      expect(find.byKey(const Key('approval_select_all_btn')), findsOneWidget);
      expect(find.byKey(const Key('todo_select_check_todo-101')), findsOneWidget);
      await tester.tap(find.byKey(const Key('approval_cancel_multi_btn')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('todo_select_check_todo-101')), findsNothing);
      expectNoUglyM3Widgets();

      // Phone Single Chat: BF-394 unified floating #FFFFFF 20px user bubble + frameless AI reply + r=999 glass composer.
      await tester.tap(find.byKey(const Key('nav_manager_bot')));
      await tester.pumpUiFrames();
      await tester.tap(find.byKey(const Key('home_compact_card_101')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('phone_fullscreen_chat')), findsOneWidget);
      expect(find.byKey(const Key('phone_composer_controls_row')), findsOneWidget);
      // BF-705 opens at bottom; scroll to top to inspect first seeded user bubble without weakening assertions.
      tester.state<ScrollableState>(find.descendant(of: find.byType(ChatMessageList), matching: find.byType(Scrollable)).first).position.jumpTo(0);
      await tester.pumpUiFrames();
      final Container userBubble = tester.widget<Container>(
        find.byKey(const Key('user_bubble_seed_101_1')),
      );
      final BoxDecoration userDeco = userBubble.decoration! as BoxDecoration;
      expect(userDeco.color, equals(const Color(0xFFFFFFFF)));
      expect(userDeco.borderRadius, equals(BorderRadius.circular(20)));
      expect(
        find.byKey(const Key('bot_reply_seed_101_2')),
        findsOneWidget,
      );
      expect(
        tester.widget(find.byKey(const Key('bot_reply_seed_101_2'))),
        isA<Padding>(),
      );
      final Container composerPill = tester.widget<Container>(
        find.byKey(const Key('chat_composer_capsule')),
      );
      expect(
        (composerPill.decoration! as BoxDecoration).borderRadius,
        equals(BorderRadius.circular(999)),
      );
      expect(find.text('对话视角'), findsOneWidget);

      await tester.tap(find.byKey(const Key('chat_perspective_btn')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('chat_perspective_anchored_card')), findsOneWidget);
      expectNoUglyM3Widgets();
      Navigator.of(tester.element(find.byKey(const Key('chat_perspective_anchored_card')))).pop();
      await tester.pumpUiFrames();

      // Muse Bot Private Space: 96px Hero + share btn + 动态 | 电脑 | 资料库 + zero M3 Cards.
      await tester.tap(find.byKey(const Key('chat_center_bot_avatar')));
      await tester.pumpUiFrames();
      expect(find.byKey(const Key('phone_bot_space_screen')), findsOneWidget);
      expect(find.byKey(const Key('muse_share_btn')), findsOneWidget);
      expect(tester.getSize(find.byKey(const Key('muse_hero_avatar'))), equals(const Size(96, 96)));
      final Offset dynPos = tester.getCenter(find.byKey(const Key('muse_seg_dynamic')));
      final Offset cpuPos = tester.getCenter(find.byKey(const Key('muse_seg_computer')));
      final Offset libPos = tester.getCenter(find.byKey(const Key('muse_seg_library')));
      expect(dynPos.dx, lessThan(cpuPos.dx));
      expect(cpuPos.dx, lessThan(libPos.dx));
      expectNoUglyM3Widgets();
    });

    testWidgets('PhoneShell fullscreen chat preserves neutral user bubble & 56pt compact topbar', (WidgetTester tester) async {
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          extra: <Override>[
            phoneFullScreenConvIdProvider.overrideWith((Ref ref) => 101),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(home: PhoneShell()),
        ),
      );
      await tester.pumpUiFrames();

      expect(find.byKey(const Key('phone_chat_hero_topbar')), findsOneWidget);
      // BF-705 opens at bottom; scroll to top to inspect first seeded user bubble without weakening assertions.
      tester.state<ScrollableState>(find.descendant(of: find.byType(ChatMessageList), matching: find.byType(Scrollable)).first).position.jumpTo(0);
      await tester.pumpUiFrames();
      final Container userBubble = tester.widget<Container>(
        find.byKey(const Key('user_bubble_seed_101_1')),
      );
      expect(
        (userBubble.decoration! as BoxDecoration).color,
        equals(const Color(0xFFFFFFFF)),
      );
      expectNoUglyM3Widgets();
    });
  });
}

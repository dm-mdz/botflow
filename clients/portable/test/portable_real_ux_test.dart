import 'dart:convert';
import 'dart:io';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/main.dart';
import 'package:botflow_portable/plat/qr_scanner_channel.dart';
import 'package:botflow_portable/shared/proto/ed25519_verifier.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/vendors.gen.dart';
import 'package:botflow_portable/shared/proto/http_ws_transport.dart';
import 'package:botflow_portable/shared/proto/lan_discovery_service.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/widgets/plush_compositor.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/primary_session_controller.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/bot_devices_dual_section.dart';
import 'package:botflow_portable/shared/widgets/chat_popovers_and_sheets.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/drawer_subpages.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';
import 'package:botflow_portable/shared/widgets/startup_splash_overlay.dart';

import 'support/test_fixtures.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('Zero-mock production default empty state & two-path minimalist onboarding', () {
    testWidgets(
      'Unoverridden BotFlowPortableApp boots into minimalist two-path EnrollScreen with zero dev/ops controls (Phone & Tablet)',
      (WidgetTester tester) async {
        for (final Size viewport in const <Size>[
          Size(390, 844), // iPhone compact
          Size(1180, 820), // iPad Air landscape
        ]) {
          tester.view.physicalSize = viewport;
          tester.view.devicePixelRatio = 1.0;

          final ProviderContainer container = ProviderContainer(
            overrides: <Override>[
              lanDiscoveryServiceProvider.overrideWithValue(
                LanDiscoveryService(enableNetworkSocket: false),
              ),
            ],
          );

          await tester.pumpWidget(
            UncontrolledProviderScope(
              container: container,
              child: const BotFlowPortableApp(),
            ),
          );
          await tester.pump();
          await tester.pump(const Duration(milliseconds: 50));

          // Must land on minimalist unpaired onboarding card rather than fake workspace.
          expect(
            find.byKey(const Key('unpaired_onboarding_scaffold')),
            findsOneWidget,
          );
          expect(find.byKey(const Key('enroll_screen_root')), findsOneWidget);

          // Brand logo MUST use official BotFlow plush orange cloud asset (never Icons.hub_outlined).
          expect(find.byKey(const Key('enroll_brand_logo')), findsOneWidget);
          expect(find.byIcon(Icons.hub_outlined), findsNothing);

          // Layer 1: Official BotFlow brand + Account/Passphrase primary CTA + QR scan shortcut (BF-579 LAN-only, zero manual IP/direct toggle).
          expect(find.text('登录 BotFlow'), findsOneWidget);
          expect(find.byKey(const Key('enroll_account_input')), findsOneWidget);
          expect(find.byKey(const Key('enroll_passphrase_input')), findsOneWidget);
          expect(find.byKey(const Key('enroll_manual_submit_btn')), findsOneWidget);
          expect(find.byKey(const Key('enroll_scan_camera_btn')), findsOneWidget);
          expect(find.byKey(const Key('enroll_direct_host_toggle')), findsNothing);
          expect(find.byKey(const Key('enroll_direct_host_input')), findsNothing);
          expect(find.textContaining('跨网'), findsNothing);
          expect(find.textContaining('虚拟局域网'), findsNothing);

          // Strictly purged: zero pairing-ID paste box, zero IP/port/token/node/auth-key inputs.
          expect(find.byKey(const Key('enroll_pair_id_toggle')), findsNothing);
          expect(find.byKey(const Key('enroll_qr_uri_input')), findsNothing);
          expect(find.byKey(const Key('enroll_qr_submit_btn')), findsNothing);
          expect(find.byKey(const Key('enroll_host_input')), findsNothing);
          expect(find.byKey(const Key('enroll_port_input')), findsNothing);
          expect(find.byKey(const Key('enroll_token_input')), findsNothing);
          expect(find.byKey(const Key('enroll_test_conn_btn')), findsNothing);
          expect(find.byKey(const Key('enroll_direct_connect_btn')), findsNothing);
          expect(find.byKey(const Key('enroll_advanced_toggle')), findsNothing);
          expect(find.byKey(const Key('enroll_group_pubkey_input')), findsNothing);

          // Zero engineering jargon on login UI.
          expect(find.textContaining('使用加密配对 ID'), findsNothing);
          expect(find.textContaining('IP'), findsNothing);
          expect(find.textContaining('端口'), findsNothing);
          expect(find.textContaining('访问令牌'), findsNothing);
          expect(find.textContaining('测试连通性'), findsNothing);
          expect(find.textContaining('直连进入'), findsNothing);
          expect(find.textContaining('高级'), findsNothing);
          expect(find.textContaining('Ed25519'), findsNothing);

          // Verify all 7 domain states default to genuinely empty.
          expect(container.read(accountProvider).enrolled, isFalse);
          expect(container.read(accountProvider).quotaBuckets, isEmpty);
          expect(container.read(workspaceProvider).projects, isEmpty);
          expect(container.read(workspaceProvider).bots, isEmpty);
          expect(container.read(workspaceProvider).conversations, isEmpty);
          expect(container.read(chatProvider).messagesByConv, isEmpty);
          expect(container.read(clusterProvider).nodes, isEmpty);
          expect(container.read(todosTasksProvider).todos, isEmpty);
          expect(container.read(todosTasksProvider).tasks, isEmpty);
          expect(container.read(filesProvider).items, isEmpty);

          await tester.pumpWidget(const SizedBox.shrink());
          await tester.pump(const Duration(milliseconds: 550));
          container.dispose();
        }
        tester.view.reset();
      },
    );

    testWidgets(
      'BF-579 LAN-only flow: LAN switcher selects discovered primary and submits cleanly without manual host input',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _DirectEnrollStubRpcClient rpc = _DirectEnrollStubRpcClient();
        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            lanDiscoveryServiceProvider.overrideWithValue(
              LanDiscoveryService(enableNetworkSocket: false),
            ),
          ],
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const BotFlowPortableApp(),
          ),
        );
        await tester.pumpAndSettle();

        // Simulate two LAN primaries discovered via UDP beacon.
        container.read(accountProvider.notifier).upsertLanPeer(
              const LanDiscoveredPeer(
                deviceName: 'MacBook-Pro',
                host: '192.168.1.10',
                port: 41689,
                accountHint: 'demo_user',
                spkiFingerprint: '',
              ),
            );
        container.read(accountProvider.notifier).upsertLanPeer(
              const LanDiscoveredPeer(
                deviceName: 'Mac-mini',
                host: '192.168.1.20',
                port: 41689,
                accountHint: 'demo_user',
                spkiFingerprint: '',
              ),
            );
        await tester.pumpAndSettle();

        expect(find.textContaining('已发现局域网主电脑：MacBook-Pro'), findsOneWidget);
        await tester.tap(find.byKey(const Key('enroll_lan_status_row')));
        await tester.pumpAndSettle();
        expect(find.textContaining('已发现局域网主电脑：Mac-mini'), findsOneWidget);

        // BF-579 A1: manual cross-network host:port entry is completely removed.
        expect(find.byKey(const Key('enroll_direct_host_toggle')), findsNothing);
        expect(find.byKey(const Key('enroll_direct_host_input')), findsNothing);

        // Sign in with BotFlow account + passphrase -> targets selected LAN primary 192.168.1.20:41689.
        await tester.enterText(find.byKey(const Key('enroll_account_input')), 'demo_user');
        await tester.enterText(find.byKey(const Key('enroll_passphrase_input')), 'pass-123456');
        await tester.tap(find.byKey(const Key('enroll_manual_submit_btn')));
        await tester.pumpAndSettle();
        await tester.pump(const Duration(milliseconds: 550));

        expect(container.read(accountProvider).enrolled, isTrue);
        expect(container.read(accountProvider).primaryHost, equals('192.168.1.20'));
        expect(container.read(accountProvider).primaryPort, equals(41689));
        expect(rpc.lastEnrollParams?['host'], equals('192.168.1.20'));
        expect(rpc.lastEnrollParams?['port'], equals(41689));
      },
    );

    test(
      'LanDiscoveryService parses C11 bf_lan_beacon / bf_lan_reply JSON and rejects portable role_tier < 10',
      () {
        final List<int> desktopBeacon = utf8.encode(
          jsonEncode(<String, Object?>{
            'kind': 'bf_lan_beacon',
            'v': 3,
            'device_id': 'dev_mac_01',
            'name': 'Mac Studio M4',
            'os': 'macos',
            'form_factor': 'desktop',
            'role_tier': 20,
            'cluster_epoch': 3,
          }),
        );
        final LanDiscoveredPeer? peer = LanDiscoveryService.parseBeaconDatagram(
          desktopBeacon,
          sourceIp: '192.0.2.8',
        );
        expect(peer, isNotNull);
        expect(peer!.deviceName, equals('Mac Studio M4'));
        expect(peer.host, equals('192.0.2.8'));
        expect(peer.port, equals(41689));

        final List<int> customPortBeacon = utf8.encode(
          jsonEncode(<String, Object?>{
            'kind': 'bf_lan_beacon',
            'v': 3,
            'device_id': 'dev_win_01',
            'name': 'Win11 Primary',
            'role_tier': 20,
            'port': 41699,
          }),
        );
        final LanDiscoveredPeer? customPeer =
            LanDiscoveryService.parseBeaconDatagram(
          customPortBeacon,
          sourceIp: '192.0.2.5',
        );
        expect(customPeer, isNotNull);
        expect(customPeer!.port, equals(41699));

        final List<int> phoneBeacon = utf8.encode(
          jsonEncode(<String, Object?>{
            'kind': 'bf_lan_reply',
            'v': 3,
            'device_id': 'dev_ios_01',
            'name': 'iPhone 13',
            'role_tier': 1,
          }),
        );
        expect(
          LanDiscoveryService.parseBeaconDatagram(
            phoneBeacon,
            sourceIp: '192.0.2.9',
          ),
          isNull,
        );
      },
    );

    testWidgets(
      'Forged self-signed QR scanned via camera never pollutes trustedGroupPublicKeyProvider, and PlushCompositor HD tiers support 3x DPR up to 448px',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390 * 3, 844 * 3);
        tester.view.devicePixelRatio = 3.0;
        addTearDown(tester.view.reset);

        // 1. Verify PlushCompositor HD resolution tiers (up to 448px for 3x Retina).
        expect(PlushCompositor.resolveBakeSize(120), equals(192));
        expect(PlushCompositor.resolveBakeSize(240), equals(320));
        expect(PlushCompositor.resolveBakeSize(360), equals(448));
        expect(PlushCompositor.resolveBakeSize(448), equals(448));

        // 2. Forged self-signed QR carrying attacker `pubkey=` scanned via camera
        //    MUST NEVER populate trustedGroupPublicKeyProvider.
        final Uint8List attackerSeed = Uint8List.fromList(
          List<int>.generate(32, (int i) => (i + 7) & 0xFF),
        );
        final Uint8List attackerPub = Ed25519Crypto.publicKeyFromSeed(attackerSeed);
        final int expMs =
            DateTime.now().add(const Duration(minutes: 2)).millisecondsSinceEpoch;
        final String forgedUnsigned =
            'botflow://account-pair?account=victim&group=g1&token=t1&exp=$expMs&pubkey=${Ed25519Crypto.encodeHex(attackerPub)}';
        final Uint8List forgedSig = Ed25519Crypto.sign(
          seed32: attackerSeed,
          message: Uint8List.fromList(utf8.encode(forgedUnsigned)),
        );
        final String forgedQr =
            '$forgedUnsigned&sig=${Ed25519Crypto.encodeHex(forgedSig)}';

        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            lanDiscoveryServiceProvider.overrideWithValue(
              LanDiscoveryService(enableNetworkSocket: false),
            ),
            qrScannerChannelProvider.overrideWithValue(
              _FixedQrScannerChannel(forgedQr),
            ),
          ],
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const BotFlowPortableApp(),
          ),
        );
        await tester.pumpAndSettle();
        await tester.tap(find.byKey(const Key('enroll_scan_camera_btn')));
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 550));

        expect(container.read(trustedGroupPublicKeyProvider), isNull);
        expect(container.read(accountProvider).enrolled, isFalse);
      },
    );
  });

  group('Long-press copy, free text selection & quote-reply on chat bubbles', () {
    testWidgets(
      'Long-pressing user/bot bubbles opens Copy / Free Select / Quote-Reply sheet and executes each action',
      (WidgetTester tester) async {
        String? copiedText;
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(SystemChannels.platform,
                (MethodCall call) async {
          if (call.method == 'Clipboard.setData') {
            final Map<Object?, Object?>? args =
                call.arguments as Map<Object?, Object?>?;
            copiedText = args?['text']?.toString();
          }
          return null;
        });
        addTearDown(() {
          TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
              .setMockMethodCallHandler(SystemChannels.platform, null);
        });

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        final BotItem bot = container.read(workspaceProvider).bots.first;
        container.read(chatProvider.notifier).upsertMessage(
              const ChatMessage(
                convId: 888,
                convSeq: 1,
                msgId: 8800,
                clientMsgId: 'lp_user_1',
                senderName: '我',
                isUser: true,
                content: '这是用户气泡可长按复制的消息。',
                createdAtMs: 1733390000000,
              ),
            );
        container.read(chatProvider.notifier).upsertMessage(
              const ChatMessage(
                convId: 888,
                convSeq: 2,
                msgId: 8801,
                clientMsgId: 'lp_bot_1',
                senderName: '架构师 Bot',
                isUser: false,
                content: '这是一段可长按复制和自由选字的真实回复内容。\n\n```dart\nprint("ok");\n```',
                createdAtMs: 1733390001000,
              ),
            );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: Column(
                  children: <Widget>[
                    const Expanded(child: ChatMessageList(convId: 888)),
                    ChatComposerBar(convId: 888, bot: bot),
                  ],
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        // Long-press the bot message -> opens bottom sheet.
        final Finder bubble =
            find.text('这是一段可长按复制和自由选字的真实回复内容。');
        expect(bubble, findsOneWidget);
        await tester.longPress(bubble);
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('message_action_sheet')), findsOneWidget);
        expect(find.byKey(const Key('msg_action_copy')), findsOneWidget);
        expect(find.byKey(const Key('msg_action_select_text')), findsOneWidget);
        expect(find.byKey(const Key('msg_action_reply')), findsOneWidget);

        // 1. Tap 复制全文 -> writes clipboard + SnackBar.
        await tester.tap(find.byKey(const Key('msg_action_copy')));
        await tester.pumpAndSettle();
        expect(copiedText, contains('这是一段可长按复制和自由选字的真实回复内容。'));
        expect(find.text('已复制到剪贴板'), findsOneWidget);

        // 1b. Long-press fenced code block text inside bot bubble -> also opens action sheet (no SelectableText conflict).
        await tester.longPress(find.textContaining('print("ok")'));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('message_action_sheet')), findsOneWidget);
        Navigator.of(
          tester.element(find.byKey(const Key('message_action_sheet'))),
        ).pop();
        await tester.pumpAndSettle();

        // 1c. Long-press user bubble -> also opens action sheet and copies user content.
        await tester.longPress(find.text('这是用户气泡可长按复制的消息。'));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('message_action_sheet')), findsOneWidget);
        await tester.tap(find.byKey(const Key('msg_action_copy')));
        await tester.pumpAndSettle();
        expect(copiedText, equals('这是用户气泡可长按复制的消息。'));

        // 2. Long-press again -> tap 自由选字 -> opens SelectableText sheet.
        await tester.longPress(bubble);
        await tester.pumpAndSettle();
        await tester.tap(find.byKey(const Key('msg_action_select_text')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('free_select_text_sheet')), findsOneWidget);
        expect(
          find.descendant(
            of: find.byKey(const Key('free_select_text_sheet')),
            matching: find.byType(SelectableText),
          ),
          findsOneWidget,
        );
        await tester.tap(find.byKey(const Key('free_select_copy_all_btn')));
        await tester.pumpAndSettle();

        // 3. Long-press again -> tap 引用回复 -> shows composer_reply_banner.
        await tester.longPress(bubble);
        await tester.pumpAndSettle();
        await tester.tap(find.byKey(const Key('msg_action_reply')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('composer_reply_banner')), findsOneWidget);
      },
    );
  });

  group('Desktop UI/UX 5-item parity alignment', () {
    testWidgets(
      '1. Semantic icons zero-mismatch: video/audio/code/archive cards, device form icons & 5 distinct perm icons',
      (WidgetTester tester) async {
        // Device form-factor icon mapping.
        expect(
          bfDeviceFormIcon(
            displayName: 'Mac mini M4',
            osLabel: 'macOS',
            formFactor: 'desktop',
          ),
          equals(Icons.storage_outlined),
        );
        expect(
          bfDeviceFormIcon(
            displayName: 'MacBook Pro',
            osLabel: 'macOS',
            formFactor: 'desktop',
          ),
          equals(Icons.laptop_mac_outlined),
        );
        expect(
          bfDeviceFormIcon(
            displayName: 'Win11 Workstation',
            osLabel: 'Windows',
            formFactor: 'desktop',
          ),
          equals(Icons.desktop_windows_outlined),
        );
        expect(
          bfDeviceFormIcon(
            displayName: 'Ubuntu Build Server',
            osLabel: 'Linux',
            formFactor: 'desktop',
            headless: true,
          ),
          equals(Icons.dns_outlined),
        );
        expect(
          bfDeviceFormIcon(
            displayName: 'iPhone 16',
            osLabel: 'iOS',
            formFactor: 'phone',
          ),
          equals(Icons.smartphone_outlined),
        );
        expect(
          bfDeviceFormIcon(
            displayName: 'iPad Air',
            osLabel: 'iPadOS',
            formFactor: 'tablet',
          ),
          equals(Icons.tablet_mac_outlined),
        );

        // 5 permission modes must have 5 distinct semantic icons:
        // plan->eye, default->shield, acceptEdits->pencil, auto->sparkles, high-priv->shieldAlert.
        const List<String> modes = <String>[
          'plan',
          'default',
          'acceptEdits',
          'auto',
          'bypassPermissions',
        ];
        final Set<IconData> permIcons = modes
            .map((String m) => bfPermModeStyle(m).icon)
            .toSet();
        final Set<BfIconKind> permIconKinds = modes
            .map((String m) => bfPermModeStyle(m).iconKind)
            .toSet();
        expect(permIcons.length, equals(5));
        expect(permIconKinds.length, equals(5));
        expect(bfPermModeStyle('plan').iconKind, equals(BfIconKind.eye));
        expect(bfPermModeStyle('default').iconKind, equals(BfIconKind.shield));
        expect(bfPermModeStyle('acceptEdits').iconKind, equals(BfIconKind.pencil));
        expect(bfPermModeStyle('auto').iconKind, equals(BfIconKind.sparkles));
        for (final String hiPriv in const <String>[
          'turbo',
          'fullAuto',
          'bypassPermissions',
          'yolo',
        ]) {
          expect(bfPermModeStyle(hiPriv).iconKind, equals(BfIconKind.shieldAlert));
          expect(bfPermModeStyle(hiPriv).accent, equals(BfPalette.amber));
        }

        // Attachment cards: video strictly lightweight card with movie_outlined (never image card).
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(
              home: Scaffold(
                body: SingleChildScrollView(
                  child: Column(
                    children: <Widget>[
                      ChatAttachmentCard(
                        att: ChatAttachmentRef(
                          attachmentId: 'v1',
                          fileName: 'clip.mp4',
                          mimeType: 'video/mp4',
                          sizeBytes: 25 * 1024 * 1024,
                        ),
                      ),
                      ChatAttachmentCard(
                        att: ChatAttachmentRef(
                          attachmentId: 'a1',
                          fileName: 'voice.mp3',
                          mimeType: 'audio/mpeg',
                          sizeBytes: 512 * 1024,
                        ),
                      ),
                      ChatAttachmentCard(
                        att: ChatAttachmentRef(
                          attachmentId: 'c1',
                          fileName: 'main.dart',
                          mimeType: 'text/plain',
                          sizeBytes: 4096,
                        ),
                      ),
                      ChatAttachmentCard(
                        att: ChatAttachmentRef(
                          attachmentId: 'z1',
                          fileName: 'release.zip',
                          mimeType: 'application/zip',
                          sizeBytes: 1024 * 1024,
                        ),
                      ),
                    ],
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('att_file_card_v1')), findsOneWidget);
        expect(find.byKey(const Key('att_image_card_v1')), findsNothing);
        expect(find.byIcon(Icons.movie_outlined), findsOneWidget);
        expect(find.byIcon(Icons.music_note_outlined), findsOneWidget);
        expect(find.byIcon(Icons.code_outlined), findsOneWidget);
        expect(find.byIcon(Icons.folder_zip_outlined), findsOneWidget);
      },
    );

    testWidgets(
      '2 & 3. Decoupled Model Base & Thinking Effort capsules, base-model dedup, Quota 5-segment bar & Context telemetry popover',
      (WidgetTester tester) async {
        // Base model deduplication merges (Low)/(Medium)/(High)/(xHigh) variants.
        VendorModelSpec makeModel(String id, String display) => VendorModelSpec(
              id: id,
              displayName: display,
              contextWindow: 200000,
              maxOutputTokens: 16384,
              supportsVision: true,
              supportsReasoning: true,
              priceInputPerM: 3.0,
              priceOutputPerM: 15.0,
              priceCacheReadPerM: 0.3,
              priceCacheCreatePerM: 3.75,
            );
        final List<VendorModelSpec> deduped =
            ModelTierSelectorSection.deduplicateBaseModels(
          <VendorModelSpec>[
            makeModel('gpt-5.4-low', 'gpt-5.4 (Low)'),
            makeModel('gpt-5.4-med', 'gpt-5.4 (Medium)'),
            makeModel('gpt-5.4-high', 'gpt-5.4 (High)'),
            makeModel('gpt-5.4-xhigh', 'gpt-5.4 (xHigh)'),
            makeModel('gpt-5.3-codex', 'gpt-5.3-codex'),
          ],
          'gpt-5.4-high',
        );
        expect(deduped.length, equals(2));
        expect(
          ModelTierSelectorSection.baseModelLabel(deduped.first.displayName),
          equals('gpt-5.4'),
        );
        expect(deduped.first.id, equals('gpt-5.4-high'));

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);
        // Set quota buckets with 1 active + 1 unbound channel to verify hiding.
        container.read(accountProvider.notifier).applySyncedAccount(
              quotaBuckets: const <QuotaBucketItem>[
                QuotaBucketItem(
                  vendorId: 'claude',
                  vendorLabel: 'Claude Code',
                  windowLabel: '5h',
                  usedRatio: 0.42,
                  remainingLabel: '剩余 58%',
                  resetLabel: '4:50 后重置',
                ),
                QuotaBucketItem(
                  vendorId: 'unlinked',
                  vendorLabel: 'Unlinked Vendor',
                  windowLabel: '5h',
                  usedRatio: 0,
                  remainingLabel: '未登录',
                  resetLabel: '',
                ),
              ],
            );
        final BotItem bot = container.read(workspaceProvider).bots.first;

        bool compactTriggered = false;
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: Column(
                  children: <Widget>[
                    const QuotaAccordionCard(),
                    ContextRingIndicator(
                      ratio: 0.56,
                      usage: const ContextUsage(
                        usedTokens: 112000,
                        windowSize: 200000,
                        tokensPerSec: 48.2,
                        ttftMs: 420,
                        lastTurnDurationMs: 2600,
                        cacheHitRatio: 0.78,
                      ),
                      onCompact: () => compactTriggered = true,
                    ),
                    ChatComposerBar(convId: 101, bot: bot),
                  ],
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        // Expand Quota accordion -> hides unbound channel & renders 5-segment progress bar.
        await tester.tap(find.byKey(const Key('quota_accordion_toggle')));
        await tester.pumpAndSettle();
        expect(find.text('Claude Code · 5h'), findsOneWidget);
        expect(find.textContaining('Unlinked Vendor'), findsNothing);
        expect(find.byType(BfSegmentedProgressBar), findsWidgets);

        // Streamlined composer bar: unified Model+tier capsule + Perm capsule (no standalone effort capsule).
        expect(find.byKey(const Key('composer_model_perm_btn')), findsOneWidget);
        expect(find.byKey(const Key('composer_effort_btn')), findsNothing);
        expect(find.byKey(const Key('composer_perm_btn')), findsOneWidget);
        expect(
          find.descendant(
            of: find.byKey(const Key('composer_model_perm_btn')),
            matching: find.textContaining(' · '),
          ),
          findsOneWidget,
        );

        // Tapping Model capsule opens anchored floating ComposerModelPopover with bottom thinking-tier segmented bar (brain + 思考强度).
        await tester.tap(find.byKey(const Key('composer_model_perm_btn')));
        await tester.pumpAndSettle();
        expect(
          find.byKey(const Key('composer_model_popover')),
          findsOneWidget,
        );
        expect(
          find.byKey(const Key('model_thinking_tier_footer')),
          findsOneWidget,
        );
        expect(find.text('思考强度'), findsOneWidget);
        expect(find.textContaining('未登录平台已自动隐藏'), findsNothing);
        expect(find.textContaining('管理账号'), findsNothing);
        Navigator.of(
          tester.element(find.byKey(const Key('composer_model_popover'))),
        ).pop();
        await tester.pumpAndSettle();

        // Tapping ContextRingIndicator opens telemetry popover + /compact button.
        await tester.tap(find.byType(ContextRingIndicator).first);
        await tester.pumpAndSettle();
        expect(
          find.byKey(const Key('context_telemetry_popover')),
          findsOneWidget,
        );
        expect(find.textContaining('48.2'), findsOneWidget);
        expect(find.textContaining('420 ms'), findsOneWidget);
        expect(find.textContaining('78%'), findsOneWidget);
        await tester.tap(find.byKey(const Key('context_popover_compact_btn')));
        await tester.pumpAndSettle();
        expect(compactTriggered, isTrue);
      },
    );

    testWidgets(
      '4 & 5. PhoneShell Option A de-jargoned copy (定时任务) + BotDevicesDualSection square grid',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(414, 896);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);
        container.read(phoneTabIndexProvider.notifier).state = 1; // Approvals/Activity tab

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(home: PhoneShell()),
          ),
        );
        await tester.pumpAndSettle();

        // De-jargoned copy: 定时任务 instead of 即将进行.
        expect(find.textContaining('定时任务'), findsWidgets);
        expect(find.text('即将进行'), findsNothing);

        // Devices square grid copy (`BF-482`): 设备 + 远程控制连接.
        final BotItem bot = container.read(workspaceProvider).bots.first;
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(body: BotDevicesDualSection(botId: bot.id)),
            ),
          ),
        );
        await tester.pumpAndSettle();
        expect(find.text('设备'), findsOneWidget);
        expect(find.byKey(const Key('device_square_grid')), findsOneWidget);
        expect(find.text('远程控制连接'), findsWidgets);
      },
    );

    testWidgets(
      '6. Gallery picker button invokes galleryImagePickerProvider & attaches uploaded photo to pending bar',
      (WidgetTester tester) async {
        bool galleryCalled = false;
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              galleryImagePickerProvider.overrideWithValue(() async {
                galleryCalled = true;
                return AudioUploadCandidate(
                  fileName: 'album_photo.png',
                  mimeType: 'image/png',
                  bytes: Uint8List.fromList(<int>[
                    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
                  ]),
                );
              }),
            ],
          ),
        );
        addTearDown(container.dispose);
        final BotItem bot = container.read(workspaceProvider).bots.first;

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(body: ChatComposerBar(convId: 101, bot: bot)),
            ),
          ),
        );
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('composer_attach_btn')), findsOneWidget);
        await tester.tap(find.byKey(const Key('composer_attach_btn')));
        await tester.pumpAndSettle();
        expect(
          find.byKey(const Key('composer_attach_gallery_item')),
          findsOneWidget,
        );
        await tester.tap(find.byKey(const Key('composer_attach_gallery_item')));
        await tester.pumpAndSettle();

        expect(galleryCalled, isTrue);
        final List<ChatAttachmentRef> pending =
            container.read(chatProvider).pendingAttachmentsFor(101);
        expect(
          pending.any((ChatAttachmentRef a) => a.fileName == 'album_photo.png'),
          isTrue,
        );
      },
    );

    test(
      '7. AccountNotifier.refreshQuota() parses real C11 acct.quota.get response via CoreHydrationMapper',
      () async {
        final _CoreQuotaRpcClient quotaRpc = _CoreQuotaRpcClient();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: quotaRpc),
        );
        addTearDown(container.dispose);

        await container.read(accountProvider.notifier).refreshQuota();
        final List<QuotaBucketItem> buckets =
            container.read(accountProvider).quotaBuckets;
        expect(buckets.length, equals(2));
        expect(
          buckets.any(
            (QuotaBucketItem b) =>
                b.vendorId == 'claude' &&
                b.vendorLabel == 'Claude Code' &&
                b.windowLabel == '5h' &&
                (b.usedRatio - 0.35).abs() < 0.01 &&
                b.remainingLabel == '剩余 65%',
          ),
          isTrue,
        );
        expect(
          buckets.any(
            (QuotaBucketItem b) =>
                b.vendorId == 'claude' &&
                b.windowLabel == '7d' &&
                (b.usedRatio - 0.62).abs() < 0.01 &&
                b.remainingLabel == '剩余 38%',
          ),
          isTrue,
        );
      },
    );
  });

  group('BF-355 & BF-356: HTTP port 41689, credential unpacking, 401 vs network error, and zero-delay startup splash', () {
    test(
      'exchangeEnrollmentCredentials unwraps C11 /rpc/sensitive result envelope and separates HTTP 401 from connection refused',
      () async {
        await HttpOverrides.runWithHttpOverrides(() async {
          // 1. Live local HttpServer returning exact C11 /rpc/sensitive 200 envelope
          final HttpServer srv200 =
              await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
          addTearDown(() => srv200.close(force: true));
          srv200.listen((HttpRequest req) async {
            expect(req.uri.path, equals('/rpc/sensitive'));
            req.response.statusCode = 200;
            req.response.headers.contentType = ContentType.json;
            req.response.write(
              jsonEncode(<String, Object?>{
                'id': 1,
                'ok': true,
                'result': <String, Object?>{
                  'ok': true,
                  'account_name': 'demo_user',
                  'session_token': 'bf_tok_real_123',
                  'ed25519_pub': 'a' * 64,
                },
              }),
            );
            await req.response.close();
          });

          final Map<String, Object?> okResp =
              await HttpWsPrimaryTransport.exchangeEnrollmentCredentials(
            PrimaryConnectionConfig(host: '127.0.0.1', port: srv200.port),
            params: const <String, Object?>{
              'action': 'login',
              'account_name': 'demo_user',
              'passphrase': 'secret',
            },
          );
          expect(okResp['ok'], isTrue);
          expect(okResp['account_name'], equals('demo_user'));
          expect(okResp['session_token'], equals('bf_tok_real_123'));
          expect(okResp['ed25519_pub'], equals('a' * 64));

          // 2. Live local HttpServer returning exact C11 HTTP 401 credential rejection
          final HttpServer srv401 =
              await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
          addTearDown(() => srv401.close(force: true));
          srv401.listen((HttpRequest req) async {
            req.response.statusCode = 401;
            req.response.headers.contentType = ContentType.json;
            req.response.write(
              jsonEncode(<String, Object?>{
                'id': 1,
                'ok': false,
                'error': <String, Object?>{
                  'code': -4,
                  'name': 'DM_PERM',
                  'message': 'unauthorized: enrollment credentials rejected',
                },
              }),
            );
            await req.response.close();
          });

          final Map<String, Object?> err401 =
              await HttpWsPrimaryTransport.exchangeEnrollmentCredentials(
            PrimaryConnectionConfig(host: '127.0.0.1', port: srv401.port),
            params: const <String, Object?>{
              'action': 'login',
              'account_name': 'demo_user',
              'passphrase': 'wrong',
            },
          );
          expect(err401['ok'], isFalse);
          expect(err401['http_status'], equals(401));
          expect(err401['error_kind'], equals('auth'));
          final ({EnrollmentErrorKind kind, String message}) authClassified =
              PrimarySessionController.classifyEnrollmentFailure(
            response: err401,
            targetHost: '192.0.2.5',
            targetPort: 41689,
          );
          expect(authClassified.kind, equals(EnrollmentErrorKind.authRejected));
          expect(authClassified.message, contains('账号或口令与主电脑不匹配'));

          // 3. Closed loopback port -> SocketException classified as networkUnreachable (NEVER wrong password)
          final HttpServer probe =
              await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
          final int closedPort = probe.port;
          await probe.close(force: true);

          final Map<String, Object?> netErr =
              await HttpWsPrimaryTransport.exchangeEnrollmentCredentials(
            PrimaryConnectionConfig(
              host: '127.0.0.1',
              port: closedPort,
              connectTimeout: const Duration(seconds: 2),
            ),
            params: const <String, Object?>{
              'action': 'login',
              'account_name': 'demo_user',
              'passphrase': 'secret',
            },
          );
          expect(netErr['ok'], isFalse);
          expect(netErr['error_kind'], equals('network'));
          final ({EnrollmentErrorKind kind, String message}) netClassified =
              PrimarySessionController.classifyEnrollmentFailure(
            response: netErr,
            targetHost: '127.0.0.1',
            targetPort: closedPort,
          );
          expect(
            netClassified.kind,
            equals(EnrollmentErrorKind.networkUnreachable),
          );
          expect(netClassified.message, contains('无法连接主电脑 127.0.0.1:$closedPort'));
          expect(netClassified.message, contains('在同一局域网下'));
          expect(netClassified.message, isNot(contains('跨网')));
          expect(netClassified.message, isNot(contains('账号或口令与主电脑不匹配')));
        }, _AllowLocalHttpOverrides());
      },
    );

    testWidgets(
      'EnrollScreen surfaces distinct messages for no peer vs unreachable host:port vs HTTP 401',
      (WidgetTester tester) async {
        await HttpOverrides.runWithHttpOverrides(() async {
          tester.view.physicalSize = const Size(390, 844);
          tester.view.devicePixelRatio = 1.0;
          addTearDown(tester.view.reset);

          // Bind a real 401 server and a closed port on loopback inside runAsync
          late HttpServer srv401;
          late int closedPort;
          await tester.runAsync(() async {
            srv401 = await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
            srv401.listen((HttpRequest req) async {
              req.response.statusCode = 401;
              req.response.headers.contentType = ContentType.json;
              req.response.write(
                jsonEncode(<String, Object?>{
                  'id': 1,
                  'ok': false,
                  'error': <String, Object?>{
                    'code': -4,
                    'message': 'unauthorized: enrollment credentials rejected',
                  },
                }),
              );
              await req.response.close();
            });

            final HttpServer tmpProbe =
                await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
            closedPort = tmpProbe.port;
            await tmpProbe.close(force: true);
          });
          addTearDown(() async {
            await tester.runAsync(() => srv401.close(force: true));
          });

          final ProviderContainer container = ProviderContainer(
            overrides: <Override>[
              lanDiscoveryServiceProvider.overrideWithValue(
                LanDiscoveryService(enableNetworkSocket: false),
              ),
            ],
          );
          addTearDown(container.dispose);

          await tester.pumpWidget(
            UncontrolledProviderScope(
              container: container,
              child: const BotFlowPortableApp(),
            ),
          );
          await tester.pumpAndSettle();

          // Case 1: No primary discovered
          await tester.enterText(find.byKey(const Key('enroll_account_input')), 'demo_user');
          await tester.enterText(find.byKey(const Key('enroll_passphrase_input')), 'pw');
          await tester.tap(find.byKey(const Key('enroll_manual_submit_btn')));
          await tester.pumpAndSettle();
          expect(find.text('暂未搜索到局域网主电脑，可点刷新或扫码登录'), findsOneWidget);
          expect(find.textContaining('跨网'), findsNothing);

          Future<void> flushRealHttp() async {
            for (int i = 0; i < 6; i++) {
              await tester.runAsync(() => Future<void>.delayed(const Duration(milliseconds: 30)));
              await tester.pump();
            }
          }

          // Case 2: Unreachable port -> shows host:port connection failure, NOT password mismatch
          container.read(accountProvider.notifier).upsertLanPeer(
                LanDiscoveredPeer(
                  deviceName: 'Offline-Mac',
                  host: '127.0.0.1',
                  port: closedPort,
                  accountHint: 'demo_user',
                  spkiFingerprint: '',
                ),
              );
          await tester.pumpAndSettle();
          await tester.enterText(find.byKey(const Key('enroll_passphrase_input')), 'pw');
          await tester.tap(find.byKey(const Key('enroll_manual_submit_btn')));
          await tester.pump();
          await flushRealHttp();
          await tester.pumpAndSettle();
          expect(
            find.textContaining('无法连接主电脑 127.0.0.1:$closedPort'),
            findsOneWidget,
          );
          expect(find.textContaining('在同一局域网下'), findsOneWidget);
          expect(find.textContaining('跨网'), findsNothing);

          // Case 3: HTTP 401 -> replaces peer on same host and shows explicit credential mismatch
          container.read(accountProvider.notifier).upsertLanPeer(
                LanDiscoveredPeer(
                  deviceName: 'Auth-Mac',
                  host: '127.0.0.1',
                  port: srv401.port,
                  accountHint: 'demo_user',
                  spkiFingerprint: '',
                ),
              );
          await tester.pumpAndSettle();
          expect(find.textContaining('已发现局域网主电脑：Auth-Mac'), findsOneWidget);
          await tester.enterText(find.byKey(const Key('enroll_passphrase_input')), 'wrong');
          await tester.pump();
          await tester.tap(find.byKey(const Key('enroll_manual_submit_btn')));
          await tester.pump();
          await flushRealHttp();
          await tester.pumpAndSettle();
          expect(find.textContaining('账号或口令与主电脑不匹配'), findsOneWidget);
        }, _AllowLocalHttpOverrides());
      },
    );

    testWidgets(
      'StartupSplashOverlay runs BF-090 portal-queue splash and <=260ms exit with 0 idle frames & full unmount',
      (WidgetTester tester) async {
        final ValueNotifier<bool> splashVisible = ValueNotifier<bool>(true);
        addTearDown(splashVisible.dispose);

        await tester.pumpWidget(
          MaterialApp(
            home: ValueListenableBuilder<bool>(
              valueListenable: splashVisible,
              builder: (BuildContext context, bool vis, Widget? _) {
                return Stack(
                  children: <Widget>[
                    const Scaffold(body: Center(child: Text('ReadyContent'))),
                    StartupSplashOverlay(visible: vis),
                  ],
                );
              },
            ),
          ),
        );
        await tester.pump();
        expect(find.byKey(const Key('startup_splash_overlay')), findsOneWidget);
        expect(
          find.byKey(const Key('startup_splash_stage_canvas')),
          findsOneWidget,
        );
        expect(find.byKey(const Key('startup_splash_wordmark')), findsOneWidget);
        expect(find.text('BotFlow'), findsOneWidget);
        expect(
          StartupSplashOverlay.exitDuration.inMilliseconds,
          lessThanOrEqualTo(260),
        );

        // Advance portal-queue frames so left portal opens and bot #0 emerges.
        for (int i = 0; i < 10; i++) {
          await tester.pump(const Duration(milliseconds: 50));
        }
        expect(find.byKey(const ValueKey<String>('startup_splash_bot_0')), findsOneWidget);

        // Flip ready -> immediately begins <=260ms exit collapse and unmounts completely.
        splashVisible.value = false;
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 100));
        expect(find.byKey(const Key('startup_splash_overlay')), findsOneWidget);

        for (int i = 0; i < 6; i++) {
          await tester.pump(const Duration(milliseconds: 50));
        }
        expect(find.byKey(const Key('startup_splash_overlay')), findsNothing);
        expect(find.text('ReadyContent'), findsOneWidget);
        expect(tester.binding.hasScheduledFrame, isFalse);
      },
    );
  });
}

class _AllowLocalHttpOverrides extends HttpOverrides {}

class _CoreQuotaRpcClient implements PortableRpcClient {
  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    if (method == 'acct.quota.get' || linkId == BfRpcIds.acctQuotaGet) {
      return <String, Object?>{
        'ok': true,
        'valid': true,
        'status': 'ok',
        'vendor': 'claude',
        'buckets': <Object?>[
          <String, Object?>{
            'window': '5h',
            'remaining_ratio': 0.65,
            'reset_ms': DateTime.now().millisecondsSinceEpoch + 3600000,
          },
          <String, Object?>{
            'window': '7d',
            'remaining_ratio': 0.38,
            'reset_ms': DateTime.now().millisecondsSinceEpoch + 86400000,
          },
        ],
      };
    }
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      const <String, Object?>{'ok': true};
}

class _FixedQrScannerChannel extends QrScannerChannel {
  _FixedQrScannerChannel(this.payload);

  final String payload;

  @override
  Future<String?> scanQrCode() async => payload;
}

class _DirectEnrollStubRpcClient implements PortableRpcClient {
  Map<String, Object?>? lastEnrollParams;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async {
    if (method == 'dev.cluster.enroll' || linkId == BfRpcIds.devClusterEnroll) {
      lastEnrollParams = Map<String, Object?>.of(params);
    }
    return const <String, Object?>{'ok': true};
  }
}

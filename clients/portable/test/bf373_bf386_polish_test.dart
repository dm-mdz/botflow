// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/proto/http_ws_transport.dart';
import 'package:botflow_portable/shared/proto/lan_discovery_service.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_models.dart';
import 'package:botflow_portable/shared/state/chat_push_helpers.dart';
import 'package:botflow_portable/shared/state/primary_session_helpers.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/chat_composer_bar.dart';
import 'package:botflow_portable/shared/widgets/enroll_screen.dart';

import 'support/test_fixtures.dart';

class _OkRegisterTransport implements PrimaryTransport {
  _OkRegisterTransport(this.connectionId, this.endpoint);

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
  Future<void> sendRegister(Map<String, Object?> payload) async {}

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    int frameFlags = 0,
  }) async {
    return const <String, Object?>{'ok': true, 'items': <Object?>[]};
  }
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-373: Cold-start UnmodifiableUint8ListView restore & conflict banner', () {
    test('zeroizeBytes & SecureStorageChannel.useSecret tolerate UnmodifiableUint8ListView from platform codec', () async {
      const MethodChannel channel = MethodChannel(SecureStorageChannel.channelName);
      final Map<String, Uint8List> backing = <String, Uint8List>{};
      final TestDefaultBinaryMessenger messenger =
          TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;

      messenger.setMockMethodCallHandler(channel, (MethodCall call) async {
        final Map<Object?, Object?> args =
            (call.arguments as Map<Object?, Object?>?) ?? <Object?, Object?>{};
        final String key = (args['key'] ?? '').toString();
        switch (call.method) {
          case 'put':
            final Uint8List raw = args['value']! as Uint8List;
            backing[key] = Uint8List.fromList(raw);
            return null;
          case 'get':
            final Uint8List? found = backing[key];
            if (found == null) return null;
            // Reproduces real Android/iOS StandardMessageCodec unmodifiable view.
            return Uint8List.fromList(found).asUnmodifiableView();
          case 'delete':
            backing.remove(key);
            return null;
          case 'contains':
            return backing.containsKey(key);
          default:
            return null;
        }
      });
      addTearDown(() => messenger.setMockMethodCallHandler(channel, null));

      final Uint8List roView =
          Uint8List.fromList(<int>[1, 2, 3, 4]).asUnmodifiableView();
      expect(() => zeroizeBytes(roView), returnsNormally);

      final SecureStorageChannel storage = SecureStorageChannel(channel: channel);
      const PrimaryConnectionConfig cfg = PrimaryConnectionConfig(
        host: '192.0.2.10',
        port: 41689,
        authToken: 'tok_cold_start_unmodifiable',
        accountName: 'demo_user',
      );
      final bool savedOk = await PrimarySessionHelpers.saveConfig(storage, cfg);
      expect(savedOk, isTrue);

      final PrimaryConnectionConfig? loaded =
          await PrimarySessionHelpers.loadSavedConfig(storage);
      expect(loaded, isNotNull);
      expect(loaded!.host, equals('192.0.2.10'));
      expect(loaded.authToken, equals('tok_cold_start_unmodifiable'));
      expect(loaded.accountName, equals('demo_user'));

      // Full PrimarySessionController.restoreSavedSession() cold-start path.
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int connId) async =>
            _OkRegisterTransport(connId, ep),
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
          primaryConnectorProvider.overrideWithValue(connector),
        ],
      );
      addTearDown(() async {
        await connector.dispose();
        container.dispose();
      });

      final bool restored = await container
          .read(primarySessionControllerProvider)
          .restoreSavedSession();
      expect(restored, isTrue);
      expect(container.read(accountProvider).enrolled, isTrue);
      expect(container.read(accountProvider).primaryHost, equals('192.0.2.10'));
      expect(container.read(accountProvider).accountName, equals('demo_user'));
    });

    testWidgets('EnrollScreen clears stale red peerNotFound banner as soon as LAN primary is discovered', (WidgetTester tester) async {
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          primaryConnectorProvider.overrideWithValue(TestPortableRpcClient()),
          lanDiscoveryServiceProvider.overrideWithValue(
            LanDiscoveryService(enableNetworkSocket: false),
          ),
          lanPeerReachabilityProberProvider.overrideWithValue(
            (LanDiscoveredPeer _) async => true,
          ),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: EnrollScreen(standalone: true)),
          ),
        ),
      );
      await tester.pumpAndSettle();

      // Trigger login before any LAN peer has responded -> red peerNotFound banner shown.
      await tester.enterText(find.byKey(const Key('enroll_account_input')), 'demo_user');
      await tester.enterText(
        find.byKey(const Key('enroll_passphrase_input')),
        'secret123',
      );
      await tester.tap(find.byKey(const Key('enroll_manual_submit_btn')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('enroll_status_banner')), findsOneWidget);
      expect(find.textContaining('暂未搜索到局域网主电脑'), findsOneWidget);

      // LAN primary arrives -> green discovered pill shows AND stale red banner vanishes!
      container.read(accountProvider.notifier).upsertLanPeer(
            const LanDiscoveredPeer(
              deviceName: 'primary-mac-01',
              host: '192.0.2.10',
              port: 41689,
              accountHint: 'demo_user',
              spkiFingerprint: '',
              role: 'primary',
              reachable: true,
            ),
          );
      await tester.pumpAndSettle();

      expect(find.textContaining('primary-mac-01'), findsOneWidget);
      expect(find.byKey(const Key('enroll_primary_badge')), findsOneWidget);
      expect(find.byKey(const Key('enroll_status_banner')), findsNothing);
      expect(find.textContaining('暂未搜索到局域网主电脑'), findsNothing);
    });
  });

  group('BF-385 & BF-387: Thinking field compat and permMode 全自动 label', () {
    test('parseWireChatMessage & reduceTurnStreamPush handle thinking/thinking_text/thinking_ms', () {
      final ChatMessage msgA = parseWireChatMessage(
        const <String, Object?>{
          'conv_id': 101,
          'conv_seq': 7,
          'msg_id': 701,
          'sender_type': 'bot',
          'body_text': '完成分析',
          'thinking_text': '先校验 schema 再检查网关状态',
          'thinking_ms': 2450,
        },
        fallbackConvId: 101,
      );
      expect(msgA.thinkingSummary, equals('先校验 schema 再检查网关状态'));
      expect(msgA.elapsedMs, equals(2450));

      final ChatMessage msgB = parseWireChatMessage(
        const <String, Object?>{
          'conv_id': 101,
          'conv_seq': 8,
          'msg_id': 702,
          'sender_type': 'bot',
          'body_text': '已提交',
          'thinking': '对比两套方案后选 A',
          'thinking_ms': 1300,
        },
        fallbackConvId: 101,
      );
      expect(msgB.thinkingSummary, equals('对比两套方案后选 A'));
      expect(msgB.elapsedMs, equals(1300));

      final TurnStreamSnapshot? s1 = reduceTurnStreamPush(
        existing: null,
        payload: const <String, Object?>{
          'conv_id': 101,
          'bot_id': 101,
          'turn_id': 9,
          'kind': 'thinking',
          'thinking_text': '正在推演…',
        },
        nowMs: 1000,
      );
      expect(s1?.thinkingText, equals('正在推演…'));
      final TurnStreamSnapshot? s2 = reduceTurnStreamPush(
        existing: s1,
        payload: const <String, Object?>{
          'conv_id': 101,
          'bot_id': 101,
          'turn_id': 9,
          'kind': 'done',
          'thinking_ms': 1800,
        },
        nowMs: 2800,
      );
      expect(s2?.elapsedMs, equals(1800));
    });

    testWidgets('ChatComposerBar renders 全自动 (never 全自动执行 or turbo) for turbo/bypassPermissions', (WidgetTester tester) async {
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(),
      );
      addTearDown(container.dispose);

      const BotItem turboBot = BotItem(
        id: 501,
        projId: 1,
        groupId: 1,
        name: '极速 Bot',
        roleTitle: '自动执行',
        vendorId: 'gemini',
        modelId: 'gemini-2.5-pro',
        permMode: 'turbo',
        execDeviceId: 'dev-mac-m4',
        bindEpoch: 1,
        accentColorValue: 0xFF2563EB,
      );

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(
              body: ChatComposerBar(
                convId: 501,
                bot: turboBot,
                v21MobileStyle: true,
              ),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.text('全自动'), findsOneWidget);
      expect(find.text('全自动执行'), findsNothing);
      expect(find.text('turbo'), findsNothing);
    });
  });
}

import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:ui' as ui;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/file_share_channel.dart';
import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/media/http_blob_transport.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/http_ws_transport.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_push_wire_parser.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/primary_session_hydrator.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/composer_model_popover.dart';
import 'package:botflow_portable/shared/widgets/composer_model_popover_footer.dart';
import 'package:botflow_portable/shared/widgets/phone_chat_message_row.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar_painter.dart';
import 'package:botflow_portable/shared/widgets/plush_compositor.dart';

import 'support/test_fixtures.dart';

class _MemSecureStorage extends SecureStorageChannel {
  final Map<String, Uint8List> store = <String, Uint8List>{};

  @override
  Future<void> put(String key, Uint8List bytes) async {
    store[key] = Uint8List.fromList(bytes);
  }

  @override
  Future<Uint8List?> get(String key) async => store[key];

  @override
  Future<void> delete(String key) async {
    store.remove(key);
  }
}

class _FakeRpc implements PortableRpcClient {
  _FakeRpc(this.handler);

  final Future<Map<String, Object?>> Function(
    String method,
    Map<String, Object?> params,
    int? linkId,
  ) handler;

  final List<({String method, Map<String, Object?> params, int? linkId})> calls =
      <({String method, Map<String, Object?> params, int? linkId})>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) {
    calls.add((
      method: method,
      params: Map<String, Object?>.from(params),
      linkId: linkId,
    ));
    return handler(method, params, linkId);
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

class _RecordingFileShareChannel extends FileShareChannel {
  final List<({String fileName, String mimeType, Uint8List bytes})> calls =
      <({String fileName, String mimeType, Uint8List bytes})>[];

  @override
  Future<FileShareResult> shareFile({
    required String fileName,
    required String mimeType,
    required Uint8List bytes,
    String? url,
  }) async {
    calls.add((
      fileName: fileName,
      mimeType: mimeType,
      bytes: Uint8List.fromList(bytes),
    ));
    return const FileShareResult(ok: true);
  }
}

const BotItem _kTestBot = BotItem(
  id: 11,
  projId: 1,
  groupId: 1,
  roleId: 1,
  name: 'Bot A',
  roleTitle: '研发',
  vendorId: 'claude',
  modelId: 'claude-sonnet-4',
  permMode: 'default',
  execDeviceId: '',
  bindEpoch: 1,
  accentColorValue: 0xFF4D8DFF,
);

class _RecordingBlobTransport extends HttpBlobChannelTransport {
  _RecordingBlobTransport({
    required super.configProvider,
    required this.thumbBytes,
    required this.originalBytes,
  });

  final Uint8List thumbBytes;
  final Uint8List originalBytes;
  final List<({String token, bool thumb, bool download, String? fileName})> requests =
      <({String token, bool thumb, bool download, String? fileName})>[];

  @override
  Future<Uint8List?> fetchPreviewBytes({
    required String token,
    bool thumb = false,
    bool download = false,
    String? fileName,
  }) async {
    requests.add((
      token: token,
      thumb: thumb,
      download: download,
      fileName: fileName,
    ));
    return thumb ? thumbBytes : originalBytes;
  }
}

/// 1x1 transparent PNG bytes for headless widget image rendering.
final Uint8List _kTinyPng = Uint8List.fromList(<int>[
  0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
  0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
  0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
  0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4,
  0x89, 0x00, 0x00, 0x00, 0x0A, 0x49, 0x44, 0x41,
  0x54, 0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00,
  0x05, 0x00, 0x01, 0x0D, 0x0A, 0x2D, 0xB4, 0x00,
  0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE,
  0x42, 0x60, 0x82,
]);

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-686 Portable model catalog force refresh (7937 force=true)', () {
    test('forceRefreshCatalog sends force:true, settles on catalog_models_updated push & reports newCount', () async {
      int listCalls = 0;
      final _FakeRpc rpc = _FakeRpc((String method, Map<String, Object?> params, int? linkId) async {
        listCalls += 1;
        if (params['force'] == true) {
          return <String, Object?>{
            'ok': true,
            'refresh_triggered': true,
            'probing': true,
            'vendors': <Object?>[
              <String, Object?>{
                'id': 'claude',
                'models_live': true,
                'models': <Object?>[
                  <String, Object?>{'id': 'claude-sonnet-4', 'display_name': 'Claude Sonnet 4'},
                ],
              },
            ],
          };
        }
        return <String, Object?>{
          'ok': true,
          'vendors': <Object?>[
            <String, Object?>{
              'id': 'claude',
              'models_live': true,
              'models': <Object?>[
                <String, Object?>{'id': 'claude-sonnet-4', 'display_name': 'Claude Sonnet 4'},
                <String, Object?>{'id': 'claude-opus-4-6', 'display_name': 'Claude Opus 4.6'},
              ],
            },
          ],
        };
      });

      final CatalogModelsNotifier notifier = CatalogModelsNotifier(
        const CatalogModelsState.empty(),
        rpc: rpc,
        forceRefreshFallbackTimeout: const Duration(milliseconds: 500),
      );
      addTearDown(notifier.dispose);

      // Seed baseline with 1 model first.
      notifier.applyCatalogListResponse(<String, Object?>{
        'ok': true,
        'vendors': <Object?>[
          <String, Object?>{
            'id': 'claude',
            'models_live': true,
            'models': <Object?>[
              <String, Object?>{'id': 'claude-sonnet-4', 'display_name': 'Claude Sonnet 4'},
            ],
          },
        ],
      });

      final CatalogForceRefreshResult res =
          await notifier.forceRefreshCatalog(deviceId: 'dev-mac-1');
      expect(res.ok, isTrue);
      expect(res.probing, isTrue);
      expect(notifier.state.refreshing, isTrue);
      expect(rpc.calls.first.method, equals('catalog.list'));
      expect(rpc.calls.first.params['force'], isTrue);
      expect(rpc.calls.first.params['device_id'], equals('dev-mac-1'));

      // Push arrives -> re-fetches force:false, cancels 15s timer, clears spinner & shows newCount.
      notifier.applyAcctPush(<String, Object?>{
        'event': 'catalog_models_updated',
        'device_id': 'dev-mac-1',
        'model_count': 2,
      });
      await Future<void>.delayed(const Duration(milliseconds: 30));
      expect(listCalls, equals(2));
      expect(notifier.state.refreshing, isFalse);
      expect(notifier.state.refreshHint, equals('发现 1 个新模型'));
    });

    test('forceRefreshCatalog handles throttled cooldown hint and fallback timer recovery when push drops', () async {
      bool returnThrottled = true;
      final _FakeRpc rpc = _FakeRpc((String method, Map<String, Object?> params, int? linkId) async {
        if (returnThrottled) {
          return <String, Object?>{
            'ok': true,
            'throttled': true,
            'retry_after_ms': 22400,
            'vendors': const <Object?>[],
          };
        }
        return <String, Object?>{
          'ok': true,
          'refresh_triggered': params['force'] == true,
          'probing': params['force'] == true,
          'vendors': <Object?>[
            <String, Object?>{
              'id': 'codex',
              'models_live': true,
              'models': <Object?>[
                <String, Object?>{'id': 'gpt-5-codex', 'display_name': 'GPT-5 Codex'},
              ],
            },
          ],
        };
      });

      final CatalogModelsNotifier notifier = CatalogModelsNotifier(
        const CatalogModelsState.empty(),
        rpc: rpc,
        forceRefreshFallbackTimeout: const Duration(milliseconds: 40),
      );
      addTearDown(notifier.dispose);

      final CatalogForceRefreshResult throttled =
          await notifier.forceRefreshCatalog();
      expect(throttled.ok, isTrue);
      expect(throttled.throttled, isTrue);
      expect(throttled.retryAfterMs, equals(22400));
      expect(notifier.state.refreshing, isFalse);
      expect(notifier.state.refreshHint, equals('刷新过快，约 23 秒后可重试'));

      // Push dropped -> fallback timer clears spinner cleanly.
      returnThrottled = false;
      final CatalogForceRefreshResult probing =
          await notifier.forceRefreshCatalog();
      expect(probing.probing, isTrue);
      expect(notifier.state.refreshing, isTrue);
      await Future<void>.delayed(const Duration(milliseconds: 80));
      expect(notifier.state.refreshing, isFalse);
      expect(notifier.state.refreshHint, isNotEmpty);
    });

    testWidgets('ComposerModelPopover renders always-visible refresh button & permanent working device bar', (WidgetTester tester) async {
      final _FakeRpc rpc = _FakeRpc((String method, Map<String, Object?> params, int? linkId) async {
        return <String, Object?>{
          'ok': true,
          'vendors': <Object?>[
            <String, Object?>{
              'id': 'claude',
              'models_live': true,
              'models': <Object?>[
                <String, Object?>{'id': 'claude-sonnet-4', 'display_name': 'Claude Sonnet 4'},
              ],
            },
          ],
        };
      });
      const BotItem bot = _kTestBot;
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          extra: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            clusterProvider.overrideWith(
              (Ref ref) => ClusterNotifier(const ClusterState.empty(), rpc: rpc),
            ),
            catalogModelsProvider.overrideWith(
              (Ref ref) => CatalogModelsNotifier(
                const CatalogModelsState.empty(),
                rpc: rpc,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(
              body: SizedBox(
                width: 332,
                child: ComposerModelPopover(bot: bot),
              ),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      // BF-686: always-visible refresh button using BfLinearIcon(BfIconKind.refresh).
      expect(find.byKey(const Key('portable_refresh_models_btn')), findsOneWidget);
      // BF-692: working device bar permanently mounted even when cluster nodes are empty!
      expect(find.byKey(const Key('model_exec_device_accordion')), findsOneWidget);

      await tester.tap(find.byKey(const Key('portable_refresh_models_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any((c) => c.method == 'catalog.list' && c.params['force'] == true),
        isTrue,
      );
      expect(find.byKey(const Key('portable_refresh_models_hint')), findsOneWidget);
    });
  });

  group('BF-692 Portable compute snapshot cache & single-authority device picker', () {
    test('ClusterSnapshotCache persists bf.prefs.compute_nodes_snapshot via SecureStorageChannel & hydrates offline on cold boot', () async {
      final _MemSecureStorage storage = _MemSecureStorage();
      final ClusterSnapshotCache cache = ClusterSnapshotCache(storage: storage);

      final List<ClusterNode> liveNodes = CoreHydrationMapper.parseClusterNodes(
        <String, Object?>{
          'ok': true,
          'nodes': <Object?>[
            <String, Object?>{
              'device_id': 'mac-primary',
              'name': 'Mac Mini',
              'os': 'macOS',
              'role_tier': 20,
              'device_form_factor': 'desktop',
              'online': true,
              'is_primary': true,
              'can_run_bot': true,
              'vendor_ready': true,
              'harnesses_json': <String, Object?>{'claude': true},
            },
            <String, Object?>{
              'device_id': 'win-worker',
              'name': 'desktop-win-01',
              'os': 'Windows',
              'role_tier': 10,
              'device_form_factor': 'desktop',
              'online': false,
              'can_run_bot': true,
              'vendor_ready': false,
            },
            <String, Object?>{
              'device_id': 'iphone-ctrl',
              'name': 'iPhone',
              'os': 'iOS',
              'role_tier': 1,
              'device_form_factor': 'phone',
              'online': true,
              'can_run_bot': false,
            },
          ],
        },
        primaryDeviceId: 'mac-primary',
      );
      expect(liveNodes[0].canRunBot, isTrue);
      expect(liveNodes[0].vendorReady, isTrue);
      expect(liveNodes[1].canRunBot, isTrue);
      expect(liveNodes[1].vendorReady, isFalse);
      expect(liveNodes[2].canRunBot, isFalse);

      await cache.saveSnapshot(liveNodes);
      expect(storage.store.containsKey('bf.prefs.compute_nodes_snapshot'), isTrue);

      final _FakeRpc rpc = _FakeRpc((_, __, ___) async => const <String, Object?>{'ok': true});
      final ClusterNotifier coldNotifier = ClusterNotifier(
        const ClusterState.empty(),
        rpc: rpc,
        snapshotCache: cache,
      );
      addTearDown(coldNotifier.dispose);
      await Future<void>.delayed(const Duration(milliseconds: 20));

      // Only compute nodes hydrated, all marked offline until live 6401 confirms.
      expect(coldNotifier.state.computeNodes.length, equals(2));
      expect(coldNotifier.state.computeNodes.every((ClusterNode n) => !n.online), isTrue);
      expect(
        coldNotifier.state.computeNodes.map((ClusterNode n) => n.deviceId),
        containsAll(<String>['mac-primary', 'win-worker']),
      );

      await coldNotifier.clearCachedSnapshot();
      expect(storage.store.containsKey('bf.prefs.compute_nodes_snapshot'), isFalse);
    });

    testWidgets('ComposerModelPopoverFooter lists offline & unconfigured canRunBot devices without hiding them', (WidgetTester tester) async {
      final List<ClusterNode> nodes = <ClusterNode>[
        const ClusterNode(
          deviceId: 'mac-primary',
          displayName: 'Mac Mini',
          osLabel: 'macOS',
          nodeTier: 20,
          formFactor: DeviceFormFactor.desktop,
          online: true,
          rttMs: 1,
          isPrimary: true,
          canRunBot: true,
          vendorReady: true,
        ),
        const ClusterNode(
          deviceId: 'win-offline',
          displayName: 'desktop-win-01 Offline',
          osLabel: 'Windows',
          nodeTier: 10,
          formFactor: DeviceFormFactor.desktop,
          online: false,
          rttMs: 0,
          canRunBot: true,
          vendorReady: true,
        ),
        const ClusterNode(
          deviceId: 'linux-no-eng',
          displayName: 'Linux Box',
          osLabel: 'Linux',
          nodeTier: 10,
          formFactor: DeviceFormFactor.desktop,
          online: true,
          rttMs: 4,
          canRunBot: true,
          vendorReady: false,
        ),
      ];
      String? pickedDev;

      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: SizedBox(
              width: 332,
              child: ComposerModelPopoverFooter(
                vendorId: 'claude',
                tierChoices: const <String>['low', 'high'],
                selectedTier: 'high',
                hasServiceTier: false,
                selectedServiceTier: '',
                computers: nodes,
                activeExecDeviceId: 'mac-primary',
                deviceListOpen: true,
                switchingDevice: false,
                onSelectTier: (_) {},
                onSelectServiceTier: (_) {},
                onToggleDeviceList: () {},
                onSelectExecDevice: (ClusterNode n) => pickedDev = n.deviceId,
              ),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('model_exec_device_opt_mac-primary')), findsOneWidget);
      expect(find.byKey(const Key('model_exec_device_opt_win-offline')), findsOneWidget);
      expect(find.byKey(const Key('model_exec_device_opt_linux-no-eng')), findsOneWidget);
      expect(find.text('离线'), findsOneWidget);
      expect(find.text('未配置该引擎'), findsOneWidget);

      // Tapping offline device is disabled (never triggers switch).
      await tester.tap(find.byKey(const Key('model_exec_device_opt_win-offline')));
      await tester.pump();
      expect(pickedDev, isNull);
    });
  });

  group('BF-711 P1.2 Portable 5696 25,000ms timeout alignment', () {
    test('resolveEffectiveRpcTimeout uses 25,000ms for tool.file.preview_token and preserves 12s default for normal RPCs', () {
      const Duration default12s = Duration(seconds: 12);
      expect(
        HttpWsPrimaryTransport.resolveEffectiveRpcTimeout(
          method: 'tool.file.preview_token',
          defaultTimeout: default12s,
        ),
        equals(const Duration(milliseconds: 25000)),
      );
      expect(
        HttpWsPrimaryTransport.resolveEffectiveRpcTimeout(
          method: 'chat.msg.history',
          defaultTimeout: default12s,
        ),
        equals(default12s),
      );
      expect(
        HttpWsPrimaryTransport.resolveEffectiveRpcTimeout(
          method: 'dev.node.list',
          defaultTimeout: const Duration(seconds: 10),
        ),
        equals(const Duration(seconds: 10)),
      );
    });

    test('real HttpWsPrimaryTransport.sendRpc lets tool.file.preview_token survive past short default timeout while normal RPC times out', () async {
      final HttpOverrides? prevHttpOverrides = HttpOverrides.current;
      HttpOverrides.global = null;
      addTearDown(() => HttpOverrides.global = prevHttpOverrides);
      final HttpServer server = await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
      addTearDown(() => server.close(force: true));

      server.listen((HttpRequest req) async {
        await utf8.decoder.bind(req).join();
        await Future<void>.delayed(const Duration(milliseconds: 350));
        req.response.statusCode = 200;
        req.response.headers.contentType = ContentType.json;
        req.response.write(jsonEncode(<String, Object?>{
          'ok': true,
          'result': <String, Object?>{'ok': true, 'token': 'tok-slow-ok'},
        }));
        await req.response.close();
      });

      final PrimaryConnectionConfig cfg = PrimaryConnectionConfig(
        host: InternetAddress.loopbackIPv4.address,
        port: server.port,
        scheme: 'http',
        requestTimeout: const Duration(milliseconds: 150),
      );
      final HttpWsPrimaryTransport transport = HttpWsPrimaryTransport(
        connectionId: 1,
        config: cfg,
        endpoint: cfg.toEndpoint(),
        enablePushWebSocket: false,
      );
      addTearDown(transport.closeGracefully);

      // Normal RPC honors short default timeout and throws TimeoutException.
      await expectLater(
        transport.sendRpc(
          linkId: 5911,
          method: 'chat.msg.history',
          params: const <String, Object?>{},
          frameFlags: 0,
        ),
        throwsA(isA<TimeoutException>()),
      );

      // 5696 tool.file.preview_token uses 25,000ms floor and succeeds cleanly!
      final Map<String, Object?> resp = await transport.sendRpc(
        linkId: 5696,
        method: 'tool.file.preview_token',
        params: const <String, Object?>{'sha256': 'abc123', 'max_uses': 6},
        frameFlags: 0,
      );
      expect(resp['ok'], isTrue);
      expect(resp['token'], equals('tok-slow-ok'));
    });
  });

  group('BF-714 Captionless bot attachments_json + ?thumb=1 + FileShareChannel', () {
    test('parseWireChatMessage & wirePayloadHasMsgBody preserve captionless bot attachments_json', () {
      final Map<String, Object?> pushPayload = <String, Object?>{
        'conv_id': 101,
        'conv_seq': 88,
        'msg_id': 880,
        'sender_type': 'bot',
        'sender_bot_id': 11,
        'sender_name': 'Bot A',
        'body_text': '',
        'attachments_json': jsonEncode(<Object?>[
          <String, Object?>{
            'attachment_id': '42',
            'name': 'report.pdf',
            'path': '/Volumes/Example/report.pdf',
            'sha256': 'deadbeef01',
            'mime_type': 'application/pdf',
            'size_bytes': 2048,
            'kind': 'file',
            'origin_device_id': 'mac-primary',
          },
        ]),
      };
      expect(wirePayloadHasMsgBody(pushPayload), isTrue);
      final ChatMessage msg = parseWireChatMessage(
        pushPayload,
        fallbackConvId: 101,
        botDisplayName: 'Bot A',
      );
      expect(msg.isUser, isFalse);
      expect(msg.isSystem, isFalse);
      expect(msg.content, isEmpty);
      expect(msg.attachments.length, equals(1));
      expect(msg.attachments.first.sha256, equals('deadbeef01'));
      expect(msg.attachments.first.originDeviceId, equals('mac-primary'));
    });

    test('FileShareChannel invokes botflow.native/file_share shareFile with sanitized payload & fails closed on error', () async {
      final List<MethodCall> recorded = <MethodCall>[];
      const MethodChannel channel = MethodChannel(FileShareChannel.channelName);
      bool nextOk = true;
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, (MethodCall call) async {
        recorded.add(call);
        return nextOk
            ? <String, Object?>{'ok': true}
            : <String, Object?>{'ok': false, 'error': 'denied'};
      });
      addTearDown(() {
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(channel, null);
      });

      final FileShareChannel share = FileShareChannel(channel: channel);
      final FileShareResult okRes = await share.shareFile(
        fileName: '/tmp/dir/demo.pdf',
        mimeType: 'application/pdf',
        bytes: Uint8List.fromList(<int>[1, 2, 3, 4]),
      );
      expect(okRes.ok, isTrue);
      expect(recorded.length, equals(1));
      expect(recorded.first.method, equals('shareFile'));
      final Map<Object?, Object?> args =
          recorded.first.arguments! as Map<Object?, Object?>;
      expect(args['fileName'], equals('demo.pdf'));
      expect(args['mimeType'], equals('application/pdf'));
      expect(args['bytes'], equals(Uint8List.fromList(<int>[1, 2, 3, 4])));

      nextOk = false;
      final FileShareResult errRes = await share.shareFile(
        fileName: 'demo.pdf',
        mimeType: 'application/pdf',
        bytes: Uint8List.fromList(<int>[1, 2]),
      );
      expect(errRes.ok, isFalse);
      expect(errRes.error, equals('denied'));

      final FileShareResult emptyRes = await share.shareFile(
        fileName: 'empty.pdf',
        mimeType: 'application/pdf',
        bytes: Uint8List(0),
      );
      expect(emptyRes.ok, isFalse);
    });

    test('real HttpBlobChannelTransport.fetchPreviewBytes hits ?thumb=1 and ?download=1&filename=<encoded> over HTTP', () async {
      final HttpOverrides? prevHttpOverrides = HttpOverrides.current;
      HttpOverrides.global = null;
      addTearDown(() => HttpOverrides.global = prevHttpOverrides);

      final List<String> uris = <String>[];
      final Uint8List origBytes = Uint8List.fromList(utf8.encode('%PDF-1.7-EXACT-HTTP'));
      final HttpServer server = await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
      addTearDown(() => server.close(force: true));
      server.listen((HttpRequest req) async {
        uris.add(req.uri.toString());
        req.response.statusCode = 200;
        req.response.add(req.uri.queryParameters['thumb'] == '1' ? _kTinyPng : origBytes);
        await req.response.close();
      });

      final PrimaryConnectionConfig cfg = PrimaryConnectionConfig(
        host: InternetAddress.loopbackIPv4.address,
        port: server.port,
        scheme: 'http',
      );
      final HttpBlobChannelTransport blob = HttpBlobChannelTransport(
        configProvider: () => cfg,
      );

      final Uint8List? t = await blob.fetchPreviewBytes(token: 'tok-714', thumb: true);
      final Uint8List? d = await blob.fetchPreviewBytes(
        token: 'tok-714',
        download: true,
        fileName: 'brief.pdf',
      );
      expect(t, equals(_kTinyPng));
      expect(d, equals(origBytes));
      expect(uris, contains('/file/tok-714?thumb=1'));
      expect(uris, contains('/file/tok-714?download=1&filename=brief.pdf'));
    });

    testWidgets('Captionless bot attachment fetches ?thumb=1 and Save/Share downloads ?download=1 original bytes via FileShareChannel', (WidgetTester tester) async {
      final Uint8List pdfBytes = Uint8List.fromList(utf8.encode('%PDF-1.7-EXACT-ORIGINAL'));
      final _FakeRpc rpc = _FakeRpc((String method, Map<String, Object?> params, int? linkId) async {
        return <String, Object?>{'ok': true, 'token': 'tok-att-714'};
      });
      final _RecordingFileShareChannel shareChannel = _RecordingFileShareChannel();
      const PrimaryConnectionConfig connCfg = PrimaryConnectionConfig(
        host: '127.0.0.1',
        port: 41689,
        scheme: 'http',
      );
      final _RecordingBlobTransport blob = _RecordingBlobTransport(
        configProvider: () => connCfg,
        thumbBytes: _kTinyPng,
        originalBytes: pdfBytes,
      );

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          extra: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            primaryConnectionConfigProvider.overrideWith((Ref ref) => connCfg),
            blobChannelTransportProvider.overrideWithValue(blob),
            fileShareChannelProvider.overrideWithValue(shareChannel),
          ],
        ),
      );
      addTearDown(container.dispose);

      const ChatMessage botMsg = ChatMessage(
        convId: 101,
        convSeq: 90,
        msgId: 900,
        clientMsgId: 'bot_att_only_90',
        senderName: 'Bot A',
        senderBotId: 11,
        isUser: false,
        content: '',
        createdAtMs: 1700000000000,
        attachments: <ChatAttachmentRef>[
          ChatAttachmentRef(
            attachmentId: '7141',
            fileName: 'shot.png',
            mimeType: 'image/png',
            sizeBytes: 128,
            path: '/Volumes/Example/shot.png',
            sha256: 'sha_img_714',
            originDeviceId: 'mac-primary',
          ),
          ChatAttachmentRef(
            attachmentId: '7142',
            fileName: 'brief.pdf',
            mimeType: 'application/pdf',
            sizeBytes: 2048,
            path: '/Volumes/Example/brief.pdf',
            sha256: 'sha_pdf_714',
            originDeviceId: 'mac-primary',
          ),
        ],
      );

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(
              body: SingleChildScrollView(
                child: PhoneChatMessageRow(
                  message: botMsg,
                  senderBot: _kTestBot,
                  account: AccountState.empty(),
                ),
              ),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('bubble_attachments_bot_att_only_90')), findsOneWidget);
      expect(find.byKey(const Key('att_image_card_7141')), findsOneWidget);
      expect(find.byKey(const Key('att_file_card_7142')), findsOneWidget);
      expect(
        blob.requests.any((r) => r.token == 'tok-att-714' && r.thumb && !r.download),
        isTrue,
      );

      // Verify 5696 call sent sha256, device_id, max_uses:6 and ZERO work_dir/root_dir.
      final ({int? linkId, String method, Map<String, Object?> params}) first5696 =
          rpc.calls.firstWhere((c) => c.method == 'tool.file.preview_token');
      expect(first5696.params['sha256'], equals('sha_img_714'));
      expect(first5696.params['device_id'], equals('mac-primary'));
      expect(first5696.params['max_uses'], equals(6));
      expect(first5696.params.containsKey('work_dir'), isFalse);
      expect(first5696.params.containsKey('root_dir'), isFalse);

      // Tap Save/Share button on PDF card -> downloads ?download=1&filename=brief.pdf & invokes FileShareChannel!
      final Finder pdfSaveBtn = find.descendant(
        of: find.byKey(const Key('att_file_card_7142')),
        matching: find.byKey(const Key('attachment_save_btn')),
      );
      expect(pdfSaveBtn, findsOneWidget);
      await tester.tap(pdfSaveBtn);
      await tester.pumpAndSettle();

      expect(
        blob.requests.any(
          (r) =>
              r.token == 'tok-att-714' &&
              r.download &&
              r.fileName == 'brief.pdf',
        ),
        isTrue,
      );
      expect(shareChannel.calls.length, equals(1));
      expect(shareChannel.calls.first.fileName, equals('brief.pdf'));
      expect(shareChannel.calls.first.mimeType, equals('application/pdf'));
      expect(shareChannel.calls.first.bytes, equals(pdfBytes));
    });
  });

  group('BF-691 PlushAvatar silhouette, Directory.systemTemp cache & atomic swap', () {
    test('PlushDiskCache enforces <=64 entries and <=1.5MiB LRU caps in temp dir', () async {
      final Directory tmpDir =
          await Directory.systemTemp.createTemp('bf691_cache_test_');
      addTearDown(() async {
        if (await tmpDir.exists()) {
          await tmpDir.delete(recursive: true);
        }
      });

      final PlushDiskCache entryCache = PlushDiskCache(
        rootDir: tmpDir,
        maxEntries: 64,
        maxTotalBytes: 1536 * 1024,
      );
      for (int i = 0; i < 70; i += 1) {
        final bool ok = await entryCache.write('look_$i', _kTinyPng);
        expect(ok, isTrue);
      }
      final ({int count, int totalBytes}) st1 = await entryCache.stats();
      expect(st1.count, lessThanOrEqualTo(64));
      expect(st1.totalBytes, lessThanOrEqualTo(1536 * 1024));
      expect(await entryCache.read('look_69'), equals(_kTinyPng));

      // Verify byte cap eviction <= 1.5 MiB.
      final Directory byteDir =
          await Directory.systemTemp.createTemp('bf691_bytes_test_');
      addTearDown(() async {
        if (await byteDir.exists()) {
          await byteDir.delete(recursive: true);
        }
      });
      final PlushDiskCache byteCache = PlushDiskCache(
        rootDir: byteDir,
        maxEntries: 64,
        maxTotalBytes: 4096,
      );
      final Uint8List chunk = Uint8List.fromList(List<int>.filled(1500, 7));
      for (int i = 0; i < 5; i += 1) {
        await byteCache.write('big_$i', chunk);
      }
      final ({int count, int totalBytes}) st2 = await byteCache.stats();
      expect(st2.totalBytes, lessThanOrEqualTo(4096));
    });

    test('PlushFallbackPainter renders Frame-0 vector silhouette for all 9 PlushLook shapes + color + eyes', () {
      for (final String shape in PlushLook.allShapes) {
        final PlushLook look = PlushLook(
          shape: shape,
          color: '#12B5A5',
          eyes: shape == 'hexagon' ? 'smile' : 'sparkle',
        );
        final ui.PictureRecorder rec = ui.PictureRecorder();
        final Canvas canvas = Canvas(rec);
        final PlushFallbackPainter painter = PlushFallbackPainter(
          look: look,
          eyesExpression: look.eyes,
          isBusy: false,
        );
        painter.paint(canvas, const Size(48, 48));
        final ui.Picture pic = rec.endRecording();
        expect(pic, isNotNull);
        pic.dispose();
      }
    });

    testWidgets('PlushAvatar paints Frame-0 silhouette matching PlushLook, swaps atomically & preserves interactive:true poke', (WidgetTester tester) async {
      String? pokedLine;
      final ValueNotifier<String> avatarJson = ValueNotifier<String>(
        const PlushLook(shape: 'hexagon', color: '#F97316', eyes: 'sparkle')
            .toAvatarJson(),
      );
      addTearDown(avatarJson.dispose);

      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: Center(
              child: ValueListenableBuilder<String>(
                valueListenable: avatarJson,
                builder: (BuildContext _, String rawJson, Widget? __) =>
                    PlushAvatar(
                  accentColor: const Color(0xFFF97316),
                  label: 'HexBot',
                  avatarJson: rawJson,
                  size: 48,
                  interactive: true,
                  onPoke: (String line) => pokedLine = line,
                ),
              ),
            ),
          ),
        ),
      );
      // Frame 0: immediate CustomPaint silhouette (no blank gap!).
      final Finder fallback = find.byKey(const Key('plush_avatar_vector_fallback'));
      expect(fallback, findsOneWidget);
      final CustomPaint cp1 = tester.widget<CustomPaint>(fallback);
      final PlushFallbackPainter p1 = cp1.painter! as PlushFallbackPainter;
      expect(p1.look.shape, equals('hexagon'));
      expect(p1.look.color, equals('#F97316'));
      expect(p1.look.eyes, equals('sparkle'));

      // Update avatarJson -> atomic swap to new look without blanking widget tree.
      avatarJson.value =
          const PlushLook(shape: 'hexagon_pointy', color: '#12B5A5', eyes: 'smile')
              .toAvatarJson();
      await tester.pump();
      final CustomPaint cp2 = tester.widget<CustomPaint>(fallback);
      final PlushFallbackPainter p2 = cp2.painter! as PlushFallbackPainter;
      expect(p2.look.shape, equals('hexagon_pointy'));
      expect(p2.look.color, equals('#12B5A5'));
      expect(p2.look.eyes, equals('smile'));

      // Interactive poke still works 100%.
      await tester.tap(find.byKey(const Key('plush_poke_target_HexBot')));
      await tester.pump();
      expect(pokedLine, isNotNull);
      expect(find.byKey(const Key('plush_poke_bubble')), findsOneWidget);
      // Flush poke timer cleanly before teardown.
      await tester.pump(const Duration(seconds: 2));
    });
  });
}

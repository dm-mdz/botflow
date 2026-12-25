import 'dart:convert';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/bot_dynamic_memory_view.dart';
import 'package:botflow_portable/layouts/phone/phone_worker_sheets.dart';
import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/diag/client_diag_ring.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/http_ws_transport.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/primary_session_helpers.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/desktop_modal_frame.dart';

import 'support/test_fixtures.dart';

class _SwitchSpyRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'linkId': linkId,
      'params': Map<String, Object?>.from(params),
    });
    if (linkId == BfRpcIds.botExecDeviceSwitch ||
        method == 'bot.exec_device.switch') {
      return <String, Object?>{
        'ok': true,
        'bind_epoch': 2,
        'message': 'switched',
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

class _FailingSecureStorage extends SecureStorageChannel {
  _FailingSecureStorage({
    this.throwOnPut,
    this.rawGetBytes,
  });

  final Object? throwOnPut;
  final Uint8List? rawGetBytes;

  @override
  Future<void> put(String key, Uint8List bytes) async {
    if (throwOnPut != null) {
      throw throwOnPut!;
    }
  }

  @override
  Future<Uint8List?> get(String key) async {
    final Uint8List? b = rawGetBytes;
    return b == null ? null : Uint8List.fromList(b);
  }
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('Stage-2 A-5: PhoneExecDeviceSheet busy dialog uses BfDesktopModalFrame', () {
    Future<({ProviderContainer container, _SwitchSpyRpc spy})> mountSheet(
      WidgetTester tester,
    ) async {
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      final _SwitchSpyRpc spy = _SwitchSpyRpc();
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(rpcClient: spy),
      );
      addTearDown(container.dispose);

      final BotItem bot = container
          .read(workspaceProvider)
          .botById(101)!
          .copyWith(execDeviceId: 'dev-mac-primary', bindEpoch: 1);

      final Map<String, HarnessCapEntry> caps = <String, HarnessCapEntry>{
        bot.vendorId: const HarnessCapEntry(enabled: true, version: '2.1'),
        'claude': const HarnessCapEntry(enabled: true, version: '2.1'),
        'codex': const HarnessCapEntry(enabled: true, version: '1.0'),
      };

      final ClusterState baseCluster = container.read(clusterProvider);
      container.read(clusterProvider.notifier).state = baseCluster.copyWith(
        nodes: <ClusterNode>[
          ClusterNode(
            deviceId: 'dev-mac-primary',
            displayName: 'Mac 主电脑',
            osLabel: 'macOS 15',
            nodeTier: RoleTier.workstation,
            formFactor: DeviceFormFactor.desktop,
            online: true,
            rttMs: 4,
            isPrimary: true,
            headless: false,
            allowDesktopTakeover: true,
            harnessCaps: caps,
          ),
          ClusterNode(
            deviceId: 'dev-win-gpu',
            displayName: 'Win GPU 节点',
            osLabel: 'Windows 11',
            nodeTier: RoleTier.workstation,
            formFactor: DeviceFormFactor.desktop,
            online: true,
            rttMs: 14,
            isPrimary: false,
            headless: false,
            allowDesktopTakeover: true,
            harnessCaps: caps,
          ),
        ],
      );
      container.read(presenceProvider.notifier).applyPushJson(
        const <String, Object?>{
          'bot_id': 101,
          'state_name': 'streaming',
          'active_conv_id': 101,
          'active_turn_id': 'turn_a5_busy',
          'presence_seq': 999,
        },
      );
      expect(container.read(presenceProvider).isBotBusy(101), isTrue);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: Scaffold(body: PhoneExecDeviceSheet(bot: bot)),
          ),
        ),
      );
      await tester.pumpUiFrames();
      return (container: container, spy: spy);
    }

    testWidgets(
      'renders BfDesktopModalFrame (0 AlertDialog) and preserves Cancel, stopNow, waitIdle outcomes',
      (WidgetTester tester) async {
        final ({ProviderContainer container, _SwitchSpyRpc spy}) env =
            await mountSheet(tester);

        // 1. Open busy dialog and cancel -> no RPC issued.
        await tester.tap(find.byKey(const Key('exec_device_opt_dev-win-gpu')));
        await tester.pumpUiFrames();

        expect(find.byType(AlertDialog), findsNothing);
        expect(find.byType(BfDesktopModalFrame), findsOneWidget);
        expect(find.byKey(const Key('exec_device_busy_dialog')), findsOneWidget);
        expect(find.text('该 Bot 正在运行中'), findsOneWidget);
        expect(
          find.byKey(const Key('exec_switch_stop_now_btn')),
          findsOneWidget,
        );
        expect(
          find.byKey(const Key('exec_switch_wait_idle_btn')),
          findsOneWidget,
        );

        await tester.tap(find.text('取消'));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('exec_device_busy_dialog')), findsNothing);
        expect(env.spy.calls, isEmpty);

        // 2. Reopen and pick stopNow -> forwards mode == stop_now.
        await tester.tap(find.byKey(const Key('exec_device_opt_dev-win-gpu')));
        await tester.pumpUiFrames();
        expect(find.byType(AlertDialog), findsNothing);
        expect(find.byType(BfDesktopModalFrame), findsOneWidget);

        await tester.tap(find.byKey(const Key('exec_switch_stop_now_btn')));
        await tester.pumpUiFrames();
        expect(env.spy.calls.length, equals(1));
        final Map<String, Object?> stopParams =
            env.spy.calls.last['params']! as Map<String, Object?>;
        expect(stopParams['mode'], equals('stop_now'));
        expect(stopParams['target_device_id'], equals('dev-win-gpu'));
      },
    );

    testWidgets(
      'waitIdle button forwards mode == wait_idle via BfDesktopModalFrame',
      (WidgetTester tester) async {
        final ({ProviderContainer container, _SwitchSpyRpc spy}) env =
            await mountSheet(tester);

        await tester.tap(find.byKey(const Key('exec_device_opt_dev-win-gpu')));
        await tester.pumpUiFrames();
        expect(find.byType(AlertDialog), findsNothing);
        expect(find.byType(BfDesktopModalFrame), findsOneWidget);

        await tester.tap(find.byKey(const Key('exec_switch_wait_idle_btn')));
        await tester.pumpUiFrames();
        expect(env.spy.calls.length, equals(1));
        final Map<String, Object?> waitParams =
            env.spy.calls.last['params']! as Map<String, Object?>;
        expect(waitParams['mode'], equals('wait_idle'));
      },
    );
  });

  group('Stage-2 A-6: clientDiagRing sanitization & 10s coalescing', () {
    setUp(() {
      clientDiagRing.reset();
    });

    test(
      'SecureStorageChannel.get records sanitized SEC_STORE_GET_ERR and coalesces within 10s',
      () async {
        final String fakeSecret = <String>['sk', 'fixture999999'].join('-');
        const MethodChannel mockCh = MethodChannel('test.botflow/sec_err_a6');
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(mockCh, (MethodCall call) async {
          throw PlatformException(
            code: 'KEYCHAIN_LOCKED',
            message: 'Bearer $fakeSecret failed for auth_token=xyz',
          );
        });
        addTearDown(() {
          TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
              .setMockMethodCallHandler(mockCh, null);
        });

        final SecureStorageChannel storage =
            SecureStorageChannel(channel: mockCh);
        expect(await storage.get('botflow.secret.cred_key'), isNull);
        expect(await storage.get('botflow.secret.cred_key'), isNull);
        expect(await storage.get('botflow.secret.cred_key'), isNull);

        expect(clientDiagRing.totalSuppressed, greaterThanOrEqualTo(2));
        final String report =
            clientDiagRing.formatTextReport(const ClientDiagMeta());
        expect(report, contains('SEC_STORE_GET_ERR'));
        expect(report, contains('err_name=KEYCHAIN_LOCKED'));
        expect(report, contains('reason=platform_exception'));
        expect(report, isNot(contains(fakeSecret)));
        expect(report, isNot(contains('Bearer')));
        expect(report, isNot(contains('botflow.secret.cred_key')));
      },
    );

    test(
      'PrimarySessionHelpers and ThemeModeNotifier sanitize errors & coalesce retries',
      () async {
        final _FailingSecureStorage badJsonStorage = _FailingSecureStorage(
          rawGetBytes: Uint8List.fromList(utf8.encode('{bad-json-secret=sk-123456789')),
        );
        expect(
          await PrimarySessionHelpers.loadSavedConfig(badJsonStorage),
          isNull,
        );
        expect(
          await PrimarySessionHelpers.loadSavedConfig(badJsonStorage),
          isNull,
        );
        expect(clientDiagRing.totalSuppressed, greaterThanOrEqualTo(1));

        final _FailingSecureStorage failPutStorage = _FailingSecureStorage(
          throwOnPut: PlatformException(
            code: 'KEYSTORE_BUSY',
            message: 'password=topsecret_raw_leak',
          ),
        );
        final bool savedCfg = await PrimarySessionHelpers.saveConfig(
          failPutStorage,
          const PrimaryConnectionConfig(
            host: '127.0.0.1',
            port: 19000,
            authToken: 'tok-raw-never-log',
          ),
        );
        expect(savedCfg, isFalse);

        final ThemeModeNotifier themeNotifier = ThemeModeNotifier(
          storage: failPutStorage,
          autoLoad: false,
        );
        addTearDown(themeNotifier.dispose);
        expect(await themeNotifier.setThemeMode(ThemeMode.dark), isFalse);

        expect(clientDiagRing.totalSuppressed, greaterThanOrEqualTo(3));
        final String report =
            clientDiagRing.formatTextReport(const ClientDiagMeta());
        expect(report, contains('CFG_DECODE_ERR'));
        expect(report, contains('CFG_SAVE_ERR'));
        expect(report, contains('THEME_SAVE_ERR'));
        expect(report, isNot(contains('topsecret_raw_leak')));
        expect(report, isNot(contains('tok-raw-never-log')));
        expect(report, isNot(contains('sk-123456789')));
      },
    );
  });

  group('Stage-2 C-8: BotDynamicMemoryView live steps use BfLinearIcon (0 U+2713)', () {
    testWidgets(
      'renders BfLinearIcon check/clock for tool steps without Unicode checkmark',
      (WidgetTester tester) async {
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        final BotItem bot = container.read(workspaceProvider).botById(101)!;
        container.read(chatProvider.notifier).applyTurnStreamPush(
          const <String, Object?>{
            'conv_id': 101,
            'turn_id': 901,
            'kind': 'tool_step',
            'tool_id': 't1',
            'name': 'read_file',
            'detail': 'main.dart',
            'status': 'done',
          },
        );
        container.read(chatProvider.notifier).applyTurnStreamPush(
          const <String, Object?>{
            'conv_id': 101,
            'turn_id': 901,
            'kind': 'tool_step',
            'tool_id': 't2',
            'name': 'flutter_test',
            'detail': 'running',
            'status': 'running',
          },
        );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(body: BotDynamicMemoryView(bot: bot)),
            ),
          ),
        );
        await tester.pumpUiFrames();

        final Finder card = find.byKey(const Key('bot_live_steps_card'));
        expect(card, findsOneWidget);
        expect(find.textContaining('✓'), findsNothing);
        expect(find.textContaining('read_file · main.dart'), findsOneWidget);
        expect(find.textContaining('flutter_test · running'), findsOneWidget);

        final List<BfLinearIcon> icons = tester
            .widgetList<BfLinearIcon>(
              find.descendant(of: card, matching: find.byType(BfLinearIcon)),
            )
            .toList();
        expect(icons.map((BfLinearIcon i) => i.kind), contains(BfIconKind.check));
        expect(icons.map((BfLinearIcon i) => i.kind), contains(BfIconKind.clock));
      },
    );
  });
}

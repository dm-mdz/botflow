// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_master_stage.dart';
import 'package:botflow_portable/layouts/tools_mcp_skills_view.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/asr_settings_card.dart';
import 'package:botflow_portable/shared/widgets/blackhole_portal_widget.dart';
import 'package:botflow_portable/shared/widgets/bot_devices_dual_section.dart';
import 'package:botflow_portable/shared/widgets/chat_popovers_and_sheets.dart';
import 'package:botflow_portable/shared/widgets/home_compact_card.dart';
import 'package:botflow_portable/shared/widgets/model_visibility_sheet.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';
import 'support/test_fixtures.dart';

class _C3SpyRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  final List<Map<String, Object?>> sensitiveCalls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    bool sensitive = false,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'params': params,
      'linkId': linkId,
      'sensitive': sensitive,
    });
    if (method == 'catalog.hidden_models.set') {
      return <String, Object?>{'ok': true, 'hidden_model_keys': params['keys']};
    }
    if (method == 'voice.asr.config.get') {
      return <String, Object?>{
        'ok': true,
        'enabled': true,
        'mode': 'local',
        'endpoint_url': 'http://127.0.0.1:8765/v1/audio/transcriptions',
        'model': 'sensevoice-v2',
        'language': 'zh',
        'format_bullets': false,
        'has_api_key': false,
      };
    }
    if (method == 'voice.asr.test') {
      return <String, Object?>{
        'ok': true,
        'latency_ms': 42,
        'message': 'SenseVoice OK',
      };
    }
    if (method == 'bot.exec_device.switch') {
      return <String, Object?>{'ok': true, 'bind_epoch': 9};
    }
    if (method == 'acct.asset.list') {
      return <String, Object?>{
        'ok': true,
        'items': <Map<String, Object?>>[
          <String, Object?>{
            'id': 1,
            'kind': 'mcp',
            'name': 'local-git',
            'enabled': true,
            'config_json': '{"command":"npx mcp-git","transport":"stdio"}',
          },
          <String, Object?>{
            'id': 2,
            'kind': 'skill',
            'name': 'code-review',
            'enabled': true,
            'config_json': '{"summary":"严格审查","projId":"1","scope":"bot:101"}',
          },
        ],
      };
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async {
    sensitiveCalls.add(<String, Object?>{
      'linkId': linkId,
      'method': method,
      'params': Map<String, Object?>.from(params),
    });
    return <String, Object?>{
      'ok': true,
      'has_api_key': params.containsKey('api_key'),
    };
  }
}

void main() {
  group('Wave C3 Portable Home / Devices / Settings / Tools / Status', () {
    testWidgets(
      'BF-480 + BF-481 + BF-483: Model selector stays open on selection, filters hidden models via 7938, and expands icon-free work device accordion',
      (WidgetTester tester) async {
        final _C3SpyRpc rpc = _C3SpyRpc();
        final BotItem bot = buildInitialWorkspaceState().botById(101)!;
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        // Hide a non-selected Claude model via C1 modelVisibilityProvider (`7938`).
        await container
            .read(modelVisibilityProvider.notifier)
            .setModelVisible('claude', 'claude-haiku-4-5', false);
        expect(
          rpc.calls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.catalogHiddenModelsSet,
          ),
          isTrue,
        );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: Builder(
                  builder: (BuildContext ctx) => ElevatedButton(
                    key: const Key('open_model_sheet_btn'),
                    onPressed: () =>
                        ComposerModelPopover.show(ctx, bot: bot),
                    child: const Text('Open'),
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.tap(find.byKey(const Key('open_model_sheet_btn')));
        await tester.pumpUiFrames();

        // Hidden non-selected model is filtered out; current selected model remains visible.
        expect(find.byKey(const Key('model_opt_claude-haiku-4-5')), findsNothing);
        expect(find.byKey(const Key('model_opt_claude-opus-4-6')), findsOneWidget);

        // BF-480 / BF-634: Tapping model & reasoning tier commits live WITHOUT closing the popover!
        await tester.tap(find.byKey(const Key('model_opt_claude-opus-4-6')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('composer_model_popover')), findsOneWidget);

        await tester.tap(find.byKey(const Key('reasoning_opt_high')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('composer_model_popover')), findsOneWidget);

        // BF-481: Collapsible icon-free「工作设备」accordion below思考强度.
        expect(find.byKey(const Key('model_exec_device_accordion')), findsOneWidget);
        expect(find.byKey(const Key('model_exec_device_list')), findsNothing);
        await tester.ensureVisible(find.byKey(const Key('model_exec_device_toggle')));
        await tester.tap(find.byKey(const Key('model_exec_device_toggle')));
        await tester.pumpUiFrames();
        expect(find.byKey(const Key('model_exec_device_list')), findsOneWidget);
        expect(
          find.byKey(const Key('model_exec_device_opt_dev-win-50')),
          findsOneWidget,
        );
        // Phone/tablet controllers are strictly excluded.
        expect(find.textContaining('iPhone'), findsNothing);
      },
    );

    testWidgets(
      'BF-482: DeviceSquareCard routes GUI -> remote and headless -> terminal, and hides audit strip',
      (WidgetTester tester) async {
        final _C3SpyRpc rpc = _C3SpyRpc();
        final List<(String, DeviceConnectMode)> connected =
            <(String, DeviceConnectMode)>[];
        const ClusterState customCluster = ClusterState(
          clusterEpoch: 2,
          primaryDeviceId: 'dev-mac-m4',
          nodes: <ClusterNode>[
            ClusterNode(
              deviceId: 'dev-mac-m4',
              displayName: 'MacBook-GUI',
              osLabel: 'macOS',
              nodeTier: 20,
              formFactor: DeviceFormFactor.desktop,
              online: true,
              rttMs: 4,
              isPrimary: true,
              headless: false,
            ),
            ClusterNode(
              deviceId: 'dev-linux-headless',
              displayName: 'Ubuntu-Server',
              osLabel: 'Linux',
              nodeTier: 20,
              formFactor: DeviceFormFactor.desktop,
              online: true,
              rttMs: 12,
              headless: true,
            ),
          ],
          managedByBot: const <int, Set<String>>{
            101: <String>{'dev-mac-m4', 'dev-linux-headless'},
          },
          auditEntries: const <CrossDeviceAuditEntry>[],
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              clusterProvider.overrideWith(
                (Ref ref) => ClusterNotifier(customCluster, rpc: rpc),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: BotDevicesDualSection(
                  botId: 101,
                  onConnectDevice: (ClusterNode node, DeviceConnectMode mode) {
                    connected.add((node.deviceId, mode));
                  },
                ),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        expect(find.byKey(const Key('device_square_grid')), findsOneWidget);
        expect(find.byKey(const Key('devices_audit_strip')), findsNothing);

        await tester.tap(find.byKey(const Key('device_connect_btn_dev-mac-m4')));
        await tester.tap(
          find.byKey(const Key('device_connect_btn_dev-linux-headless')),
        );
        await tester.pumpUiFrames();

        expect(
          connected,
          equals(<(String, DeviceConnectMode)>[
            ('dev-mac-m4', DeviceConnectMode.remote),
            ('dev-linux-headless', DeviceConnectMode.terminal),
          ]),
        );
      },
    );

    testWidgets(
      'BF-500 + BF-483: AsrSettingsCard wires 5720/5721(SENSITIVE)/5722 and ModelVisibilitySheet renders cleanly',
      (WidgetTester tester) async {
        final _C3SpyRpc rpc = _C3SpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: ListView(
                  children: const <Widget>[
                    AsrSettingsCard(),
                    SizedBox(height: 12),
                    SizedBox(height: 400, child: ModelVisibilitySheet()),
                  ],
                ),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        expect(find.byKey(const Key('settings_asr_card')), findsOneWidget);
        expect(
          rpc.calls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.voiceAsrConfigGet,
          ),
          isTrue,
        );

        await tester.tap(find.byKey(const Key('settings_asr_test_btn')));
        await tester.pumpUiFrames();
        expect(find.textContaining('连通 · 42ms'), findsOneWidget);

        await tester.tap(find.byKey(const Key('settings_asr_mode_cloud')));
        await tester.pumpUiFrames();
        await tester.enterText(
          find.byKey(const Key('settings_asr_api_key')),
          'sk-secret-test-key',
        );
        await tester.tap(find.byKey(const Key('settings_asr_save_btn')));
        await tester.pumpUiFrames();

        expect(
          rpc.sensitiveCalls.any(
            (Map<String, Object?> c) =>
                c['linkId'] == BfRpcIds.voiceAsrConfigSet &&
                (c['params']! as Map<String, Object?>)['api_key'] ==
                    'sk-secret-test-key',
          ),
          isTrue,
        );
        final TextField keyField = tester.widget<TextField>(
          find.byKey(const Key('settings_asr_api_key')),
        );
        expect(keyField.controller?.text, isEmpty);
        expect(find.byType(ModelVisibilitySheet), findsOneWidget);
      },
    );

    testWidgets(
      'BF-488 + BF-489 + BF-619: BlackholePortal horizontal clip & PhoneMasterStage [精简模式 | 详细模式] with HomeCompactCard',
      (WidgetTester tester) async {
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: Column(
                  children: <Widget>[
                    BlackholePortalWidget(onTap: () {}),
                    Expanded(
                      child: PhoneMasterStage(
                        onOpenBotChat: (_) {},
                        onOpenGroupChat: (_) {},
                        onOpenBotSpace: (_) {},
                        onSwitchTab: (_) {},
                      ),
                    ),
                  ],
                ),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        expect(find.byType(BlackholePortalWidget), findsOneWidget);
        expect(find.byKey(const Key('blackhole_portal_hclip')), findsOneWidget);
        expect(find.byKey(const Key('phone_home_mode_toggle')), findsNothing);
        expect(find.byKey(const Key('phone_home_compact_list')), findsOneWidget);
        expect(find.byType(HomeCompactCard), findsWidgets);
      },
    );

    testWidgets(
      'BF-495: ToolsMcpSkillsView supports global MCP (+ 添加 MCP) without per-Bot assignment and scoped Skills (+ 添加技能)',
      (WidgetTester tester) async {
        final _C3SpyRpc rpc = _C3SpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: const MaterialApp(
              home: Scaffold(body: ToolsMcpSkillsView()),
            ),
          ),
        );
        await tester.pumpUiFrames();

        expect(find.text('+ 添加 MCP'), findsOneWidget);
        expect(find.textContaining('按 Bot 分配'), findsNothing);
        expect(find.text('local-git'), findsOneWidget);

        // Toggle global MCP -> calls acct.asset.upsert (4872), never acct.asset.assign (4873).
        await tester.tap(find.byKey(const Key('tools_asset_toggle_1')));
        await tester.pumpUiFrames();
        expect(
          rpc.calls.any(
            (Map<String, Object?> c) => c['linkId'] == BfRpcIds.acctAssetUpsert,
          ),
          isTrue,
        );
        expect(
          rpc.calls.any(
            (Map<String, Object?> c) => c['linkId'] == BfRpcIds.acctAssetAssign,
          ),
          isFalse,
        );

        // Switch to 技能 tab -> + 添加技能 & project/Bot scope filter pills.
        await tester.tap(find.byKey(const Key('tools_tab_skills')));
        await tester.pumpUiFrames();
        expect(find.text('+ 添加技能'), findsOneWidget);
        expect(find.byKey(const Key('skills_scope_filter_bar')), findsOneWidget);
        expect(find.text('code-review'), findsOneWidget);
      },
    );

    testWidgets(
      'BF-496 / BF-682: PlushAvatar syncs status dot & corner micro-props (busy laptop / thinking ... / waiting ! / error !; paused & offline neutral dot with 0 zZ) via botStatusDisplayProvider',
      (WidgetTester tester) async {
        final BotItem bot = buildInitialWorkspaceState().botById(101)!;
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: Center(
                  child: PlushAvatar(
                    accentColor: Color(bot.accentColorValue),
                    label: bot.name,
                    bot: bot,
                    size: 40,
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpUiFrames();

        final Map<BotPresenceStatus, String> expectedProps =
            <BotPresenceStatus, String>{
          BotPresenceStatus.streaming: 'plush_prop_laptop',
          BotPresenceStatus.starting: 'plush_prop_think',
          BotPresenceStatus.waitingApproval: 'plush_prop_wait',
          BotPresenceStatus.error: 'plush_prop_error',
        };
        int seq = 100;
        for (final MapEntry<BotPresenceStatus, String> entry
            in expectedProps.entries) {
          container.read(presenceProvider.notifier).applyPush(
                BotPresenceEntry(
                  botId: 101,
                  status: entry.key,
                  presenceSeq: ++seq,
                  execDeviceId: 'dev-mac-m4',
                ),
              );
          await tester.pumpUiFrames();
          expect(find.byKey(Key(entry.value)), findsOneWidget);
        }

        // BF-682 P0 regression: paused & offline render neutral status dots only
        // with strictly ZERO zZ micro-prop pill or 'zZ' text.
        for (final MapEntry<BotPresenceStatus, String> entry
            in const <MapEntry<BotPresenceStatus, String>>[
          MapEntry<BotPresenceStatus, String>(
            BotPresenceStatus.paused,
            'plush_status_dot_paused',
          ),
          MapEntry<BotPresenceStatus, String>(
            BotPresenceStatus.offline,
            'plush_status_dot_offline',
          ),
        ]) {
          container.read(presenceProvider.notifier).applyPush(
                BotPresenceEntry(
                  botId: 101,
                  status: entry.key,
                  presenceSeq: ++seq,
                  execDeviceId: 'dev-mac-m4',
                ),
              );
          await tester.pumpUiFrames();
          expect(find.byKey(Key(entry.value)), findsOneWidget);
          expect(find.byKey(const Key('plush_prop_zzz')), findsNothing);
          expect(find.text('zZ'), findsNothing);
        }
      },
    );
  });
}

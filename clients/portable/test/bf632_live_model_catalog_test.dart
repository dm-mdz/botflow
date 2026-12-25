import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/vendors.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_theme_tokens.dart';
import 'package:botflow_portable/shared/widgets/chat_composer_bar.dart';
import 'package:botflow_portable/shared/widgets/chat_popovers_and_sheets.dart';
import 'package:botflow_portable/shared/widgets/model_visibility_sheet.dart';
import 'package:botflow_portable/shared/widgets/plush_editor_sheet.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

Map<String, Object?> _buildLiveCatalogPayload({
  List<String> hiddenKeys = const <String>[],
}) {
  return <String, Object?>{
    'ok': true,
    'vendors': <Object?>[
      <String, Object?>{
        'id': 'agy',
        'label': 'Antigravity (AGY)',
        'default_model': 'gemini-4-neon-high',
        'models_live': true,
        'cap_extra_dirs': true,
        'cap_audio': false,
        'cap_resume': true,
        'current_thought_level': 'high',
        'thought_levels': <String>['low', 'medium', 'high', 'xhigh'],
      },
      <String, Object?>{
        'id': 'claude',
        'label': 'Claude Code',
        'default_model': 'claude-opus-4-6',
        'models_live': true,
        'cap_extra_dirs': true,
        'cap_audio': false,
        'cap_resume': true,
        'current_thought_level': 'high',
        'thought_levels': <String>['low', 'medium', 'high', 'max'],
      },
      <String, Object?>{
        'id': 'codex',
        'label': 'OpenAI Codex',
        'default_model': 'gpt-5.4-codex',
        'models_live': true,
        'cap_extra_dirs': true,
        'cap_audio': false,
        'cap_resume': true,
        'current_thought_level': 'high',
        'thought_levels': <String>['low', 'medium', 'high', 'xhigh'],
      },
      <String, Object?>{
        'id': 'gemini',
        'label': 'Gemini CLI',
        'default_model': '',
        'models_live': false,
        'thought_levels': <String>[],
      },
    ],
    'models': <Object?>[
      <String, Object?>{
        'vendor': 'agy',
        'id': 'gemini-4-neon-low',
        'display_name': 'Gemini Neon (Low)',
        'context_window': 1048576,
      },
      <String, Object?>{
        'vendor': 'agy',
        'id': 'gemini-4-neon-medium',
        'display_name': 'Gemini Neon (Medium)',
        'context_window': 1048576,
      },
      <String, Object?>{
        'vendor': 'agy',
        'id': 'gemini-4-neon-high',
        'display_name': 'Gemini Neon (High)',
        'context_window': 1048576,
      },
      <String, Object?>{
        'vendor': 'agy',
        'id': 'gemini-4-neon-xhigh',
        'display_name': 'Gemini Neon (XHigh)',
        'context_window': 1048576,
      },
      <String, Object?>{
        'vendor': 'agy',
        'id': 'gemini-4-carbon-medium',
        'display_name': 'Gemini Carbon (Medium)',
        'context_window': 1048576,
      },
      <String, Object?>{
        'vendor': 'agy',
        'id': 'gemini-4-carbon-high',
        'display_name': 'Gemini Carbon (High)',
        'context_window': 1048576,
      },
      <String, Object?>{
        'vendor': 'claude',
        'id': 'claude-opus-4-6',
        'display_name': 'Claude Opus 4.6',
        'context_window': 200000,
      },
      <String, Object?>{
        'vendor': 'claude',
        'id': 'claude-sonnet-4-6',
        'display_name': 'Claude Sonnet 4.6',
        'context_window': 200000,
      },
      <String, Object?>{
        'vendor': 'codex',
        'id': 'gpt-5.4-codex',
        'display_name': 'GPT-5.4 Codex',
        'context_window': 400000,
      },
    ],
    'hidden_model_keys': hiddenKeys,
  };
}

class _Bf632SpyRpc implements PortableRpcClient {
  _Bf632SpyRpc({Map<String, Object?>? catalogResp})
      : catalogResponse = catalogResp ?? _buildLiveCatalogPayload();

  Map<String, Object?> catalogResponse;
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'params': Map<String, Object?>.from(params),
      'linkId': linkId,
    });
    if (method == 'catalog.list' || linkId == BfRpcIds.catalogList) {
      return catalogResponse;
    }
    if (method == 'catalog.hidden_models.set' ||
        linkId == BfRpcIds.catalogHiddenModelsSet) {
      return <String, Object?>{
        'ok': true,
        'hidden_model_keys': params['keys'],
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

void main() {
  group('BF-632: Live catalog.list(7937) hydration & Desktop 1:1 tier aggregation',
      () {
    test(
      'catalog.list replaces stale Gemini 2.5 Pro/Flash with live models and TOPIC_ACCT triggers refresh',
      () async {
        final _Bf632SpyRpc rpc = _Bf632SpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        // Before first catalog.list -> graceful offline fallback to bfVendors.
        final VendorSpec offlineAgy = container
            .read(liveCatalogVendorsProvider)
            .firstWhere((VendorSpec v) => v.id == 'agy');
        expect(
          offlineAgy.models.map((VendorModelSpec m) => m.id),
          contains('gemini-2.5-pro'),
        );

        // Hydrate live catalog.list response.
        container
            .read(catalogModelsProvider.notifier)
            .applyCatalogListResponse(_buildLiveCatalogPayload());

        final List<VendorSpec> liveVendors =
            container.read(liveCatalogVendorsProvider);
        final VendorSpec liveAgy =
            liveVendors.firstWhere((VendorSpec v) => v.id == 'agy');
        final List<String> agyIds =
            liveAgy.models.map((VendorModelSpec m) => m.id).toList();
        expect(agyIds, containsAll(<String>[
          'gemini-4-neon-low',
          'gemini-4-neon-medium',
          'gemini-4-neon-high',
          'gemini-4-neon-xhigh',
          'gemini-4-carbon-medium',
          'gemini-4-carbon-high',
        ]));
        expect(agyIds, isNot(contains('gemini-2.5-pro')));
        expect(agyIds, isNot(contains('gemini-2.5-flash')));

        // Unprobed vendor with models_live=false stays empty once live catalog is active.
        final VendorSpec unprobedGemini =
            liveVendors.firstWhere((VendorSpec v) => v.id == 'gemini');
        expect(unprobedGemini.models, isEmpty);

        // Live TOPIC_ACCT catalog_models_updated triggers 7937 catalog.list refresh.
        rpc.catalogResponse = _buildLiveCatalogPayload();
        (rpc.catalogResponse['models']! as List<Object?>).add(
          <String, Object?>{
            'vendor': 'agy',
            'id': 'gemini-4-helium-high',
            'display_name': 'Gemini Helium (High)',
            'context_window': 1048576,
          },
        );
        container.read(catalogModelsProvider.notifier).applyAcctPush(
          <String, Object?>{'event': 'catalog_models_updated', 'vendor': 'agy'},
        );
        await Future<void>.delayed(Duration.zero);

        expect(
          rpc.calls.any(
            (Map<String, Object?> c) => c['method'] == 'catalog.list',
          ),
          isTrue,
        );
        final VendorSpec refreshedAgy = container
            .read(liveCatalogVendorsProvider)
            .firstWhere((VendorSpec v) => v.id == 'agy');
        expect(
          refreshedAgy.models.map((VendorModelSpec m) => m.id),
          contains('gemini-4-helium-high'),
        );
      },
    );

    test(
      'aggregateBaseModels, resolveModelIdForTier & formatComposerModelPill match Desktop 1:1',
      () {
        final CatalogModelsNotifier notifier =
            CatalogModelsNotifier(const CatalogModelsState.empty());
        notifier.applyCatalogListResponse(_buildLiveCatalogPayload());
        final List<VendorSpec> liveVendors = notifier.state.resolveVendors();
        final VendorSpec liveAgy =
            liveVendors.firstWhere((VendorSpec v) => v.id == 'agy');

        final List<AggregatedBaseModel> agyBases =
            aggregateVendorBaseModels(liveAgy);
        expect(agyBases.length, equals(2));
        expect(agyBases[0].baseId, equals('gemini-4-neon'));
        expect(agyBases[0].label, equals('Gemini Neon'));
        expect(
          agyBases[0].tiers,
          equals(<String>['low', 'medium', 'high', 'xhigh']),
        );
        expect(agyBases[0].isSiblingMapped, isTrue);
        expect(agyBases[1].baseId, equals('gemini-4-carbon'));
        expect(agyBases[1].label, equals('Gemini Carbon'));
        expect(agyBases[1].tiers, equals(<String>['medium', 'high']));

        final AggregatedBaseModel? found =
            findBaseModelForId(agyBases, 'gemini-4-neon-high');
        expect(found?.baseId, equals('gemini-4-neon'));

        final ({String modelId, String tier}) switched =
            resolveModelIdForTier(found, 'medium', 'gemini-4-neon-high');
        expect(switched.modelId, equals('gemini-4-neon-medium'));
        expect(switched.tier, equals('medium'));

        // Live pill formatting -> friendly label + Chinese tier, never raw slug.
        expect(
          formatComposerModelPill(
            'agy',
            'gemini-4-neon-high',
            'high',
            catalogVendors: liveVendors,
          ),
          equals('Gemini Neon · 高'),
        );
        expect(
          formatComposerModelPill(
            'agy',
            'gemini-4-neon-xhigh',
            'xhigh',
            catalogVendors: liveVendors,
          ),
          equals('Gemini Neon · 超高'),
        );
        expect(
          formatComposerModelPill(
            'claude',
            'claude-opus-4-6',
            'high',
            catalogVendors: liveVendors,
          ),
          equals('Claude Opus 4.6 · 高'),
        );
        expect(
          formatComposerModelPill(
            'codex',
            'gpt-5.4-codex',
            'high',
            catalogVendors: liveVendors,
            serviceTier: 'fast',
          ),
          equals('GPT-5.4 Codex · 高 · Fast'),
        );
        // Offline fallback (no live catalog yet) still prettifies raw slug cleanly.
        expect(
          formatComposerModelPill('agy', 'gemini-4-neon-high', 'high'),
          equals('Gemini 4 Neon · 高'),
        );
        // Normalization preserves concrete live sibling model ID without stripping -high.
        final NormalizedModelTierSelection norm =
            ModelTierSelectionHelper.normalize(
          vendorId: 'agy',
          modelId: 'gemini-4-neon-high',
          reasoningTier: 'medium',
          serviceTier: 'default',
          permMode: 'default',
          catalogVendors: liveVendors,
        );
        expect(norm.modelId, equals('gemini-4-neon-high'));
        expect(norm.reasoningTier, equals('high'));
      },
    );

    testWidgets(
      'ChatComposerBar (Phone & Tablet) renders Gemini Neon · 高 instead of raw truncated slug',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _Bf632SpyRpc rpc = _Bf632SpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        container
            .read(catalogModelsProvider.notifier)
            .applyCatalogListResponse(_buildLiveCatalogPayload());

        const BotItem agyBot = BotItem(
          id: 201,
          projId: 1,
          groupId: 1,
          name: '主控',
          roleTitle: '架构师',
          vendorId: 'agy',
          modelId: 'gemini-4-neon-high',
          reasoningTier: 'high',
          permMode: 'default',
          execDeviceId: 'dev-mac-m4',
          bindEpoch: 1,
          dmConvId: 201,
        );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(
                body: Align(
                  alignment: Alignment.bottomCenter,
                  child: ChatComposerBar(
                    bot: agyBot,
                    convId: 201,
                    v21MobileStyle: true,
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        expect(
          find.descendant(
            of: find.byKey(const Key('composer_model_perm_btn')),
            matching: find.text('Gemini Neon · 高'),
          ),
          findsOneWidget,
        );
        expect(find.textContaining('gemini-4-neon'), findsNothing);
      },
    );

    testWidgets(
      'ComposerModelPopover shows live aggregated models, switches sibling tier & base model via chat.bot.update, and respects hidden_model_keys',
      (WidgetTester tester) async {
        final _Bf632SpyRpc rpc = _Bf632SpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        final Map<String, Object?> liveResp = _buildLiveCatalogPayload();
        container
            .read(catalogModelsProvider.notifier)
            .applyCatalogListResponse(liveResp);
        container
            .read(modelVisibilityProvider.notifier)
            .applyCatalogListResponse(liveResp);

        // Put bot 101 onto live AGY gemini-4-neon-high.
        container.read(workspaceProvider.notifier).applyBotUpdatedPush(
          <String, Object?>{
            'event': 'bot_updated',
            'bot_id': 101,
            'vendor': 'agy',
            'model': 'gemini-4-neon-high',
            'effort': 'high',
            'perm_mode': 'default',
          },
        );
        final BotItem bot = container.read(workspaceProvider).botById(101)!;
        expect(bot.modelId, equals('gemini-4-neon-high'));
        expect(bot.reasoningTier, equals('high'));

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(body: ComposerModelPopover(bot: bot)),
            ),
          ),
        );
        await tester.pumpAndSettle();

        // Live aggregated base models rendered; zero stale Gemini 2.5 Pro/Flash.
        expect(find.byKey(const Key('model_opt_gemini-4-neon')), findsOneWidget);
        expect(
          find.byKey(const Key('model_opt_gemini-4-carbon')),
          findsOneWidget,
        );
        expect(find.text('Gemini Neon'), findsOneWidget);
        expect(find.text('Gemini Carbon'), findsOneWidget);
        expect(find.text('Gemini 2.5 Pro'), findsNothing);
        expect(find.text('Gemini 2.5 Flash'), findsNothing);

        // Tap thinking tier 中 -> switches concrete sibling model to gemini-4-neon-medium!
        await tester.tap(find.byKey(const Key('reasoning_opt_medium')));
        await tester.pumpAndSettle();

        final Map<String, Object?> tierCall = rpc.calls.lastWhere(
          (Map<String, Object?> c) => c['method'] == 'chat.bot.update',
        );
        final Map<String, Object?> tierParams =
            tierCall['params']! as Map<String, Object?>;
        expect(tierParams['vendor'], equals('agy'));
        expect(tierParams['model'], equals('gemini-4-neon-medium'));
        expect(tierParams['model_id'], equals('gemini-4-neon-medium'));
        expect(tierParams['effort'], equals('medium'));
        expect(tierParams['reasoning_tier'], equals('medium'));

        // Tap Gemini Carbon -> keeps medium tier and resolves gemini-4-carbon-medium!
        await tester.tap(find.byKey(const Key('model_opt_gemini-4-carbon')));
        await tester.pumpAndSettle();

        final Map<String, Object?> baseCall = rpc.calls.lastWhere(
          (Map<String, Object?> c) => c['method'] == 'chat.bot.update',
        );
        final Map<String, Object?> baseParams =
            baseCall['params']! as Map<String, Object?>;
        expect(baseParams['model'], equals('gemini-4-carbon-medium'));
        expect(baseParams['effort'], equals('medium'));

        // Hidden model keys hide non-selected base model while keeping selected base visible.
        container.read(modelVisibilityProvider.notifier).applyAcctPush(
          <String, Object?>{
            'hidden_model_keys': <String>[
              'agy:gemini-4-neon',
              'agy:gemini-4-carbon',
            ],
          },
        );
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('model_opt_gemini-4-neon')), findsNothing);
        expect(
          find.byKey(const Key('model_opt_gemini-4-carbon')),
          findsOneWidget,
        );
        expect(find.text('Gemini Carbon'), findsOneWidget);
        expect(find.byKey(const Key('composer_model_hidden_badge')), findsOneWidget);
        expect(find.text('已隐藏'), findsOneWidget);
      },
    );

    testWidgets(
      'ModelVisibilitySheet & PlushEditorSheet consume live catalog models instead of stale bfVendors',
      (WidgetTester tester) async {
        final _Bf632SpyRpc rpc = _Bf632SpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        final Map<String, Object?> liveResp = _buildLiveCatalogPayload();
        container
            .read(catalogModelsProvider.notifier)
            .applyCatalogListResponse(liveResp);
        container
            .read(modelVisibilityProvider.notifier)
            .applyCatalogListResponse(liveResp);

        // 1. ModelVisibilitySheet lists aggregated live base models and toggles vendor:baseId.
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(body: ModelVisibilitySheet()),
            ),
          ),
        );
        await tester.pumpAndSettle();

        expect(find.text('Gemini Neon'), findsOneWidget);
        expect(find.text('Gemini Carbon'), findsOneWidget);
        expect(find.text('Gemini 2.5 Pro'), findsNothing);
        expect(find.text('Gemini 2.5 Flash'), findsNothing);

        final Finder carbonToggle =
            find.byKey(const Key('model_vis_toggle_agy_gemini-4-carbon'));
        expect(carbonToggle, findsOneWidget);
        await tester.tap(carbonToggle);
        await tester.pumpAndSettle();

        final Map<String, Object?> hideCall = rpc.calls.lastWhere(
          (Map<String, Object?> c) =>
              c['method'] == 'catalog.hidden_models.set',
        );
        expect(
          (hideCall['params']! as Map<String, Object?>)['keys'],
          equals(<String>['agy:gemini-4-carbon']),
        );

        // 2. PlushEditorSheet lists live AGY models (no stale Gemini 2.5 Pro/Flash).
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const PlushEditorSheet(),
            ),
          ),
        );
        await tester.pumpAndSettle();

        final Finder neonChip =
            find.byKey(const Key('model_opt_gemini-4-neon'));
        await tester.scrollUntilVisible(
          neonChip,
          200,
          scrollable: find.byType(Scrollable).first,
        );
        await tester.pumpAndSettle();
        expect(neonChip, findsOneWidget);
        expect(find.text('Gemini 2.5 Pro'), findsNothing);
      },
    );
  });
}

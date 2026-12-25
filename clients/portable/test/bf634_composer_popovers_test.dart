import 'dart:async';
import 'dart:typed_data';

import 'package:botflow_portable/layouts/phone/phone_muse_space.dart';
import 'package:botflow_portable/shared/proto/gen/vendors.gen.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/chat_composer_bar.dart';
import 'package:botflow_portable/shared/widgets/group_chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/model_visibility_sheet.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

class _Bf634SpyRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  Completer<Map<String, Object?>>? pendingCatalogCompleter;
  int catalogCallCount = 0;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    Duration timeout = const Duration(seconds: 10),
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'params': Map<String, Object?>.from(params),
      'linkId': linkId,
    });
    if (method == 'catalog.list') {
      catalogCallCount += 1;
      final Completer<Map<String, Object?>>? c = pendingCatalogCompleter;
      if (c != null) {
        pendingCatalogCompleter = null;
        return c.future;
      }
      return _buildLiveMultiVendorCatalog();
    }
    if (method == 'chat.slash.list') {
      return <String, Object?>{
        'ok': true,
        'commands': <Map<String, Object?>>[
          <String, Object?>{
            'name': '/compact',
            'description': '压缩上下文',
            'layer': 'core',
          },
        ],
      };
    }
    if (method == 'tool.attachment.save') {
      return <String, Object?>{
        'ok': true,
        'attachment_id': 'att-634',
        'name': params['name'] ?? 'photo.png',
        'mime_type': params['mime_type'] ?? 'image/png',
        'size_bytes': 4,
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

Map<String, Object?> _buildLiveMultiVendorCatalog() => <String, Object?>{
      'ok': true,
      'vendors': <Map<String, Object?>>[
        <String, Object?>{
          'id': 'agy',
          'label': 'Antigravity (AGY)',
          'models_live': true,
          'default_model': 'gemini-4-neon-high',
          'thought_levels': <String>['low', 'medium', 'high', 'xhigh'],
          'current_thought_level': 'high',
        },
        <String, Object?>{
          'id': 'codex',
          'label': 'OpenAI Codex',
          'models_live': true,
          'default_model': 'gpt-5-codex',
          'thought_levels': <String>['low', 'medium', 'high', 'xhigh'],
          'current_thought_level': 'medium',
        },
        <String, Object?>{
          'id': 'gemini',
          'label': 'Gemini CLI',
          'models_live': false,
          'default_model': '',
        },
      ],
      'models': <Map<String, Object?>>[
        <String, Object?>{
          'vendor': 'agy',
          'id': 'gemini-4-neon-low',
          'display_name': 'Gemini Neon (Low)',
        },
        <String, Object?>{
          'vendor': 'agy',
          'id': 'gemini-4-neon-medium',
          'display_name': 'Gemini Neon (Medium)',
        },
        <String, Object?>{
          'vendor': 'agy',
          'id': 'gemini-4-neon-high',
          'display_name': 'Gemini Neon (High)',
        },
        <String, Object?>{
          'vendor': 'agy',
          'id': 'gemini-4-neon-xhigh',
          'display_name': 'Gemini Neon (XHigh)',
        },
        <String, Object?>{
          'vendor': 'agy',
          'id': 'gemini-4-carbon-medium',
          'display_name': 'Gemini Carbon (Medium)',
        },
        <String, Object?>{
          'vendor': 'agy',
          'id': 'gemini-4-carbon-high',
          'display_name': 'Gemini Carbon (High)',
        },
        <String, Object?>{
          'vendor': 'codex',
          'id': 'gpt-5-codex',
          'display_name': 'GPT-5 Codex',
        },
      ],
    };

void main() {
  group('BF-634: 4 distinct anchored floating composer popovers (1:1 Desktop parity)',
      () {
    testWidgets(
      'Phone composer opens 4 separate anchored floating popovers above triggers with instant apply and zero bottom sheets',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final _Bf634SpyRpc rpc = _Bf634SpyRpc();
        bool galleryCalled = false;
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              galleryImagePickerProvider.overrideWithValue(() async {
                galleryCalled = true;
                return AudioUploadCandidate(
                  fileName: 'shot.png',
                  mimeType: 'image/png',
                  bytes: Uint8List.fromList(<int>[1, 2, 3, 4]),
                );
              }),
            ],
          ),
        );
        addTearDown(container.dispose);

        container
            .read(catalogModelsProvider.notifier)
            .applyCatalogListResponse(_buildLiveMultiVendorCatalog());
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
        container.read(clusterProvider.notifier).replaceState(
              const ClusterState(
                primaryDeviceId: 'dev-mac-1',
                clusterEpoch: 1,
                nodes: <ClusterNode>[
                  ClusterNode(
                    deviceId: 'dev-mac-1',
                    displayName: 'Mac Mini',
                    osLabel: 'macOS',
                    nodeTier: 10,
                    formFactor: DeviceFormFactor.desktop,
                    online: true,
                    rttMs: 1,
                    isPrimary: true,
                    harnessCaps: <String, HarnessCapEntry>{
                      'agy': HarnessCapEntry(enabled: true),
                      'codex': HarnessCapEntry(enabled: true),
                    },
                  ),
                ],
                managedByBot: <int, Set<String>>{},
                auditEntries: <CrossDeviceAuditEntry>[],
              ),
            );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Align(
                  alignment: Alignment.bottomCenter,
                  child: Consumer(
                    builder: (BuildContext _, WidgetRef ref, Widget? __) {
                      final BotItem liveBot =
                          ref.watch(workspaceProvider).botById(101)!;
                      return ChatComposerBar(
                        bot: liveBot,
                        convId: 201,
                        v21MobileStyle: true,
                      );
                    },
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        // 1. '+' Add Context floating popover anchored ABOVE '+' button (compact width).
        final Rect plusRect =
            tester.getRect(find.byKey(const Key('composer_attach_btn')));
        await tester.tap(find.byKey(const Key('composer_attach_btn')));
        await tester.pumpAndSettle();

        final Finder addPop =
            find.byKey(const Key('composer_add_context_popover'));
        expect(addPop, findsOneWidget);
        expect(find.byKey(const Key('composer_attach_sheet')), findsNothing);
        expect(find.text('添加上下文'), findsOneWidget);
        expect(find.text('从相册选图'), findsOneWidget);
        expect(find.text('选择文件'), findsOneWidget);
        expect(find.text('@ 引用'), findsOneWidget);
        expect(find.text('/ 指令'), findsOneWidget);
        final Rect addRect = tester.getRect(addPop);
        expect(addRect.width, lessThanOrEqualTo(224.0));
        expect(addRect.bottom, lessThanOrEqualTo(plusRect.top));

        // Tapping '@ 引用' closes popover, inserts '@' and focuses input.
        await tester.tap(find.byKey(const Key('composer_ctx_mention_item')));
        await tester.pumpAndSettle();
        expect(addPop, findsNothing);
        expect(container.read(chatProvider).draftFor(201), equals('@'));

        // Re-open '+' and tap '/ 指令' -> inserts ' /' and focuses input.
        await tester.tap(find.byKey(const Key('composer_attach_btn')));
        await tester.pumpAndSettle();
        await tester.tap(find.byKey(const Key('composer_ctx_slash_item')));
        await tester.pumpAndSettle();
        expect(container.read(chatProvider).draftFor(201), equals('@ /'));

        // Re-open '+' and tap '从相册选图' -> triggers gallery picker immediately.
        await tester.tap(find.byKey(const Key('composer_attach_btn')));
        await tester.pumpAndSettle();
        await tester.tap(find.byKey(const Key('composer_attach_gallery_item')));
        await tester.pumpAndSettle();
        expect(galleryCalled, isTrue);

        // 2. Model Selector floating popover anchored ABOVE model pill, ZERO perm UI & ZERO '应用' button!
        final Rect modelTriggerRect =
            tester.getRect(find.byKey(const Key('composer_model_perm_btn')));
        await tester.tap(find.byKey(const Key('composer_model_perm_btn')));
        await tester.pumpAndSettle();

        final Finder modelCard =
            find.byKey(const Key('composer_model_popover_card'));
        expect(modelCard, findsOneWidget);
        expect(find.text('选择模型'), findsOneWidget);
        expect(find.text('应用'), findsNothing);
        expect(find.text('权限模式'), findsNothing);
        expect(find.byKey(const Key('perm_popover_opt_default')), findsNothing);
        final Rect modelCardRect = tester.getRect(modelCard);
        expect(modelCardRect.width, lessThanOrEqualTo(332.0));
        expect(modelCardRect.bottom, lessThanOrEqualTo(modelTriggerRect.top));

        // Multi-vendor accordion: agy (expanded, 当前) + codex (collapsed); empty gemini hidden.
        expect(find.byKey(const Key('model_vendor_accordion')), findsOneWidget);
        expect(
          find.byKey(const Key('model_vendor_current_badge_agy')),
          findsOneWidget,
        );
        expect(find.byKey(const Key('model_vendor_toggle_codex')), findsOneWidget);
        expect(find.byKey(const Key('model_vendor_toggle_gemini')), findsNothing);
        expect(find.text('4 档思考'), findsOneWidget);

        // Instant apply on thinking tier tap (no '应用' button needed).
        await tester.tap(find.byKey(const Key('reasoning_opt_xhigh')));
        await tester.pumpAndSettle();
        expect(
          container.read(workspaceProvider).botById(101)?.modelId,
          equals('gemini-4-neon-xhigh'),
        );
        expect(
          container.read(workspaceProvider).botById(101)?.reasoningTier,
          equals('xhigh'),
        );

        // Switch vendor accordion to Codex -> reveals 响应档位 (标准 / Fast / Flex) + instant apply.
        await tester.tap(find.byKey(const Key('model_vendor_toggle_codex')));
        await tester.pumpAndSettle();
        await tester.tap(find.byKey(const Key('model_opt_gpt-5-codex')));
        await tester.pumpAndSettle();
        expect(
          find.byKey(const Key('composer_service_tier_section')),
          findsOneWidget,
        );
        await tester.tap(find.byKey(const Key('composer_service_tier_fast')));
        await tester.pumpAndSettle();
        expect(
          container.read(workspaceProvider).botById(101)?.serviceTier,
          equals('fast'),
        );

        // Switch back to AGY and verify collapsible 工作设备 accordion works.
        await tester.tap(find.byKey(const Key('model_vendor_toggle_agy')));
        await tester.pumpAndSettle();
        await tester.tap(find.byKey(const Key('model_opt_gemini-4-neon')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('model_exec_device_toggle')), findsOneWidget);
        await tester.tap(find.byKey(const Key('model_exec_device_toggle')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('model_exec_device_list')), findsOneWidget);

        // Dismiss model popover by tapping outside barrier (top-left).
        await tester.tapAt(const Offset(10, 10));
        await tester.pumpAndSettle();
        expect(modelCard, findsNothing);

        // 3. Permission Mode floating popover anchored ABOVE perm pill, ZERO model UI & ZERO '应用' button!
        final Rect permTriggerRect =
            tester.getRect(find.byKey(const Key('composer_perm_btn')));
        await tester.tap(find.byKey(const Key('composer_perm_btn')));
        await tester.pumpAndSettle();

        final Finder permCard =
            find.byKey(const Key('composer_perm_popover_card'));
        expect(permCard, findsOneWidget);
        expect(find.text('Antigravity (AGY) 权限档位'), findsOneWidget);
        expect(find.text('应用'), findsNothing);
        expect(find.byKey(const Key('model_thinking_tier_footer')), findsNothing);
        expect(find.byKey(const Key('model_exec_device_accordion')), findsNothing);
        expect(find.text('高权限'), findsOneWidget);
        // Raw CLI flag description is sanitized to user-friendly Chinese.
        expect(
          find.textContaining('--dangerously-skip-permissions'),
          findsNothing,
        );
        final Rect permCardRect = tester.getRect(permCard);
        expect(permCardRect.width, lessThanOrEqualTo(300.0));
        expect(permCardRect.bottom, lessThanOrEqualTo(permTriggerRect.top));

        // Tapping 'turbo' instantly applies chat.bot.update(5900) and auto-dismisses popover!
        await tester.tap(find.byKey(const Key('perm_popover_opt_turbo')));
        await tester.pumpAndSettle();
        expect(permCard, findsNothing);
        expect(
          container.read(workspaceProvider).botById(101)?.permMode,
          equals('turbo'),
        );
        expect(
          find.descendant(
            of: find.byKey(const Key('composer_perm_btn')),
            matching: find.text('全自动'),
          ),
          findsOneWidget,
        );

        // 4. Context Ring Telemetry popover opens cleanly anchored above ContextRingIndicator.
        final Rect ringRect =
            tester.getRect(find.byType(ContextRingIndicator));
        await tester.tap(find.byType(ContextRingIndicator));
        await tester.pumpAndSettle();
        final Finder telCard =
            find.byKey(const Key('context_telemetry_popover'));
        expect(telCard, findsOneWidget);
        expect(tester.getRect(telCard).bottom, lessThanOrEqualTo(ringRect.top));
      },
    );
  });

  group('Cold-Blind QA R1219-174634-desktop-win-01 regression fixes', () {
    test(
      'QA-1: models_live=false & default_model="" vendor produces 0 aggregated models when hasAnyLiveModels=true',
      () {
        final CatalogModelsNotifier notifier =
            CatalogModelsNotifier(const CatalogModelsState.empty());
        notifier.applyCatalogListResponse(_buildLiveMultiVendorCatalog());

        final List<VendorSpec> vendors = notifier.state.resolveVendors();
        final VendorSpec gemini =
            vendors.firstWhere((VendorSpec v) => v.id == 'gemini');
        expect(gemini.models, isEmpty);
        expect(gemini.defaultModel, isEmpty);
        expect(aggregateVendorBaseModels(gemini), isEmpty);
      },
    );

    test(
      'QA-2: CatalogModelsNotifier guards dispose-while-in-flight and coalesces concurrent refreshFromCatalog calls',
      () async {
        // 2a. Dispose while RPC in flight -> zero StateError.
        final _Bf634SpyRpc rpcDispose = _Bf634SpyRpc();
        final Completer<Map<String, Object?>> inflight =
            Completer<Map<String, Object?>>();
        rpcDispose.pendingCatalogCompleter = inflight;
        final CatalogModelsNotifier n1 = CatalogModelsNotifier(
          const CatalogModelsState.empty(),
          rpc: rpcDispose,
        );
        final Future<bool> pending = n1.refreshFromCatalog();
        n1.dispose();
        inflight.complete(_buildLiveMultiVendorCatalog());
        expect(await pending, isFalse);

        // 2b. Concurrent direct refreshFromCatalog calls coalesce via _pendingRefresh.
        final _Bf634SpyRpc rpcConc = _Bf634SpyRpc();
        final Completer<Map<String, Object?>> first =
            Completer<Map<String, Object?>>();
        rpcConc.pendingCatalogCompleter = first;
        final CatalogModelsNotifier n2 = CatalogModelsNotifier(
          const CatalogModelsState.empty(),
          rpc: rpcConc,
        );
        addTearDown(n2.dispose);
        final Future<bool> call1 = n2.refreshFromCatalog();
        final Future<bool> call2 = n2.refreshFromCatalog();
        expect(await call2, isFalse);
        expect(rpcConc.catalogCallCount, equals(1));
        first.complete(_buildLiveMultiVendorCatalog());
        expect(await call1, isTrue);
        await Future<void>.delayed(Duration.zero);
        expect(rpcConc.catalogCallCount, equals(2));
        expect(n2.state.loaded, isTrue);
      },
    );

    test(
      'QA-3: WorkspaceNotifier createBot, updateBot, and applyBotUpdatedPush preserve live-only thought_levels & live vendors',
      () async {
        final _Bf634SpyRpc rpc = _Bf634SpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        container.read(catalogModelsProvider.notifier).applyCatalogListResponse(
          <String, Object?>{
            'ok': true,
            'vendors': <Map<String, Object?>>[
              <String, Object?>{
                'id': 'custom_ai',
                'label': 'Custom AI',
                'models_live': true,
                'default_model': 'custom-v1',
                'thought_levels': <String>['minimal', 'high'],
                'current_thought_level': 'minimal',
              },
            ],
            'models': <Map<String, Object?>>[
              <String, Object?>{
                'vendor': 'custom_ai',
                'id': 'custom-v1',
                'display_name': 'Custom V1',
              },
            ],
          },
        );

        final BotItem? created =
            await container.read(workspaceProvider.notifier).createBot(
                  projId: 1,
                  groupId: 1,
                  name: 'LiveBot',
                  roleTitle: '研发',
                  vendorId: 'custom_ai',
                  modelId: 'custom-v1',
                  permMode: 'default',
                  execDeviceId: 'dev-1',
                  accentColorValue: 0xFF5B8AF5,
                  avatarJson: '',
                  reasoningTier: 'minimal',
                );
        expect(created, isNotNull);
        expect(created!.vendorId, equals('custom_ai'));
        expect(created.reasoningTier, equals('minimal'));

        final bool ok = await container
            .read(workspaceProvider.notifier)
            .updateBot(botId: created.id, reasoningTier: 'minimal');
        expect(ok, isTrue);
        expect(
          container.read(workspaceProvider).botById(created.id)?.reasoningTier,
          equals('minimal'),
        );

        final bool patched =
            container.read(workspaceProvider.notifier).applyBotUpdatedPush(
          <String, Object?>{
            'event': 'bot_updated',
            'bot_id': created.id,
            'vendor': 'custom_ai',
            'model': 'custom-v1',
            'effort': 'minimal',
          },
        );
        expect(patched, isTrue);
        expect(
          container.read(workspaceProvider).botById(created.id)?.vendorId,
          equals('custom_ai'),
        );
        expect(
          container.read(workspaceProvider).botById(created.id)?.reasoningTier,
          equals('minimal'),
        );
      },
    );

    testWidgets(
      'QA-4 & QA-5: antigravity==agy visibility key normalization, opaque model in-use badge, and friendly model pills in PhoneMuseSpace & GroupMembersSheet',
      (WidgetTester tester) async {
        // QA-4a: antigravity == agy normalization
        expect(
          ModelVisibilityState.makeKey('antigravity', 'gemini-4-neon'),
          equals('agy:gemini-4-neon'),
        );
        expect(
          ModelVisibilityNotifier.normalizeKeys(
            <String>['antigravity:gemini-4-neon'],
          ),
          equals(<String>{'agy:gemini-4-neon'}),
        );

        final _Bf634SpyRpc rpc = _Bf634SpyRpc();
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
        );
        addTearDown(container.dispose);

        container.read(catalogModelsProvider.notifier).applyCatalogListResponse(
          <String, Object?>{
            'ok': true,
            'vendors': <Map<String, Object?>>[
              <String, Object?>{
                'id': 'agy',
                'label': 'Antigravity (AGY)',
                'models_live': true,
                'default_model': 'opaque-m1',
                'thought_levels': <String>['low', 'high'],
              },
            ],
            'models': <Map<String, Object?>>[
              <String, Object?>{
                'vendor': 'agy',
                'id': 'opaque-m1',
                'display_name': 'Gemini Neon (High)',
              },
              <String, Object?>{
                'vendor': 'agy',
                'id': 'opaque-m2',
                'display_name': 'Gemini Neon (Low)',
              },
            ],
          },
        );
        container.read(workspaceProvider.notifier).applyBotUpdatedPush(
          <String, Object?>{
            'event': 'bot_updated',
            'bot_id': 101,
            'vendor': 'agy',
            'model': 'opaque-m1',
            'effort': 'high',
          },
        );

        // QA-4b: ModelVisibilitySheet marks opaque-m1's aggregated base (gemini-neon) as 使用中.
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
        expect(
          find.descendant(
            of: find.byKey(const Key('model_vis_vendor_agy')),
            matching: find.text('使用中'),
          ),
          findsOneWidget,
        );

        // QA-5a: PhoneMuseSpaceScreen renders friendly 'Gemini Neon · 高', never raw 'opaque-m1'.
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: PhoneMuseSpaceScreen(
                botId: 101,
                onBack: () {},
                onOpenRemoteForNode: (_) {},
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();
        expect(find.textContaining('Gemini Neon · 高'), findsOneWidget);
        expect(find.textContaining('opaque-m1'), findsNothing);

        // QA-5b: GroupMembersSheet renders friendly 'Gemini Neon · 高'.
        const ConversationItem grp = ConversationItem(
          id: 999,
          projId: 1,
          title: '测试群聊',
          isGroup: true,
          kind: 'group',
          memberBotIds: const <int>[101],
        );
        final WorkspaceState ws = container.read(workspaceProvider);
        container.read(workspaceProvider.notifier).replaceState(
              ws.copyWith(
                conversations: <ConversationItem>[...ws.conversations, grp],
              ),
            );
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(body: GroupMembersSheet(convId: 999)),
            ),
          ),
        );
        await tester.pumpAndSettle();
        expect(find.textContaining('Gemini Neon · 高'), findsOneWidget);
        expect(find.textContaining('opaque-m1'), findsNothing);
      },
    );
  });
}

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/gen/vendors.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/approval_library_widgets.dart';
import 'package:botflow_portable/shared/widgets/chat_popovers_and_sheets.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/drawer_subpages.dart';
import 'package:botflow_portable/shared/widgets/markdown_message_view.dart';

import 'support/test_fixtures.dart';

class _SpyChatRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'params': params,
      'linkId': linkId,
    });
    if (method == 'chat.mem.get') {
      return <String, Object?>{'ok': true, 'content': '远端同步的私有记忆规则'};
    }
    if (method == 'tool.attachment.save') {
      return <String, Object?>{'ok': true, 'attachment_id': 'att_doc_42'};
    }
    if (method == 'chat.slash.exec') {
      return <String, Object?>{'ok': true, 'message': '已执行 /compact'};
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async {
    return <String, Object?>{'ok': true};
  }
}

void main() {
  testWidgets(
    'ApprovalInboxList deny requires non-empty custom reject reason (P3-REQ-024) before calling sec.todo.answer(4610)',
    (WidgetTester tester) async {
      final _SpyChatRpc rpc = _SpyChatRpc();
      await tester.pumpWidget(
        ProviderScope(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
          child: const MaterialApp(home: Scaffold(body: ApprovalInboxList())),
        ),
      );

      await tester.tap(find.byKey(const Key('todo_deny_todo-101')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('reject_reason_dialog')), findsOneWidget);

      // Empty reason cannot submit.
      await tester.tap(find.byKey(const Key('reject_reason_confirm_btn')));
      await tester.pumpAndSettle();
      expect(rpc.calls, isEmpty);
      expect(find.textContaining('原因不能为空'), findsOneWidget);

      // Filling non-empty reason submits exact deny + reason.
      await tester.enterText(
        find.byKey(const Key('reject_reason_input')),
        '先在测试目录跑局部单测',
      );
      await tester.tap(find.byKey(const Key('reject_reason_confirm_btn')));
      await tester.pumpAndSettle();

      expect(rpc.calls.length, equals(1));
      expect(rpc.calls.first['method'], equals('sec.todo.answer'));
      expect(rpc.calls.first['linkId'], equals(BfRpcIds.secTodoAnswer));
      final Map<String, Object?> params =
          rpc.calls.first['params']! as Map<String, Object?>;
      expect(params['action'], equals('deny'));
      expect(params['note'], equals('先在测试目录跑局部单测'));
    },
  );

  testWidgets(
    'MarkdownMessageView renders real headings, blockquotes, GFM tables, and fenced code blocks with language badge & copy button',
    (WidgetTester tester) async {
      String? copiedClipboard;
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(SystemChannels.platform, (MethodCall call) async {
        if (call.method == 'Clipboard.setData') {
          copiedClipboard = (call.arguments as Map<Object?, Object?>)['text']?.toString();
        }
        return null;
      });
      addTearDown(() {
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(SystemChannels.platform, null);
      });

      const String sampleMd = '''
## 架构验收报告

> 单文件严守 800 行上限

| 模块 | 状态 |
| --- | --- |
| 毛绒合成 | 已通过 |
| 指挥板 | 已通过 |

```dart
final ok = true;
```
''';

      await tester.pumpWidget(
        const MaterialApp(
          home: Scaffold(
            body: SingleChildScrollView(
              child: MarkdownMessageView(data: sampleMd),
            ),
          ),
        ),
      );

      expect(find.byKey(const Key('md_heading_h2')), findsOneWidget);
      expect(find.byKey(const Key('md_blockquote')), findsOneWidget);
      expect(find.byKey(const Key('md_table')), findsOneWidget);
      expect(find.byKey(const Key('md_code_block')), findsOneWidget);
      expect(find.text('dart'), findsOneWidget);

      await tester.tap(find.byKey(const Key('md_code_copy_btn')));
      await tester.pump();
      expect(copiedClipboard, equals('final ok = true;'));
      expect(find.text('已复制'), findsOneWidget);
      await tester.pump(const Duration(milliseconds: 1500));
    },
  );

  testWidgets(
    'BotDynamicMemoryView loads/saves private memory (5915/5916) and enforces <= 4000 code points',
    (WidgetTester tester) async {
      final _SpyChatRpc rpc = _SpyChatRpc();
      final BotItem bot = buildInitialWorkspaceState().botById(101)!;

      await tester.pumpWidget(
        ProviderScope(
          overrides: buildTestFixtureOverrides(rpcClient: rpc),
          child: MaterialApp(
            home: Scaffold(body: BotDynamicMemoryView(bot: bot)),
          ),
        ),
      );

      expect(find.byKey(const Key('bot_task_plan_card')), findsOneWidget);

      // Refresh via chat.mem.get(5915).
      await tester.tap(find.byKey(const Key('bot_memory_refresh_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'chat.mem.get' && c['linkId'] == BfRpcIds.chatMemGet,
        ),
        isTrue,
      );

      // Exceeding 4000 code points is blocked client-side before RPC.
      await tester.enterText(
        find.byKey(const Key('bot_memory_editor_input')),
        'A' * 4001,
      );
      await tester.tap(find.byKey(const Key('bot_memory_save_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any((Map<String, Object?> c) => c['method'] == 'chat.mem.set'),
        isFalse,
      );
      expect(find.textContaining('超出上限'), findsOneWidget);

      // Valid <= 4000 code points calls chat.mem.set(5916).
      await tester.enterText(
        find.byKey(const Key('bot_memory_editor_input')),
        '严格保持单真相源与 0 空闲帧',
      );
      await tester.tap(find.byKey(const Key('bot_memory_save_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'chat.mem.set' && c['linkId'] == BfRpcIds.chatMemSet,
        ),
        isTrue,
      );
    },
  );

  testWidgets(
    'ChatModelPermSheet updates bot model/perm (5900), ChatPerspectivePopover switches 3 perspectives, and ChatComposerBar supports general files & slash exec (5923/5926)',
    (WidgetTester tester) async {
      final _SpyChatRpc rpc = _SpyChatRpc();
      final BotItem bot = buildInitialWorkspaceState().botById(101)!;
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            generalAttachmentPickerProvider.overrideWithValue(
              () async => AudioUploadCandidate(
                fileName: 'spec.pdf',
                mimeType: 'application/pdf',
                bytes: Uint8List.fromList(<int>[10, 20, 30, 40]),
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      // 1. ComposerModelPopover + ComposerPermPopover -> instant chat.bot.update(5900).
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(body: ComposerModelPopover(bot: bot)),
          ),
        ),
      );
      await tester.tap(find.byKey(const Key('model_opt_claude-opus-4-6')));
      await tester.pumpAndSettle();
      await tester.tap(find.byKey(const Key('reasoning_opt_high')));
      await tester.pumpAndSettle();

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: ComposerPermPopover(
                bot: container.read(workspaceProvider).botById(101)!,
              ),
            ),
          ),
        ),
      );
      await tester.tap(find.byKey(const Key('perm_popover_opt_acceptEdits')));
      await tester.pumpAndSettle();

      final Map<String, Object?> modelCall = rpc.calls.lastWhere(
        (Map<String, Object?> c) =>
            c['method'] == 'chat.bot.update' &&
            (c['params']! as Map<String, Object?>).containsKey('model_id'),
      );
      expect(modelCall['linkId'], equals(BfRpcIds.chatBotUpdate));
      expect(
        (modelCall['params']! as Map<String, Object?>)['model_id'],
        equals('claude-opus-4-6'),
      );

      final Map<String, Object?> permCall = rpc.calls.lastWhere(
        (Map<String, Object?> c) =>
            c['method'] == 'chat.bot.update' &&
            (c['params']! as Map<String, Object?>).containsKey('perm_mode'),
      );
      expect(permCall['linkId'], equals(BfRpcIds.chatBotUpdate));
      expect(
        (permCall['params']! as Map<String, Object?>)['perm_mode'],
        equals('acceptEdits'),
      );

      // 2. ChatPerspectivePopover switches to Session perspective.
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: ChatPerspectivePopover(
                activeConvId: 101,
                onSelectConversation: (_) {},
              ),
            ),
          ),
        ),
      );
      await tester.tap(find.text('Session'));
      await tester.pumpAndSettle();
      expect(
        container.read(workspaceProvider).perspective,
        equals(ChatPerspective.session),
      );

      // 3. ChatComposerBar general file attach + `/` 3-layer slash list(5923) + exec(5926).
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(body: ChatComposerBar(bot: bot, convId: 101)),
          ),
        ),
      );
      await tester.tap(find.byKey(const Key('composer_attach_btn')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('composer_add_context_popover')), findsOneWidget);
      await tester.tap(find.byKey(const Key('composer_attach_file_item')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('composer_pending_attachments')), findsOneWidget);
      expect(find.text('spec.pdf'), findsOneWidget);

      await tester.enterText(
        find.byKey(const Key('chat_composer_input_101')),
        '/compact',
      );
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('slash_command_overlay')), findsOneWidget);
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'chat.slash.list' &&
              c['linkId'] == BfRpcIds.chatSlashList,
        ),
        isTrue,
      );

      await tester.tap(find.byKey(const Key('composer_send_btn')));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'chat.slash.exec' &&
              c['linkId'] == BfRpcIds.chatSlashExec,
        ),
        isTrue,
      );

      // 4. ChatAppStreamCard, TurnProcessCollapsePanel, QuotaAccordionCard & UsageTrendSubView.
      tester.view.physicalSize = const Size(800, 1400);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      bool remoteOpened = false;
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: ListView(
                children: <Widget>[
                  const TurnProcessCollapsePanel(
                    summary: '分析上下文完成',
                    steps: <String>['step-1', 'step-2'],
                  ),
                  ChatAppStreamCard(
                    data: const ChatAppStreamData(
                      kind: 'browser',
                      deviceId: 'dev-mac-m4',
                      deviceName: 'MacBook-Pro',
                      heading: '运行中',
                      statusText: '内置浏览器预览',
                    ),
                    onOpenRemote: () => remoteOpened = true,
                  ),
                  const QuotaAccordionCard(),
                ],
              ),
            ),
          ),
        ),
      );
      await tester.tap(find.byKey(const Key('turn_process_toggle')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('turn_process_steps_body')), findsOneWidget);

      final Finder streamBtn = find.byKey(const Key('chat_app_stream_open_btn'));
      await tester.ensureVisible(streamBtn);
      await tester.pumpAndSettle();
      await tester.tap(streamBtn);
      expect(remoteOpened, isTrue);

      final Finder quotaToggle = find.byKey(const Key('quota_accordion_toggle'));
      await tester.ensureVisible(quotaToggle);
      await tester.pumpAndSettle();
      await tester.tap(quotaToggle);
      await tester.pumpAndSettle();
      final Finder quotaRefresh = find.byKey(const Key('quota_refresh_btn'));
      await tester.ensureVisible(quotaRefresh);
      await tester.pumpAndSettle();
      final Finder quotaRefreshSpin = find.descendant(
        of: quotaRefresh,
        matching: find.byType(AnimatedRotation),
      );
      expect(quotaRefreshSpin, findsOneWidget);
      expect(tester.widget<AnimatedRotation>(quotaRefreshSpin).turns, equals(0.0));
      await tester.tap(quotaRefresh);
      await tester.pump();
      expect(tester.widget<AnimatedRotation>(quotaRefreshSpin).turns, equals(1.0));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'acct.quota.get' &&
              c['linkId'] == BfRpcIds.acctQuotaGet,
        ),
        isTrue,
      );

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: UsageTrendSubView()),
          ),
        ),
      );
      expect(find.byKey(const Key('usage_trend_chart_card')), findsOneWidget);
      await tester.tap(find.text('30 天'));
      await tester.pumpAndSettle();
      expect(
        rpc.calls.any(
          (Map<String, Object?> c) =>
              c['method'] == 'acct.usage.query' &&
              c['linkId'] == BfRpcIds.acctUsageQuery,
        ),
        isTrue,
      );
    },
  );

  testWidgets(
    'ModelTierSelectorSection renders flat for 1 vendor, single-open accordion for >1 vendors, and has no custom model ID input',
    (WidgetTester tester) async {
      final VendorSpec claude = ModelTierSelectionHelper.vendorSpecFor('claude');
      final VendorSpec codex = ModelTierSelectionHelper.vendorSpecFor('codex');
      final VendorSpec gemini = ModelTierSelectionHelper.vendorSpecFor('gemini');

      // 1. Single vendor -> flat chips, no accordion.
      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: SingleChildScrollView(
              child: ModelTierSelectorSection(
                vendorId: 'claude',
                modelId: 'claude-sonnet-4-5',
                reasoningTier: 'medium',
                serviceTier: 'default',
                permMode: 'default',
                vendorGroups: <VendorSpec>[claude],
                onModelChanged: (_) {},
                onReasoningTierChanged: (_) {},
                onServiceTierChanged: (_) {},
                onPermModeChanged: (_) {},
              ),
            ),
          ),
        ),
      );
      expect(find.byKey(const Key('model_vendor_accordion')), findsNothing);
      expect(find.byKey(const Key('model_opt_claude-opus-4-6')), findsOneWidget);
      expect(find.textContaining('自定义'), findsNothing);
      expect(find.byType(TextField), findsNothing);

      // 2. Multiple vendors -> single-open accordion defaulting to active vendor.
      String pickedVendor = 'claude';
      String pickedModel = 'claude-sonnet-4-5';
      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: SingleChildScrollView(
              child: ModelTierSelectorSection(
                vendorId: pickedVendor,
                modelId: pickedModel,
                reasoningTier: 'medium',
                serviceTier: 'default',
                permMode: 'default',
                vendorGroups: <VendorSpec>[claude, codex, gemini],
                onVendorModelSelected: (String v, String m) {
                  pickedVendor = v;
                  pickedModel = m;
                },
                onModelChanged: (String m) => pickedModel = m,
                onReasoningTierChanged: (_) {},
                onServiceTierChanged: (_) {},
                onPermModeChanged: (_) {},
              ),
            ),
          ),
        ),
      );

      expect(find.byKey(const Key('model_vendor_accordion')), findsOneWidget);
      expect(find.byKey(const Key('model_vendor_current_badge_claude')), findsOneWidget);
      expect(find.byKey(const Key('model_vendor_body_claude')), findsOneWidget);
      expect(find.byKey(const Key('model_vendor_body_codex')), findsNothing);
      expect(find.byKey(const Key('model_vendor_body_gemini')), findsNothing);

      // Tap another vendor header -> expands codex and collapses claude.
      await tester.tap(find.byKey(const Key('model_vendor_toggle_codex')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('model_vendor_body_codex')), findsOneWidget);
      expect(find.byKey(const Key('model_vendor_body_claude')), findsNothing);
      expect(find.byKey(const Key('model_vendor_body_gemini')), findsNothing);

      // Tap the currently expanded vendor header again -> collapses all without auto-reopening.
      await tester.tap(find.byKey(const Key('model_vendor_toggle_codex')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('model_vendor_body_codex')), findsNothing);
      expect(find.byKey(const Key('model_vendor_body_claude')), findsNothing);
      expect(find.byKey(const Key('model_vendor_body_gemini')), findsNothing);

      // Re-open codex and pick a model inside codex -> updates vendor + model.
      await tester.tap(find.byKey(const Key('model_vendor_toggle_codex')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('model_vendor_body_codex')), findsOneWidget);
      await tester.tap(find.byKey(const Key('model_opt_gpt-5-codex')));
      await tester.pump();
      expect(pickedVendor, equals('codex'));
      expect(pickedModel, equals('gpt-5-codex'));

      // 3. Thinking tier footer hides automatically when vendor supports <= 1 reasoning tier.
      final VendorSpec singleTierVendor = VendorSpec(
        id: claude.id,
        enumId: claude.enumId,
        label: claude.label,
        shortLabel: claude.shortLabel,
        exeName: claude.exeName,
        capExtraDirs: claude.capExtraDirs,
        capAudio: claude.capAudio,
        capResume: claude.capResume,
        supportsFast: false,
        serviceTiers: const <String>[],
        usageIsCumulative: claude.usageIsCumulative,
        inputIncludesCache: claude.inputIncludesCache,
        defaultModel: claude.defaultModel,
        reasoningTiers: const <String>['medium'],
        defaultTier: 'medium',
        defaultPermMode: claude.defaultPermMode,
        permModes: claude.permModes,
        models: claude.models,
      );
      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: SingleChildScrollView(
              child: ModelTierSelectorSection(
                vendorId: singleTierVendor.id,
                modelId: singleTierVendor.defaultModel,
                reasoningTier: 'medium',
                serviceTier: 'default',
                permMode: 'default',
                vendorGroups: <VendorSpec>[singleTierVendor],
                onModelChanged: (_) {},
                onReasoningTierChanged: (_) {},
                onServiceTierChanged: (_) {},
                onPermModeChanged: (_) {},
              ),
            ),
          ),
        ),
      );
      expect(find.byKey(const Key('model_thinking_tier_footer')), findsNothing);
    },
  );
}

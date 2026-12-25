// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_bot_more_sheet.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/primary_session_hydrator.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/library_vault_views.dart';
import 'package:botflow_portable/shared/widgets/plush_editor_sheet.dart';
import 'support/test_fixtures.dart';

class _VaultFillRpcStub implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  bool failNextUpdate = false;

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
    if (method == 'chat.bot.update' && failNextUpdate) {
      failNextUpdate = false;
      return <String, Object?>{'ok': false, 'error_code': -1};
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

WorkspaceState _seedWorkspace({bool term = false, bool browser = false}) {
  return WorkspaceState(
    projects: const <ProjectItem>[
      ProjectItem(id: 1, name: '主线项目', managerBotId: 100, stages: <ProjectStage>[]),
    ],
    groups: const <BotGroupItem>[
      BotGroupItem(id: 10, projId: 1, name: '研发组', sortOrder: 1),
    ],
    bots: <BotItem>[
      BotItem(
        id: 101,
        projId: 1,
        groupId: 10,
        name: '运维助手',
        roleTitle: '运维',
        vendorId: 'claude',
        modelId: 'claude-sonnet-4-5',
        permMode: 'default',
        execDeviceId: 'dev-mac',
        bindEpoch: 1,
        vaultFillTerm: term,
        vaultFillBrowser: browser,
      ),
    ],
    conversations: const <ConversationItem>[
      ConversationItem(id: 501, projId: 1, title: '运维助手', isGroup: false, kind: 'dm_human', memberBotIds: <int>[101]),
    ],
    selectedProjectId: 1,
    selectedBotId: 101,
    selectedConvId: 501,
  );
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-715: Portable vault plaintext-free fill toggles & 5898/5900 contract', () {
    test('5898 parseBots defaults fail-closed false, decodes mask/booleans, and 5900 sends independent flag', () async {
      final List<BotItem> parsed = CoreHydrationMapper.parseBots(1, 100, <String, Object?>{
        'items': <Object?>[
          <String, Object?>{'id': 1, 'name': 'DefaultOff', 'vendor': 'claude'},
          <String, Object?>{'id': 2, 'name': 'MaskTerm', 'vendor': 'claude', 'vault_fill_mask': 1},
          <String, Object?>{'id': 3, 'name': 'MaskBrowser', 'vendor': 'claude', 'vault_fill_mask': 2},
          <String, Object?>{'id': 4, 'name': 'MaskBoth', 'vendor': 'claude', 'vault_fill_mask': 3},
          <String, Object?>{
            'id': 5,
            'name': 'ExplicitBool',
            'vendor': 'claude',
            'vault_fill_term': true,
            'vault_fill_browser': false,
          },
        ],
      });
      expect(parsed[0].vaultFillTerm, isFalse);
      expect(parsed[0].vaultFillBrowser, isFalse);
      expect(parsed[1].vaultFillTerm, isTrue);
      expect(parsed[1].vaultFillBrowser, isFalse);
      expect(parsed[2].vaultFillTerm, isFalse);
      expect(parsed[2].vaultFillBrowser, isTrue);
      expect(parsed[3].vaultFillTerm, isTrue);
      expect(parsed[3].vaultFillBrowser, isTrue);
      expect(parsed[4].vaultFillTerm, isTrue);
      expect(parsed[4].vaultFillBrowser, isFalse);

      final _VaultFillRpcStub rpc = _VaultFillRpcStub();
      final WorkspaceNotifier notifier = WorkspaceNotifier(_seedWorkspace(), rpc: rpc);
      final bool ok = await notifier.updateBot(botId: 101, vaultFillTerm: true);
      expect(ok, isTrue);
      expect(rpc.calls.length, equals(1));
      expect(rpc.calls.first['method'], equals('chat.bot.update'));
      expect(rpc.calls.first['linkId'], equals(BfRpcIds.chatBotUpdate));
      final Map<String, Object?> params = rpc.calls.first['params']! as Map<String, Object?>;
      expect(params['vault_fill_term'], isTrue);
      expect(params.containsKey('vault_fill_browser'), isFalse);
      expect(notifier.state.botById(101)!.vaultFillTerm, isTrue);
      expect(notifier.state.botById(101)!.vaultFillBrowser, isFalse);

      // M3 multi-device bot_updated push syncs browser bit cleanly.
      final bool applied = notifier.applyBotUpdatedPush(<String, Object?>{
        'bot_id': 101,
        'vault_fill_mask': 3,
      });
      expect(applied, isTrue);
      expect(notifier.state.botById(101)!.vaultFillTerm, isTrue);
      expect(notifier.state.botById(101)!.vaultFillBrowser, isTrue);
    });

    testWidgets('Entrypoint 1 (VaultSubView) toggles terminal & browser vault fill via 5900', (WidgetTester tester) async {
      final _VaultFillRpcStub rpc = _VaultFillRpcStub();
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          ...buildTestFixtureOverrides(rpcClient: rpc),
          workspaceProvider.overrideWith((Ref ref) => WorkspaceNotifier(_seedWorkspace(), rpc: rpc)),
          todosTasksProvider.overrideWith((Ref ref) => TodosTasksNotifier(const TodosTasksState.empty(), rpc: rpc)),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(home: Scaffold(body: VaultSubView())),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.byKey(const Key('vault_bot_fill_auth_card')), findsOneWidget);
      expect(find.text('Bot 无明文代填授权'), findsOneWidget);
      expect(find.textContaining('AI 永远无法读取密码明文'), findsOneWidget);

      await tester.ensureVisible(find.byKey(const Key('vault_bot_fill_term_101')));
      await tester.tap(find.byKey(const Key('vault_bot_fill_term_101')));
      await tester.pumpAndSettle();
      expect(container.read(workspaceProvider).botById(101)!.vaultFillTerm, isTrue);
      expect(rpc.calls.last['method'], equals('chat.bot.update'));
      expect((rpc.calls.last['params']! as Map<String, Object?>)['vault_fill_term'], isTrue);

      await tester.tap(find.byKey(const Key('vault_bot_fill_browser_101')));
      await tester.pumpAndSettle();
      expect(container.read(workspaceProvider).botById(101)!.vaultFillBrowser, isTrue);
      expect((rpc.calls.last['params']! as Map<String, Object?>)['vault_fill_browser'], isTrue);
    });

    testWidgets('Entrypoint 2 (PlushEditorSheet & BotMorePopover) emits 5900 and reverts/toasts on error', (WidgetTester tester) async {
      final _VaultFillRpcStub rpc = _VaultFillRpcStub();
      final WorkspaceState ws = _seedWorkspace();
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          ...buildTestFixtureOverrides(rpcClient: rpc),
          workspaceProvider.overrideWith((Ref ref) => WorkspaceNotifier(ws, rpc: rpc)),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: PlushEditorSheet(existingBot: ws.bots.first),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      final Finder termSwitch = find.byKey(const Key('bot_vault_fill_term_toggle'));
      await tester.scrollUntilVisible(
        termSwitch,
        200,
        scrollable: find.byType(Scrollable).first,
      );
      expect(termSwitch, findsOneWidget);
      expect(find.byKey(const Key('bot_vault_fill_browser_toggle')), findsOneWidget);

      await tester.tap(termSwitch);
      await tester.pumpAndSettle();
      expect(container.read(workspaceProvider).botById(101)!.vaultFillTerm, isTrue);

      // Verify RPC failure shows SnackBar and reverts toggle cleanly.
      rpc.failNextUpdate = true;
      await tester.tap(find.byKey(const Key('bot_vault_fill_browser_toggle')));
      await tester.pumpAndSettle();
      expect(container.read(workspaceProvider).botById(101)!.vaultFillBrowser, isFalse);
      expect(find.text('更新浏览器代填权限失败'), findsOneWidget);

      // Verify phone_bot_more_sheet quick menu also exposes both toggles -> 5900.
      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: Consumer(
                builder: (BuildContext ctx, WidgetRef ref, _) => ElevatedButton(
                  key: const Key('open_more_btn'),
                  onPressed: () => showBotCrudActionSheet(
                    ctx,
                    ref,
                    bot: ref.read(workspaceProvider).botById(101)!,
                    onOpenBotSpace: (_) {},
                  ),
                  child: const Text('More'),
                ),
              ),
            ),
          ),
        ),
      );
      await tester.tap(find.byKey(const Key('open_more_btn')));
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('bot_vault_fill_term_toggle')), findsOneWidget);
      expect(find.byKey(const Key('bot_vault_fill_browser_toggle')), findsOneWidget);

      await tester.tap(find.byKey(const Key('bot_vault_fill_browser_toggle')));
      await tester.pumpAndSettle();
      expect(container.read(workspaceProvider).botById(101)!.vaultFillBrowser, isTrue);
      expect(tester.takeException(), isNull);
    });
  });
}

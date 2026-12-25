import 'dart:convert';
import 'dart:typed_data';

import 'package:botflow_portable/layouts/tools_mcp_skills_view.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

class _Bf527SpyCall {
  const _Bf527SpyCall({
    required this.method,
    required this.params,
    required this.linkId,
    required this.sensitive,
  });

  final String method;
  final Map<String, Object?> params;
  final int? linkId;
  final bool sensitive;
}

class _Bf527SpyRpc implements PortableRpcClient {
  final List<_Bf527SpyCall> calls = <_Bf527SpyCall>[];
  Map<String, Object?> vaultResp = <String, Object?>{
    'ok': true,
    'ref_id': 'ref_abc123',
  };
  Map<String, Object?> usageResp = <String, Object?>{
    'row_count': 2,
    'input_tokens': 3200,
    'output_tokens': 1400,
    'cache_read_tokens': 500,
    'cache_create_tokens': 100,
    'cache_write_tokens': 100,
    'reasoning_tokens': 250,
    'cost_usd': 0.18,
    'summary': <String, Object?>{
      'row_count': 2,
      'input_tokens': 3200,
      'output_tokens': 1400,
      'cache_read_tokens': 500,
      'cache_write_tokens': 100,
      'cache_create_tokens': 100,
      'reasoning_tokens': 250,
      'cost_usd': 0.18,
    },
    'turns': <Object?>[
      <String, Object?>{
        'id': 1,
        'proj_id': 1,
        'bot_id': 101,
        'conv_id': 10,
        'turn_id': 1001,
        'vendor': 'claude',
        'model': 'claude-sonnet-4-5',
        'model_id': 'claude-sonnet-4-5',
        'input_tokens': 2000,
        'output_tokens': 900,
        'cache_read_tokens': 300,
        'cache_write_tokens': 60,
        'cache_creation_tokens': 60,
        'cost_usd': 0.12,
        'first_token_ms': 420,
        'gen_duration_ms': 2100,
        'output_tps': 42.5,
        'data_source': 'acp',
        'created_ms': 1765000000000,
        'ts_ms': 1765000000000,
      },
      <String, Object?>{
        'id': 2,
        'proj_id': 1,
        'bot_id': 102,
        'conv_id': 11,
        'turn_id': 1002,
        'vendor': 'codex',
        'model': 'gpt-5',
        'model_id': 'gpt-5',
        'input_tokens': 1200,
        'output_tokens': 500,
        'cache_read_tokens': 200,
        'cache_write_tokens': 40,
        'cache_creation_tokens': 40,
        'cost_usd': 0.06,
        'first_token_ms': 310,
        'gen_duration_ms': 1600,
        'output_tps': 38.0,
        'data_source': 'acp',
        'created_ms': 1765086400000,
        'ts_ms': 1765086400000,
      },
    ],
  };

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(
      _Bf527SpyCall(
        method: method,
        params: Map<String, Object?>.from(params),
        linkId: linkId,
        sensitive: false,
      ),
    );
    if (method == 'acct.usage.query') {
      return usageResp;
    }
    if (method == 'acct.asset.list') {
      return <String, Object?>{
        'items': <Object?>[
          <String, Object?>{
            'id': 42,
            'kind': 'mcp',
            'name': 'demo-mcp',
            'source': 'registry',
            'spec_json': '{"cmd":"npx","args":["mcp"],"enabled":true}',
            'assigned': true,
            'assignments': <Object?>[
              <String, Object?>{'proj_id': 0, 'bot_id': 0, 'enabled': true},
            ],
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
    calls.add(
      _Bf527SpyCall(
        method: method,
        params: Map<String, Object?>.from(params),
        linkId: linkId,
        sensitive: true,
      ),
    );
    return vaultResp;
  }
}

void main() {
  group('BF-527: Portable 6-group / 9-point RPC contract alignment', () {
    test(
      'Group 1 & 2 & 3: vault upsert/submit UTF-8 secret+note, real ref_id (no fake v_<ts>), delete ref_id, todo answer note',
      () async {
        final _Bf527SpyRpc rpc = _Bf527SpyRpc();
        final TodosTasksNotifier notifier = TodosTasksNotifier(
          const TodosTasksState(
            todos: <ApprovalTodoItem>[
              ApprovalTodoItem(
                todoId: 'todo-1',
                projId: 1,
                convId: 10,
                botName: '测试Bot',
                kind: 'tool_exec',
                title: '执行命令',
                detail: 'git status',
                createdAtLabel: '刚刚',
              ),
            ],
            tasks: <PortableTaskItem>[],
            schedules: <PortableScheduleItem>[],
            vaultItems: <VaultMetadataItem>[],
            usageBuckets: <UsageBucketSummary>[],
          ),
          rpc: rpc,
        );

        // 1a + 1b: submitVaultSecret sends UTF-8 'secret' + 'note' (no secret_b64/label),
        // consumes resp['ref_id'], and zeroes secretBytes in finally.
        final Uint8List secretBuf = Uint8List.fromList(utf8.encode('密码#123!'));
        final bool ok = await notifier.submitVaultSecret(
          label: '生产密钥',
          scope: 'global',
          secretBytes: secretBuf,
        );
        expect(ok, isTrue);
        expect(secretBuf.every((int b) => b == 0), isTrue);

        final _Bf527SpyCall upsertCall = rpc.calls.last;
        expect(upsertCall.sensitive, isTrue);
        expect(upsertCall.method, equals('sec.vault.upsert'));
        expect(upsertCall.linkId, equals(BfRpcIds.secVaultUpsert));
        expect(upsertCall.params['secret'], equals('密码#123!'));
        expect(upsertCall.params['note'], equals('生产密钥'));
        expect(upsertCall.params['scope'], equals('global'));
        expect(upsertCall.params.containsKey('secret_b64'), isFalse);
        expect(upsertCall.params.containsKey('label'), isFalse);

        expect(notifier.state.vaultItems.length, equals(1));
        expect(notifier.state.vaultItems.first.id, equals('ref_abc123'));
        expect(notifier.state.vaultItems.first.id.startsWith('v_'), isFalse);

        // 1b negative: missing ref_id must fail and NEVER fabricate 'v_<ts>'.
        rpc.vaultResp = <String, Object?>{'ok': true};
        final Uint8List secretBuf2 = Uint8List.fromList(utf8.encode('abc'));
        final bool missingIdOk = await notifier.submitVaultSecret(
          label: '无ID测试',
          scope: 'global',
          secretBytes: secretBuf2,
        );
        expect(missingIdOk, isFalse);
        expect(secretBuf2.every((int b) => b == 0), isTrue);
        expect(notifier.state.vaultItems.length, equals(1));

        // 2: deleteVaultMetadata sends {'ref_id': id} (no bare 'id').
        final bool delOk = await notifier.deleteVaultMetadata('ref_abc123');
        expect(delOk, isTrue);
        final _Bf527SpyCall delCall = rpc.calls.last;
        expect(delCall.method, equals('sec.vault.delete'));
        expect(delCall.linkId, equals(BfRpcIds.secVaultDelete));
        expect(delCall.params['ref_id'], equals('ref_abc123'));
        expect(delCall.params.containsKey('id'), isFalse);
        expect(notifier.state.vaultItems, isEmpty);

        // 3: answerTodo sends 'note' (no 'reason').
        final bool ansOk = await notifier.answerTodo(
          todoId: 'todo-1',
          action: 'deny',
          reason: '风险过高请先备份',
        );
        expect(ansOk, isTrue);
        final _Bf527SpyCall ansCall = rpc.calls.last;
        expect(ansCall.method, equals('sec.todo.answer'));
        expect(ansCall.linkId, equals(BfRpcIds.secTodoAnswer));
        expect(ansCall.params['note'], equals('风险过高请先备份'));
        expect(ansCall.params.containsKey('reason'), isFalse);
      },
    );

    test(
      'Group 4b & 6 & AUD-15: PrimaryConnector keeps acct.asset.* + offline chat.msg.withdraw(5921) and rejects removed fake-queue & AUD-15 methods',
      () {
        expect(
          PrimaryConnector.resolveLinkId('acct.asset.list'),
          equals(BfRpcIds.acctAssetList),
        );
        expect(
          PrimaryConnector.resolveLinkId('acct.asset.upsert'),
          equals(BfRpcIds.acctAssetUpsert),
        );
        expect(
          PrimaryConnector.resolveLinkId('chat.msg.withdraw'),
          equals(BfRpcIds.chatMsgWithdraw),
        );
        for (final String removed in <String>[
          <String>['chat', 'msg', 'queue_list'].join('.'),
          <String>['chat', 'msg', 'queue_dispatch'].join('.'),
          <String>['chat', 'msg', 'queue_update'].join('.'),
          <String>['chat', 'msg', 'queue', 'list'].join('.'),
        ]) {
          expect(
            () => PrimaryConnector.resolveLinkId(removed),
            throwsArgumentError,
          );
        }
        final String aud15ForbiddenMethod =
            <String>['tool', 'cu', 'lease', 'release'].join('.');
        expect(
          () => PrimaryConnector.resolveLinkId(aud15ForbiddenMethod),
          throwsArgumentError,
        );
      },
    );

    test(
      'Group 5a & 5b: selectUsageRange sends UTC ms since_ms and parses summary + turns[] into state',
      () async {
        final _Bf527SpyRpc rpc = _Bf527SpyRpc();
        final TodosTasksNotifier notifier = TodosTasksNotifier(
          const TodosTasksState.empty(),
          rpc: rpc,
        );
        const int fixedNowMs = 1765200000000;

        await notifier.selectUsageRange('1d', nowMs: fixedNowMs);
        final _Bf527SpyCall call1d = rpc.calls.last;
        expect(call1d.method, equals('acct.usage.query'));
        expect(call1d.linkId, equals(BfRpcIds.acctUsageQuery));
        expect(
          call1d.params['since_ms'],
          equals(computeUsageSinceMsForRange('1d', nowMs: fixedNowMs)),
        );
        expect(
          call1d.params['tz_offset_min'],
          equals(computeLocalTzOffsetMin()),
        );
        expect(call1d.params.containsKey('range'), isFalse);

        expect(notifier.state.selectedUsageRange, equals('1d'));
        expect(notifier.state.usageBuckets.length, equals(2));
        expect(notifier.state.totalTodayTokens, equals(4600));
        expect(notifier.state.activeUsageTrend.length, equals(2));

        await notifier.selectUsageRange('7d', nowMs: fixedNowMs);
        expect(
          rpc.calls.last.params['since_ms'],
          equals(computeUsageSinceMsForRange('7d', nowMs: fixedNowMs)),
        );
        expect(
          rpc.calls.last.params['tz_offset_min'],
          equals(computeLocalTzOffsetMin()),
        );

        // Summary-only response (turns empty) must still populate bucket and trend point.
        rpc.usageResp = <String, Object?>{
          'summary': <String, Object?>{
            'row_count': 1,
            'input_tokens': 800,
            'output_tokens': 200,
            'cache_read_tokens': 0,
            'cache_create_tokens': 0,
            'cache_write_tokens': 0,
            'reasoning_tokens': 0,
            'cost_usd': 0.05,
          },
          'turns': <Object?>[],
        };
        await notifier.selectUsageRange('30d', nowMs: fixedNowMs);
        expect(
          rpc.calls.last.params['since_ms'],
          equals(computeUsageSinceMsForRange('30d', nowMs: fixedNowMs)),
        );
        expect(
          rpc.calls.last.params['tz_offset_min'],
          equals(computeLocalTzOffsetMin()),
        );
        expect(notifier.state.usageBuckets.length, equals(1));
        expect(notifier.state.usageBuckets.first.inputTokens, equals(800));
        expect(notifier.state.usageBuckets.first.outputTokens, equals(200));
        expect(notifier.state.activeUsageTrend.length, equals(1));
        expect(notifier.state.activeUsageTrend.first.tokens, equals(1000));
      },
    );

    testWidgets(
      'Group 4a: ToolsMcpSkillsView reads spec_json/source, preserves full spec_json on toggle, and sends spec_json/source on add',
      (WidgetTester tester) async {
        final _Bf527SpyRpc rpc = _Bf527SpyRpc();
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
        await tester.pumpAndSettle();

        expect(find.text('demo-mcp'), findsOneWidget);
        expect(find.text('npx mcp'), findsOneWidget);

        // Toggle off -> must preserve original spec_json keys ('cmd', 'args') and 'source',
        // only flipping 'enabled' to false (never overwriting spec_json with '{}').
        await tester.tap(find.byKey(const Key('tools_asset_toggle_42')));
        await tester.pumpAndSettle();

        final _Bf527SpyCall toggleCall = rpc.calls.lastWhere(
          (_Bf527SpyCall c) => c.method == 'acct.asset.upsert',
        );
        expect(toggleCall.linkId, equals(BfRpcIds.acctAssetUpsert));
        expect(toggleCall.params['source'], equals('registry'));
        expect(toggleCall.params.containsKey('config_json'), isFalse);
        final Map<String, Object?> toggledSpec =
            jsonDecode(toggleCall.params['spec_json']! as String)
                as Map<String, Object?>;
        expect(toggledSpec['cmd'], equals('npx'));
        expect(toggledSpec['args'], equals(<Object?>['mcp']));
        expect(toggledSpec['enabled'], isFalse);

        // Add new MCP -> sends source='custom' and spec_json (no config_json).
        await tester.tap(find.byKey(const Key('tools_add_mcp_btn')));
        await tester.pumpAndSettle();
        await tester.enterText(
          find.byKey(const Key('tools_asset_name_input')),
          'my-fs',
        );
        await tester.enterText(
          find.byKey(const Key('tools_asset_detail_input')),
          'npx -y @mcp/fs',
        );
        await tester.tap(find.byKey(const Key('tools_asset_save_btn')));
        await tester.pumpAndSettle();

        final _Bf527SpyCall addCall = rpc.calls.lastWhere(
          (_Bf527SpyCall c) =>
              c.method == 'acct.asset.upsert' && c.params['name'] == 'my-fs',
        );
        expect(addCall.params['kind'], equals('mcp'));
        expect(addCall.params['source'], equals('custom'));
        expect(addCall.params.containsKey('config_json'), isFalse);
        final Map<String, Object?> addedSpec =
            jsonDecode(addCall.params['spec_json']! as String)
                as Map<String, Object?>;
        expect(addedSpec['command'], equals('npx -y @mcp/fs'));
        expect(addedSpec['enabled'], isTrue);
      },
    );
  });
}

import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_worker_sheets.dart';
import 'package:botflow_portable/shared/proto/gen/wire.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/cluster_state.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/asr_settings_card.dart';
import 'package:botflow_portable/shared/widgets/drawer_subpages.dart';
import 'package:botflow_portable/shared/widgets/model_tier_selector_parts.dart';

class _QuotaMockRpc implements PortableRpcClient {
  _QuotaMockRpc({this.completer});

  Completer<Map<String, Object?>>? completer;
  int nodeListCalls = 0;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    if (method == 'dev.node.list') {
      nodeListCalls += 1;
      return <String, Object?>{'ok': true, 'nodes': <Object?>[]};
    }
    if (method == 'dev.cluster.status') {
      return <String, Object?>{'ok': true, 'primary_device_id': 'dev_desktop_win_01'};
    }
    if (method == 'acct.quota.probe' || method == 'acct.quota.get') {
      if (completer != null) return completer!.future;
      return <String, Object?>{
        'ok': true,
        'valid': true,
        'stale': false,
        'data_source': 'live',
        'vendor': params['vendor'] ?? 'agy',
        'buckets': <Object?>[
          <String, Object?>{
            'vendor_id': 'agy',
            'vendor_label': 'Antigravity',
            'window_label': '5h',
            'used_ratio': 0.25,
            'remaining_label': '75%',
            'reset_label': '2h',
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
  ) async =>
      <String, Object?>{'ok': true};
}

void main() {
  test('BF-669/BF-677: isNodeHarnessReady strictly checks live bot_cap and excludes managed_only', () {
    const ClusterNode desktopHost = ClusterNode(
      deviceId: 'dev_desktop_win_01',
      displayName: 'desktop-win-01',
      osLabel: 'Windows',
      nodeTier: 10,
      formFactor: DeviceFormFactor.desktop,
      online: true,
      rttMs: 2,
      botCap: 'harness_ready',
    );
    const ClusterNode linuxHost = ClusterNode(
      deviceId: 'dev_linux_host_01',
      displayName: 'linux-host-01',
      osLabel: 'Linux',
      nodeTier: 10,
      formFactor: DeviceFormFactor.desktop,
      online: true,
      rttMs: 4,
      botCap: 'managed_only',
      harnessCaps: <String, HarnessCapEntry>{
        'deepseek': HarnessCapEntry(enabled: true, version: 'api_key'),
      },
    );
    const ClusterNode legacyReady = ClusterNode(
      deviceId: 'dev_legacy',
      displayName: 'LegacyMac',
      osLabel: 'macOS',
      nodeTier: 10,
      formFactor: DeviceFormFactor.desktop,
      online: true,
      rttMs: 3,
      harnessCaps: <String, HarnessCapEntry>{
        'agy': HarnessCapEntry(enabled: true, version: '1.6.1'),
      },
    );

    expect(isNodeHarnessReady(desktopHost), isTrue);
    expect(isNodeHarnessReady(linuxHost), isFalse);
    expect(isNodeHarnessReady(legacyReady), isTrue);

    final ClusterState cluster = const ClusterState(
      clusterEpoch: 1,
      primaryDeviceId: 'dev_desktop_win_01',
      nodes: <ClusterNode>[desktopHost, linuxHost, legacyReady],
      managedByBot: <int, Set<String>>{},
      auditEntries: <CrossDeviceAuditEntry>[],
    );
    final List<String> eligibleIds =
        resolveEligibleQuotaNodes(cluster).map((ClusterNode n) => n.deviceId).toList();
    expect(eligibleIds, containsAll(<String>['dev_desktop_win_01', 'dev_legacy']));
    expect(eligibleIds, isNot(contains('dev_linux_host_01')));
  });

  testWidgets('BF-668: AsrSettingsCard renders external labels without cramped floating labelText on narrow width',
      (WidgetTester tester) async {
    await tester.pumpWidget(
      const ProviderScope(
        child: MaterialApp(
          home: Scaffold(
            body: SizedBox(
              width: 340,
              child: SingleChildScrollView(child: AsrSettingsCard()),
            ),
          ),
        ),
      ),
    );
    await tester.pumpAndSettle();
    expect(find.text('服务地址'), findsOneWidget);
    expect(find.text('模型名称'), findsOneWidget);
    expect(find.text('识别语言'), findsOneWidget);
    final TextField endpointField =
        tester.widget<TextField>(find.byKey(const Key('settings_asr_endpoint')));
    expect(endpointField.decoration?.labelText, isNull);
    expect(endpointField.decoration?.isDense, isNot(isTrue));
  });

  testWidgets('BF-669/BF-677: PhoneExecDeviceSheet and ModelExecDeviceAccordion exclude managed_only linux-host-01',
      (WidgetTester tester) async {
    const ClusterNode desktopHost = ClusterNode(
      deviceId: 'dev_desktop_win_01',
      displayName: 'desktop-win-01',
      osLabel: 'Windows',
      nodeTier: 10,
      formFactor: DeviceFormFactor.desktop,
      online: true,
      rttMs: 2,
      botCap: 'harness_ready',
      harnessCaps: <String, HarnessCapEntry>{'agy': HarnessCapEntry(enabled: true)},
    );
    const ClusterNode linuxHost = ClusterNode(
      deviceId: 'dev_linux_host_01',
      displayName: 'linux-host-01',
      osLabel: 'Linux',
      nodeTier: 10,
      formFactor: DeviceFormFactor.desktop,
      online: true,
      rttMs: 5,
      botCap: 'managed_only',
    );
    const BotItem bot = BotItem(
      id: 1,
      projId: 1,
      groupId: 1,
      name: '研发',
      roleTitle: 'Worker',
      vendorId: 'agy',
      modelId: 'gemini',
      permMode: 'default',
      execDeviceId: 'dev_desktop_win_01',
      bindEpoch: 1,
      accentColorValue: 0xFF007AFF,
    );

    await tester.pumpWidget(
      ProviderScope(
        overrides: <Override>[
          clusterProvider.overrideWith(
            (Ref ref) => ClusterNotifier(
              const ClusterState(
                clusterEpoch: 1,
                primaryDeviceId: 'dev_desktop_win_01',
                nodes: <ClusterNode>[desktopHost, linuxHost],
                managedByBot: <int, Set<String>>{},
                auditEntries: <CrossDeviceAuditEntry>[],
              ),
              rpc: _QuotaMockRpc(),
            ),
          ),
        ],
        child: MaterialApp(
          home: Scaffold(
            body: Column(
              children: <Widget>[
                const Expanded(child: PhoneExecDeviceSheet(bot: bot)),
                ModelExecDeviceAccordion(
                  isDark: false,
                  expanded: true,
                  switching: false,
                  activeVendorId: 'agy',
                  activeExecDeviceId: 'dev_desktop_win_01',
                  computers: const <ClusterNode>[desktopHost, linuxHost],
                  onToggleExpanded: () {},
                  onSelectExecDevice: (_) {},
                ),
              ],
            ),
          ),
        ),
      ),
    );
    await tester.pumpAndSettle();
    expect(find.byKey(const Key('exec_device_opt_dev_desktop_win_01')), findsOneWidget);
    expect(find.byKey(const Key('exec_device_opt_dev_linux_host_01')), findsNothing);
    expect(find.byKey(const Key('model_exec_device_opt_dev_desktop_win_01')), findsOneWidget);
    expect(find.byKey(const Key('model_exec_device_opt_dev_linux_host_01')), findsNothing);
  });

  test('BF-670: AccountNotifier tracks lastProbedAtMs, isStale, and continuous quotaRefreshing state',
      () async {
    final Completer<Map<String, Object?>> inflight = Completer<Map<String, Object?>>();
    final _QuotaMockRpc rpc = _QuotaMockRpc(completer: inflight);
    final AccountNotifier acct = AccountNotifier(const AccountState.empty(), rpc: rpc);

    final Future<void> pending = acct.refreshQuota(targetDeviceId: 'dev_desktop_win_01', force: true, vendors: <String>['agy']);
    expect(acct.state.quotaRefreshing, isTrue);

    inflight.complete(<String, Object?>{
      'ok': true,
      'valid': true,
      'stale': true,
      'data_source': 'estimated',
      'vendor': 'agy',
      'buckets': <Object?>[
        <String, Object?>{
          'vendor_id': 'agy',
          'vendor_label': 'Antigravity',
          'window_label': '5h',
          'used_ratio': 0.2,
          'remaining_label': '80%',
          'reset_label': '1h',
        },
      ],
    });
    await pending;
    expect(acct.state.quotaRefreshing, isFalse);
    expect(acct.state.isStale, isTrue);
    expect(acct.state.lastProbedAtMs, greaterThan(0));
    expect(formatQuotaUpdatedAgo(acct.state.lastProbedAtMs), equals('更新于刚刚'));
  });

  testWidgets('BF-664-MOBILE: UsageTrendSubView renders clickable bars and updates selected day summary',
      (WidgetTester tester) async {
    final ({List<UsageBucketSummary> buckets, List<UsageTrendPoint> points})? parsed =
        parseUsageRangeResponse(
      <String, Object?>{
        'ok': true,
        'daily_buckets': <Object?>[
          <String, Object?>{
            'date': '2026-12-20',
            'input_tokens': 1000,
            'output_tokens': 500,
            'cache_read_tokens': 200,
            'turns': 3,
            'cost_usd': 1.25,
          },
          <String, Object?>{
            'date': '2026-12-21',
            'input_tokens': 2000,
            'output_tokens': 800,
            'turns': 5,
            'cost_usd': 2.50,
          },
        ],
      },
      range: '7d',
      now: DateTime(2026, 12, 21),
    );
    expect(parsed, isNotNull);
    final UsageTrendPoint day20 = parsed!.points.firstWhere((UsageTrendPoint p) => p.date == '2026-12-20');
    expect(day20.inputTokens, equals(1000));
    expect(day20.turns, equals(3));

    await tester.pumpWidget(
      ProviderScope(
        overrides: <Override>[
          todosTasksProvider.overrideWith(
            (Ref ref) => TodosTasksNotifier(
              TodosTasksState(
                todos: const <ApprovalTodoItem>[],
                tasks: const <PortableTaskItem>[],
                schedules: const <PortableScheduleItem>[],
                vaultItems: const <VaultMetadataItem>[],
                usageBuckets: const <UsageBucketSummary>[],
                selectedUsageRange: '7d',
                usageTrendByRange: <String, List<UsageTrendPoint>>{'7d': parsed.points},
              ),
              rpc: _QuotaMockRpc(),
            ),
          ),
        ],
        child: const MaterialApp(home: Scaffold(body: UsageTrendSubView())),
      ),
    );
    await tester.pumpAndSettle();
    expect(find.byKey(const Key('usage_selected_day_summary')), findsOneWidget);
    expect(find.text('2026-12-21'), findsOneWidget);

    await tester.tap(find.byKey(const Key('usage_bar_2026-12-20')));
    await tester.pumpAndSettle();
    expect(find.text('2026-12-20'), findsOneWidget);
    expect(find.textContaining('3 轮'), findsOneWidget);
  });
}

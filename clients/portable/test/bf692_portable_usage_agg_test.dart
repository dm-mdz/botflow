import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/widgets/drawer_subpages.dart';
import 'support/test_fixtures.dart';

class _ScriptedUsageRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  Future<Map<String, Object?>> Function(Map<String, Object?> params)? onUsage;

  @override
  Future<Map<String, Object?>> call(String method, Map<String, Object?> params, {int? linkId}) async {
    calls.add(<String, Object?>{'method': method, 'linkId': linkId, 'params': Map<String, Object?>.from(params)});
    if (method == 'acct.usage.query' && onUsage != null) return onUsage!(params);
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(int linkId, String method, Map<String, Object?> params) async =>
      <String, Object?>{'ok': true};
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-692 + B1-NEW-07 + SWEEP-MOB-02: Portable SQL usage agg & KPI isolation', () {
    test('parseUsageRangeResponse consumes SQL by_vendor/daily_buckets incl. cache tokens & authoritative 0-row empty', () {
      final DateTime now = DateTime(2026, 12, 21, 14, 30);

      // Pure by_vendor + daily_buckets payload (no summary/turns keys) must NOT return null.
      final sqlOnly = parseUsageRangeResponse(
        <String, Object?>{
          'by_vendor': <Object?>[
            <String, Object?>{
              'vendor': 'claude', 'turns': 1200, 'input_tokens': 20000000, 'output_tokens': 12070227,
              'cache_read_tokens': 772000000, 'cache_creation_tokens': 489528, 'reasoning_tokens': 0, 'cost_usd': 48.2,
            },
            <String, Object?>{
              'vendor': 'codex', 'turns': 300, 'input_tokens': 500000, 'output_tokens': 200000,
              'cache_read_tokens': 100000, 'cache_write_tokens': 50000, 'reasoning_tokens': 25000, 'cost_usd': 4.1,
            },
          ],
          'daily_buckets': <Object?>[
            <String, Object?>{
              'date': '2026-12-20', 'turns': 800, 'input_tokens': 10000000, 'output_tokens': 5000000,
              'cache_read_tokens': 400000000, 'cache_creation_tokens': 200000, 'reasoning_tokens': 0, 'cost_usd': 25.0,
            },
            <String, Object?>{
              'date': '2026-12-21', 'turns': 700, 'input_tokens': 10500000, 'output_tokens': 7270227,
              'cache_read_tokens': 372100000, 'cache_creation_tokens': 339528, 'reasoning_tokens': 25000, 'cost_usd': 27.3,
            },
          ],
        },
        range: '7d',
        now: now,
      );
      expect(sqlOnly, isNotNull);
      expect(sqlOnly!.buckets.length, equals(2));
      expect(sqlOnly.buckets.first.vendorLabel, equals('claude'));
      expect(sqlOnly.buckets.first.cacheReadTokens, equals(772000000));
      expect(sqlOnly.buckets.first.totalTokens, equals(804559755));
      expect(sqlOnly.buckets[1].totalTokens, equals(875000));
      expect(sqlOnly.points.length, equals(7));
      expect(sqlOnly.points.last.label, equals('12-21'));
      expect(sqlOnly.points.last.tokens, equals(390234755));
      expect(sqlOnly.points.first.tokens, equals(0));

      // Authoritative 0-row summary must NOT fall back to stale turns[].
      final emptyAuth = parseUsageRangeResponse(
        <String, Object?>{
          'summary': <String, Object?>{
            'row_count': 0, 'input_tokens': 0, 'output_tokens': 0, 'cache_read_tokens': 0,
            'cache_creation_tokens': 0, 'reasoning_tokens': 0, 'cost_usd': 0.0,
          },
          'turns': <Object?>[
            <String, Object?>{'vendor': 'stale_mock', 'input_tokens': 9999, 'output_tokens': 1111, 'cost_usd': 1.5},
          ],
        },
        range: '1d',
        now: now,
      );
      expect(emptyAuth, isNotNull);
      expect(emptyAuth!.buckets, isEmpty);
      expect(emptyAuth.points, isEmpty);
    });

    test('selectUsageRange isolates todayUsageBuckets from 7d/30d switches and drops stale out-of-order responses', () async {
      final _ScriptedUsageRpc rpc = _ScriptedUsageRpc();
      final TodosTasksNotifier notifier = TodosTasksNotifier(const TodosTasksState.empty(), rpc: rpc);
      final DateTime now = DateTime(2026, 12, 21, 10, 0);

      rpc.onUsage = (_) async => <String, Object?>{
            'by_vendor': <Object?>[
              <String, Object?>{'vendor': 'claude', 'input_tokens': 3000, 'output_tokens': 2000, 'cache_read_tokens': 10000, 'cost_usd': 0.25},
            ],
            'daily_buckets': <Object?>[
              <String, Object?>{'date': '2026-12-21', 'input_tokens': 3000, 'output_tokens': 2000, 'cache_read_tokens': 10000, 'cost_usd': 0.25},
            ],
          };
      await notifier.selectUsageRange('1d', now: now);
      expect(notifier.state.totalTodayTokens, equals(15000));
      expect(
        rpc.calls.last['params'],
        equals(<String, Object?>{
          'since_ms': computeUsageSinceMsForRange('1d', now: now),
          'tz_offset_min': computeLocalTzOffsetMin(now: now),
        }),
      );

      final Completer<Map<String, Object?>> slow7d = Completer<Map<String, Object?>>();
      int callIdx = 0;
      rpc.onUsage = (_) {
        callIdx += 1;
        if (callIdx == 1) return slow7d.future;
        return Future<Map<String, Object?>>.value(<String, Object?>{
          'by_vendor': <Object?>[
            <String, Object?>{'vendor': 'codex', 'input_tokens': 90000, 'output_tokens': 10000, 'cache_read_tokens': 400000, 'cost_usd': 9.0},
          ],
          'daily_buckets': <Object?>[
            <String, Object?>{'date': '2026-12-21', 'input_tokens': 90000, 'output_tokens': 10000, 'cache_read_tokens': 400000, 'cost_usd': 9.0},
          ],
        });
      };

      final Future<void> f7d = notifier.selectUsageRange('7d', now: now);
      final Future<void> f30d = notifier.selectUsageRange('30d', now: now);
      await f30d;
      slow7d.complete(<String, Object?>{
        'by_vendor': <Object?>[<String, Object?>{'vendor': 'stale_7d', 'input_tokens': 1, 'output_tokens': 1, 'cost_usd': 0.01}],
        'daily_buckets': <Object?>[],
      });
      await f7d;

      expect(notifier.state.selectedUsageRange, equals('30d'));
      expect(notifier.state.usageBuckets.first.vendorLabel, equals('codex'));
      expect(notifier.state.totalTodayTokens, equals(15000));
    });

    testWidgets('UsageTrendSubView auto-loads once on empty trend without loop, scrolls 30d with 0 overflow, and shows dynamic titles', (WidgetTester tester) async {
      final _ScriptedUsageRpc rpc = _ScriptedUsageRpc();
      rpc.onUsage = (_) async => <String, Object?>{
            'summary': <String, Object?>{'row_count': 0, 'cost_usd': 0.0},
            'by_vendor': <Object?>[],
            'daily_buckets': <Object?>[],
          };

      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          ...buildTestFixtureOverrides(rpcClient: rpc),
          todosTasksProvider.overrideWith((Ref ref) => TodosTasksNotifier(const TodosTasksState.empty(), rpc: rpc)),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(home: Scaffold(body: UsageTrendSubView())),
        ),
      );
      await tester.pumpAndSettle();

      expect(rpc.calls.where((Map<String, Object?> c) => c['method'] == 'acct.usage.query').length, equals(1));
      expect(find.text('近 7 天 Token 消耗趋势'), findsOneWidget);
      expect(find.text('厂商近 7 天 Token 用量（含缓存）'), findsOneWidget);

      final DateTime now = DateTime.now();
      final String todayIso = '${now.year}-${now.month.toString().padLeft(2, '0')}-${now.day.toString().padLeft(2, '0')}';
      rpc.onUsage = (_) async => <String, Object?>{
            'by_vendor': <Object?>[
              <String, Object?>{'vendor': 'claude', 'input_tokens': 1000, 'output_tokens': 500, 'cache_read_tokens': 8500, 'cost_usd': 1.25},
            ],
            'daily_buckets': <Object?>[
              <String, Object?>{'date': todayIso, 'input_tokens': 1000, 'output_tokens': 500, 'cache_read_tokens': 8500, 'cost_usd': 1.25},
            ],
          };
      await tester.tap(find.text('30 天'));
      await tester.pumpAndSettle();

      expect(find.text('近 30 天 Token 消耗趋势'), findsOneWidget);
      expect(find.text('厂商近 30 天 Token 用量（含缓存）'), findsOneWidget);
      expect(find.byKey(const Key('usage_trend_hscroll')), findsOneWidget);
      expect(find.textContaining('缓存读 8500'), findsOneWidget);
      expect(tester.takeException(), isNull);
    });
  });
}

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/primary_session_hydrator.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/composer_model_popover.dart';
import 'package:botflow_portable/shared/widgets/drawer_subpages.dart';
import 'package:botflow_portable/shared/widgets/quota_usage_popover.dart';

import 'support/test_fixtures.dart';

class _LegacyDualPoolQuotaRpc implements PortableRpcClient {
  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    return <String, Object?>{
      'ok': true,
      'buckets': <Map<String, Object?>>[
        <String, Object?>{
          'vendor_id': 'agy',
          'vendor_label': 'Antigravity',
          'group_label': 'Gemini',
          'window_label': '7d',
          'used_ratio': 0.12,
          'remaining_label': '剩余 88%',
          'reset_label': '4天2小时后重置',
        },
        <String, Object?>{
          'vendor_id': 'agy',
          'vendor_label': 'Antigravity',
          'group_label': 'Gemini',
          'window_label': '5h',
          'used_ratio': 0.48,
          'remaining_label': '剩余 52%',
          'reset_label': '3:45 后重置',
        },
        <String, Object?>{
          'vendor_id': 'agy',
          'vendor_label': 'Antigravity',
          'group_label': 'Claude/GPT',
          'window_label': '7d',
          'used_ratio': 0.0,
          'remaining_label': '满额',
          'reset_label': '满额',
        },
        <String, Object?>{
          'vendor_id': 'agy',
          'vendor_label': 'Antigravity',
          'group_label': 'Claude/GPT',
          'window_label': '5h',
          'used_ratio': 0.0,
          'remaining_label': '满额',
          'reset_label': '满额',
        },
      ],
    };
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      const <String, Object?>{'ok': true};
}

void main() {
  final DateTime fixedNow = DateTime.utc(2026, 12, 25, 10, 0, 0);
  final int nowMs = fixedNow.millisecondsSinceEpoch;
  final int reset4d2hMs =
      fixedNow.add(const Duration(days: 4, hours: 2)).millisecondsSinceEpoch;
  final int reset3h45mMs =
      fixedNow.add(const Duration(hours: 3, minutes: 45)).millisecondsSinceEpoch;
  final int reset2d5hMs =
      fixedNow.add(const Duration(days: 2, hours: 5)).millisecondsSinceEpoch;
  final int stalePastMs =
      fixedNow.subtract(const Duration(hours: 3)).millisecondsSinceEpoch;

  Map<String, Object?> buildDualPoolAgyPayload({required bool claudeFirst}) {
    final List<Map<String, Object?>> geminiRows = <Map<String, Object?>>[
      <String, Object?>{
        'group': 'Gemini models',
        'window': '7d',
        'remaining_ratio': 0.88,
        'reset_ms': reset4d2hMs,
      },
      <String, Object?>{
        'group': 'Gemini models',
        'window': '5h',
        'remaining_ratio': 0.52,
        'reset_ms': reset3h45mMs,
      },
    ];
    final List<Map<String, Object?>> claudeRows = <Map<String, Object?>>[
      <String, Object?>{
        'group': 'Claude and GPT models',
        'window': '7d',
        'remaining_ratio': 1.0,
        'reset_ms': 0,
      },
      <String, Object?>{
        'group': 'Claude and GPT models',
        'window': '5h',
        'remaining_ratio': 1.0,
        'reset_ms': 0,
      },
    ];
    return <String, Object?>{
      'ok': true,
      'valid': true,
      'vendor': 'agy',
      'remaining_ratio': 0.52,
      'buckets': claudeFirst
          ? <Map<String, Object?>>[...claudeRows, ...geminiRows]
          : <Map<String, Object?>>[...geminiRows, ...claudeRows],
    };
  }

  group('BF-741: AGY dual-pool parsing, relative reset & dedup', () {
    test(
      'parseQuotaBuckets hydrates groupLabel & sorts Gemini primary before Claude/GPT regardless of arrival order',
      () {
        for (final bool claudeFirst in <bool>[false, true]) {
          final List<QuotaBucketItem> buckets =
              CoreHydrationMapper.parseQuotaBuckets(
            buildDualPoolAgyPayload(claudeFirst: claudeFirst),
            now: fixedNow,
          );
          expect(buckets.length, equals(4));
          expect(buckets[0].groupLabel, equals('Gemini'));
          expect(buckets[0].windowLabel, equals('7d'));
          expect(buckets[0].remainingLabel, equals('剩余 88%'));
          expect(buckets[0].resetLabel, equals('4天2小时后重置'));

          expect(buckets[1].groupLabel, equals('Gemini'));
          expect(buckets[1].windowLabel, equals('5h'));
          expect(buckets[1].remainingLabel, equals('剩余 52%'));
          expect(buckets[1].resetLabel, equals('3:45 后重置'));

          expect(buckets[2].groupLabel, equals('Claude/GPT'));
          expect(buckets[2].windowLabel, equals('7d'));
          expect(buckets[2].remainingLabel, equals('满额'));
          expect(buckets[2].resetLabel, equals('满额'));

          expect(buckets[3].groupLabel, equals('Claude/GPT'));
          expect(buckets[3].windowLabel, equals('5h'));
          expect(buckets[3].remainingLabel, equals('满额'));
          expect(buckets[3].resetLabel, equals('满额'));
        }
      },
    );

    test(
      'formatResetLabel handles missing reset (<100% vs full), stale 7d/5h before weekday, and relative X天Y小时后重置',
      () {
        // Missing reset (resetMs <= 0)
        expect(
          CoreHydrationMapper.formatResetLabel(
            window: '7d',
            resetMs: 0,
            remainingRatio: 1.0,
            now: fixedNow,
          ),
          equals('满额'),
        );
        expect(
          CoreHydrationMapper.formatResetLabel(
            window: '5h',
            resetMs: 0,
            remainingRatio: 0.995,
            now: fixedNow,
          ),
          equals('满额'),
        );
        expect(
          CoreHydrationMapper.formatResetLabel(
            window: '7d',
            resetMs: 0,
            remainingRatio: 0.88,
            now: fixedNow,
          ),
          equals('按周期刷新'),
        );
        expect(
          CoreHydrationMapper.formatResetLabel(
            window: '5h',
            resetMs: -1,
            remainingRatio: 0.52,
            now: fixedNow,
          ),
          equals('按周期刷新'),
        );

        // Stale timestamps checked BEFORE 7d/24h (never show past weekday)
        final String stale7d = CoreHydrationMapper.formatResetLabel(
          window: '7d',
          resetMs: stalePastMs,
          remainingRatio: 0.52,
          now: fixedNow,
        );
        expect(stale7d, equals('即将重置'));
        expect(stale7d, isNot(contains('周')));

        expect(
          CoreHydrationMapper.formatResetLabel(
            window: '5h',
            resetMs: nowMs - 60000,
            remainingRatio: 0.40,
            now: fixedNow,
          ),
          equals('即将重置'),
        );
        expect(
          CoreHydrationMapper.formatResetLabel(
            window: '7d',
            resetMs: stalePastMs,
            remainingRatio: 1.0,
            now: fixedNow,
          ),
          equals('满额'),
        );

        // Relative >= 24h and < 24h countdown
        expect(
          CoreHydrationMapper.formatResetLabel(
            window: '7d',
            resetMs: reset4d2hMs,
            remainingRatio: 0.88,
            now: fixedNow,
          ),
          equals('4天2小时后重置'),
        );
        expect(
          CoreHydrationMapper.formatResetLabel(
            window: '7d',
            resetMs: fixedNow.add(const Duration(days: 2)).millisecondsSinceEpoch,
            remainingRatio: 0.75,
            now: fixedNow,
          ),
          equals('2天后重置'),
        );
        expect(
          CoreHydrationMapper.formatResetLabel(
            window: '5h',
            resetMs: reset3h45mMs,
            remainingRatio: 0.52,
            now: fixedNow,
          ),
          equals('3:45 后重置'),
        );
      },
    );

    test(
      'parseQuotaBuckets maps missing reset with pct<100% to 按周期刷新 and stale 7d to 即将重置',
      () {
        final List<QuotaBucketItem> buckets =
            CoreHydrationMapper.parseQuotaBuckets(
          <String, Object?>{
            'ok': true,
            'valid': true,
            'vendor': 'agy',
            'buckets': <Map<String, Object?>>[
              <String, Object?>{
                'group': 'Gemini models',
                'window': '7d',
                'remaining_ratio': 0.70,
                'reset_ms': 0,
              },
              <String, Object?>{
                'group': 'Gemini models',
                'window': '5h',
                'remaining_ratio': 0.45,
                'reset_ms': stalePastMs,
              },
            ],
          },
          now: fixedNow,
        );
        expect(buckets[0].remainingLabel, equals('剩余 70%'));
        expect(buckets[0].resetLabel, equals('按周期刷新'));
        expect(buckets[1].remainingLabel, equals('剩余 45%'));
        expect(buckets[1].resetLabel, equals('即将重置'));
      },
    );

    test(
      'quotaBarWidgetKey keeps legacy empty-group keys and disambiguates dual-pool keys',
      () {
        const QuotaBucketItem legacy = QuotaBucketItem(
          vendorId: 'claude',
          vendorLabel: 'Claude',
          windowLabel: '5h',
          usedRatio: 0.2,
          remainingLabel: '剩余 80%',
          resetLabel: '2:00 后重置',
        );
        const QuotaBucketItem gem = QuotaBucketItem(
          vendorId: 'agy',
          vendorLabel: 'Antigravity',
          windowLabel: '7d',
          usedRatio: 0.12,
          remainingLabel: '剩余 88%',
          resetLabel: '4天2小时后重置',
          groupLabel: 'Gemini',
        );
        const QuotaBucketItem claude = QuotaBucketItem(
          vendorId: 'agy',
          vendorLabel: 'Antigravity',
          windowLabel: '7d',
          usedRatio: 0.0,
          remainingLabel: '满额',
          resetLabel: '满额',
          groupLabel: 'Claude/GPT',
        );
        expect(quotaBarWidgetKey(legacy), equals('quota_bar_claude_5h'));
        expect(quotaBarWidgetKey(gem), equals('quota_bar_agy_Gemini_7d'));
        expect(
          quotaBarWidgetKey(claude),
          equals('quota_bar_agy_Claude/GPT_7d'),
        );
      },
    );

    test(
      'AccountNotifier.refreshQuota legacy dedup keeps both Gemini and Claude/GPT pools with identical window labels',
      () async {
        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: _LegacyDualPoolQuotaRpc(),
          ),
        );
        addTearDown(container.dispose);

        await container
            .read(accountProvider.notifier)
            .refreshQuota(vendors: const <String>['agy', 'codex']);
        final List<QuotaBucketItem> buckets =
            container.read(accountProvider).quotaBuckets;
        expect(buckets.length, equals(4));
        expect(
          buckets.where((QuotaBucketItem b) => b.groupLabel == 'Gemini').length,
          equals(2),
        );
        expect(
          buckets
              .where((QuotaBucketItem b) => b.groupLabel == 'Claude/GPT')
              .length,
          equals(2),
        );
      },
    );
  });

  group('BF-741: QuotaAccordionCard & QuotaUsagePopover dual-pool hierarchy', () {
    testWidgets(
      'QuotaAccordionCard groups AGY into Gemini first and Claude/GPT second with identical 4-seg 6px format (BF-758)',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(360, 780);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final List<QuotaBucketItem> parsed =
            CoreHydrationMapper.parseQuotaBuckets(
          buildDualPoolAgyPayload(claudeFirst: true),
          now: fixedNow,
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              accountProvider.overrideWith((Ref ref) {
                return AccountNotifier(
                  AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: const <LanDiscoveredPeer>[],
                    quotaBuckets: parsed,
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                );
              }),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.dark),
              home: const Scaffold(
                body: SingleChildScrollView(
                  padding: EdgeInsets.symmetric(horizontal: 12),
                  child: QuotaAccordionCard(),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        await tester.tap(find.byKey(const Key('quota_accordion_toggle')));
        await tester.pumpAndSettle();
        expect(tester.takeException(), isNull);

        expect(find.text('Antigravity'), findsOneWidget);
        expect(find.text('Antigravity · 7d'), findsNothing);
        expect(find.text('Gemini'), findsOneWidget);
        expect(find.text('Claude/GPT'), findsOneWidget);
        expect(find.text('剩余 88% · 4天2小时后重置'), findsOneWidget);
        expect(find.text('剩余 52% · 3:45 后重置'), findsOneWidget);
        expect(find.text('满额'), findsNWidgets(2));

        final Offset gemPos =
            tester.getTopLeft(find.byKey(const Key('quota_pool_agy_Gemini')));
        final Offset claudePos = tester
            .getTopLeft(find.byKey(const Key('quota_pool_agy_Claude/GPT')));
        expect(gemPos.dy, lessThan(claudePos.dy));

        final BfSegmentedProgressBar gem7d =
            tester.widget<BfSegmentedProgressBar>(
          find.byKey(const Key('quota_bar_agy_Gemini_7d')),
        );
        final BfSegmentedProgressBar gem5h =
            tester.widget<BfSegmentedProgressBar>(
          find.byKey(const Key('quota_bar_agy_Gemini_5h')),
        );
        final BfSegmentedProgressBar cl7d =
            tester.widget<BfSegmentedProgressBar>(
          find.byKey(const Key('quota_bar_agy_Claude/GPT_7d')),
        );
        final BfSegmentedProgressBar cl5h =
            tester.widget<BfSegmentedProgressBar>(
          find.byKey(const Key('quota_bar_agy_Claude/GPT_5h')),
        );
        final Text gemHeader = tester.widget<Text>(find.text('Gemini'));
        final Text clHeader = tester.widget<Text>(find.text('Claude/GPT'));
        expect(gemHeader.style?.fontSize, equals(11.5));
        expect(clHeader.style?.fontSize, equals(11.5));
        expect(gemHeader.style?.fontWeight, equals(FontWeight.w600));
        expect(clHeader.style?.fontWeight, equals(FontWeight.w600));
        expect(clHeader.style?.color, equals(gemHeader.style?.color));
        expect(gem7d.segments, equals(4));
        expect(gem7d.height, equals(6.0));
        expect(gem7d.gap, equals(4.0));
        expect(gem5h.segments, equals(4));
        expect(gem5h.height, equals(6.0));
        expect(cl7d.segments, equals(4));
        expect(cl7d.height, equals(6.0));
        expect(cl7d.gap, equals(4.0));
        expect(cl5h.segments, equals(4));
        expect(cl5h.height, equals(6.0));
        expect(
          tester.getSize(find.byKey(const Key('quota_bar_agy_Claude/GPT_7d'))).width,
          closeTo(tester.getSize(find.byKey(const Key('quota_bar_agy_Gemini_7d'))).width, 0.5),
        );
      },
    );

    testWidgets(
      'QuotaUsagePopover renders 268px dual-pool AGY with unique keys and inline Claude/GPT % + reset',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(900, 700);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final List<QuotaBucketItem> buckets =
            CoreHydrationMapper.parseQuotaBuckets(
          <String, Object?>{
            'ok': true,
            'valid': true,
            'vendor': 'agy',
            'buckets': <Map<String, Object?>>[
              <String, Object?>{
                'group': 'Claude and GPT models',
                'window': '7d',
                'remaining_ratio': 0.72,
                'reset_ms': reset2d5hMs,
              },
              <String, Object?>{
                'group': 'Claude and GPT models',
                'window': '5h',
                'remaining_ratio': 1.0,
                'reset_ms': 0,
              },
              <String, Object?>{
                'group': 'Gemini models',
                'window': '7d',
                'remaining_ratio': 0.88,
                'reset_ms': reset4d2hMs,
              },
              <String, Object?>{
                'group': 'Gemini models',
                'window': '5h',
                'remaining_ratio': 0.52,
                'reset_ms': reset3h45mMs,
              },
            ],
          },
          now: fixedNow,
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              accountProvider.overrideWith((Ref ref) {
                return AccountNotifier(
                  AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: const <LanDiscoveredPeer>[],
                    quotaBuckets: buckets,
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                );
              }),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Builder(
                  builder: (BuildContext ctx) => Align(
                    alignment: Alignment.bottomLeft,
                    child: TextButton(
                      key: const Key('open_bf741_popover_btn'),
                      onPressed: () => QuotaUsagePopover.show(ctx),
                      child: const Text('打开'),
                    ),
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        await tester.tap(find.byKey(const Key('open_bf741_popover_btn')));
        await tester.pumpAndSettle();
        expect(tester.takeException(), isNull);

        expect(
          tester.getSize(find.byKey(const Key('quota_usage_popover'))).width,
          equals(QuotaUsagePopover.popoverWidth),
        );
        expect(find.byKey(const Key('quota_bar_agy_Gemini_7d')), findsOneWidget);
        expect(find.byKey(const Key('quota_bar_agy_Gemini_5h')), findsOneWidget);
        expect(
          find.byKey(const Key('quota_bar_agy_Claude/GPT_7d')),
          findsOneWidget,
        );
        expect(
          find.byKey(const Key('quota_bar_agy_Claude/GPT_5h')),
          findsOneWidget,
        );
        expect(find.text('剩余 72% · 2天5小时后重置'), findsOneWidget);

        final BfSegmentedProgressBar gemBar =
            tester.widget<BfSegmentedProgressBar>(
          find.byKey(const Key('quota_bar_agy_Gemini_7d')),
        );
        final BfSegmentedProgressBar clBar =
            tester.widget<BfSegmentedProgressBar>(
          find.byKey(const Key('quota_bar_agy_Claude/GPT_7d')),
        );
        expect(gemBar.segments, equals(4));
        expect(gemBar.height, equals(6.0));
        expect(gemBar.gap, equals(4.0));
        expect(clBar.segments, equals(4));
        expect(clBar.height, equals(6.0));
        expect(clBar.gap, equals(4.0));
        expect(
          tester.getSize(find.byKey(const Key('quota_bar_agy_Claude/GPT_7d'))).width,
          closeTo(tester.getSize(find.byKey(const Key('quota_bar_agy_Gemini_7d'))).width, 0.5),
        );
      },
    );

    testWidgets(
      'ComposerModelPopover aligns Antigravity summary badge strictly to Gemini primary pool min (ignores 0% Claude/GPT)',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(420, 820);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        const List<QuotaBucketItem> dualBuckets = <QuotaBucketItem>[
          QuotaBucketItem(
            vendorId: 'agy',
            vendorLabel: 'Antigravity',
            windowLabel: '5h',
            usedRatio: 1.0,
            remainingLabel: '剩余 0%',
            resetLabel: '1:00 后重置',
            groupLabel: 'Claude/GPT',
          ),
          QuotaBucketItem(
            vendorId: 'agy',
            vendorLabel: 'Antigravity',
            windowLabel: '7d',
            usedRatio: 0.12,
            remainingLabel: '剩余 88%',
            resetLabel: '4天2小时后重置',
            groupLabel: 'Gemini',
          ),
          QuotaBucketItem(
            vendorId: 'agy',
            vendorLabel: 'Antigravity',
            windowLabel: '5h',
            usedRatio: 0.48,
            remainingLabel: '剩余 52%',
            resetLabel: '3:45 后重置',
            groupLabel: 'Gemini',
          ),
        ];

        expect(
          formatVendorQuotaSummaryBadge('agy', dualBuckets),
          equals('剩余 52%'),
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              accountProvider.overrideWith((Ref ref) {
                return AccountNotifier(
                  const AccountState(
                    accountName: 'demo_user',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    quotaBuckets: dualBuckets,
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                );
              }),
            ],
          ),
        );
        addTearDown(container.dispose);

        final BotItem bot = container.read(workspaceProvider).bots.first;
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.dark),
              home: Scaffold(
                body: SizedBox(
                  width: 340,
                  child: ComposerModelPopover(bot: bot),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        expect(find.text('剩余 52%'), findsOneWidget);
        expect(find.text('剩余 0%'), findsNothing);
        expect(find.text('剩余 88%'), findsNothing);
      },
    );

    testWidgets(
      'R2 P1.2: Dual-pool layout is strictly scoped to agy; Codex keeps baseline side-by-side 2-seg popover & baseline accordion rows even with group labels',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(900, 720);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final List<QuotaBucketItem> mixed = <QuotaBucketItem>[
          ...CoreHydrationMapper.parseQuotaBuckets(
            buildDualPoolAgyPayload(claudeFirst: false),
            now: fixedNow,
          ),
          const QuotaBucketItem(
            vendorId: 'codex', vendorLabel: 'OpenAI Codex', windowLabel: '5h',
            usedRatio: 0.20, remainingLabel: '剩余 80%', resetLabel: '3:10 后重置',
            groupLabel: 'Codex Primary',
          ),
          const QuotaBucketItem(
            vendorId: 'codex', vendorLabel: 'OpenAI Codex', windowLabel: '7d',
            usedRatio: 0.35, remainingLabel: '剩余 65%', resetLabel: '5天1小时后重置',
            groupLabel: 'Codex Weekly',
          ),
        ];

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              accountProvider.overrideWith((Ref ref) => AccountNotifier(
                AccountState(
                  accountName: 'demo_user', avatarJson: '', enrolled: true,
                  primaryHost: '127.0.0.1', primaryPort: 41689,
                  lanPeers: const <LanDiscoveredPeer>[], quotaBuckets: mixed,
                ),
                rpc: ref.read(primaryConnectorProvider),
              )),
            ],
          ),
        );
        addTearDown(container.dispose);

        // 1) QuotaUsagePopover: Codex keeps side-by-side 2-seg bars; AGY keeps dual-pool.
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Builder(
                  builder: (BuildContext ctx) => Align(
                    alignment: Alignment.bottomLeft,
                    child: TextButton(
                      key: const Key('open_r2_p12_popover_btn'),
                      onPressed: () => QuotaUsagePopover.show(ctx),
                      child: const Text('打开配额'),
                    ),
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();
        await tester.tap(find.byKey(const Key('open_r2_p12_popover_btn')));
        await tester.pumpAndSettle();
        expect(tester.takeException(), isNull);

        final Finder c5 = find.byKey(const Key('quota_bar_codex_Codex Primary_5h'));
        final Finder c7 = find.byKey(const Key('quota_bar_codex_Codex Weekly_7d'));
        expect(c5, findsOneWidget);
        expect(c7, findsOneWidget);
        expect(find.text('Codex Primary'), findsNothing);
        expect(find.text('Codex Weekly'), findsNothing);
        expect(tester.widget<BfSegmentedProgressBar>(c5).segments, equals(2));
        expect(tester.widget<BfSegmentedProgressBar>(c7).segments, equals(2));
        expect(tester.getTopLeft(c5).dy, closeTo(tester.getTopLeft(c7).dy, 1.0));
        expect(tester.getTopLeft(c5).dx, lessThan(tester.getTopLeft(c7).dx));
        expect(tester.widget<BfSegmentedProgressBar>(find.byKey(const Key('quota_bar_agy_Gemini_7d'))).segments, equals(4));
        expect(tester.widget<BfSegmentedProgressBar>(find.byKey(const Key('quota_bar_agy_Claude/GPT_7d'))).segments, equals(4));
        expect(tester.widget<BfSegmentedProgressBar>(find.byKey(const Key('quota_bar_agy_Claude/GPT_7d'))).height, equals(6.0));

        // Dismiss popover before mounting QuotaAccordionCard on a fresh MaterialApp.
        await tester.tapAt(const Offset(800, 100));
        await tester.pumpAndSettle();

        // 2) QuotaAccordionCard: Codex keeps baseline rows ('OpenAI Codex · 5h/7d').
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              key: const ValueKey<String>('r2_p12_accordion_app'),
              theme: buildBotFlowTheme(Brightness.dark),
              home: const Scaffold(body: SingleChildScrollView(child: QuotaAccordionCard())),
            ),
          ),
        );
        await tester.pumpAndSettle();
        await tester.tap(find.byKey(const Key('quota_accordion_toggle')));
        await tester.pumpAndSettle();
        expect(tester.takeException(), isNull);

        expect(find.text('OpenAI Codex · 5h'), findsOneWidget);
        expect(find.text('OpenAI Codex · 7d'), findsOneWidget);
        expect(find.text('Codex Primary'), findsNothing);
        expect(find.text('Gemini'), findsOneWidget);
        expect(find.text('Claude/GPT'), findsOneWidget);
      },
    );
  });
}

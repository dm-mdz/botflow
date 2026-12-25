import 'dart:async';
import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/todos_tasks_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';

/// Usage & real daily budget statistics subpage (`BF-702` + `BF-717`):
/// - Watches ONLY `usageProvider` (+ project/bot names from `workspaceProvider`)
/// - Real `4876 acct.budget.get` progress bar (enabled / disabled / RPC error + retry; zero fake `$20`/`cost*2`)
/// - `1d` (24h hourly from `turns[]` when present) / `7d` / `30d` bar chart w/ compact bar-top labels
/// - 4-tab leaderboard (`按平台` / `按项目` / `按 Bot` / `按模型`) w/ `基于最近 500 轮明细` badge when sampled
/// - Expandable SQL daily breakdown rows, zero Emoji (`BfLinearIcon` only).
class UsageTrendSubView extends ConsumerStatefulWidget {
  const UsageTrendSubView({super.key});

  @override
  ConsumerState<UsageTrendSubView> createState() => _UsageTrendSubViewState();
}

class _UsageTrendSubViewState extends ConsumerState<UsageTrendSubView> {
  bool _didAutoLoad = false;
  String? _selectedKey;
  String _rankDim = 'vendor';
  bool _dailyRowsExpanded = false;

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addPostFrameCallback((_) {
      if (!mounted || _didAutoLoad) return;
      _didAutoLoad = true;
      final UsageState cur = ref.read(usageProvider);
      if (cur.activeUsageTrend.isEmpty && cur.usageError == null) {
        final int projId = ref.read(workspaceProvider).selectedProjectId;
        unawaited(
          ref.read(usageProvider.notifier).selectUsageRange(cur.selectedUsageRange, projId: projId),
        );
      }
    });
  }

  String _vendorHeaderTitle(String range) => range == '1d'
      ? '厂商今日 Token 用量（含缓存）'
      : (range == '30d' ? '厂商近 30 天 Token 用量（含缓存）' : '厂商近 7 天 Token 用量（含缓存）');

  String _chartTitle(String range) => range == '1d'
      ? '今日 Token 消耗趋势'
      : (range == '30d' ? '近 30 天 Token 消耗趋势' : '近 7 天 Token 消耗趋势');

  Widget _buildBarColumn(UsageTrendPoint p, int maxTokens, Color secondaryFg, bool selected) {
    final double hFactor = p.tokens > 0 ? (p.tokens / maxTokens).clamp(0.08, 1.0) : 0.04;
    final String topLabel = p.tokens > 0
        ? formatCompactTokens(p.tokens)
        : (p.costUsd > 0 ? '\$${p.costUsd.toStringAsFixed(1)}' : '0');
    return GestureDetector(
      key: Key('usage_bar_${p.selectionKey}'),
      behavior: HitTestBehavior.opaque,
      onTap: () => setState(() => _selectedKey = p.selectionKey),
      child: Padding(
        padding: const EdgeInsets.symmetric(horizontal: 3),
        child: Column(
          mainAxisAlignment: MainAxisAlignment.end,
          children: <Widget>[
            Text(
              topLabel,
              maxLines: 1,
              overflow: TextOverflow.ellipsis,
              style: TextStyle(
                fontSize: 9.5,
                fontWeight: selected ? FontWeight.w700 : FontWeight.w500,
                color: selected ? BfPalette.brandOrange : secondaryFg,
              ),
            ),
            const SizedBox(height: 4),
            Container(
              height: 88 * hFactor,
              decoration: BoxDecoration(
                color: selected ? BfPalette.brandOrange : BfPalette.sky,
                borderRadius: const BorderRadius.vertical(top: Radius.circular(6)),
              ),
            ),
            const SizedBox(height: 4),
            Text(
              p.label,
              maxLines: 1,
              overflow: TextOverflow.ellipsis,
              style: TextStyle(
                fontSize: 10,
                fontWeight: selected ? FontWeight.w700 : FontWeight.w400,
                color: selected ? BfPalette.brandOrange : secondaryFg,
              ),
            ),
          ],
        ),
      ),
    );
  }

  Widget _buildHeroAndBudgetCard(
    UsageState usage,
    int projId,
    bool isDark,
    Color primaryFg,
    Color secondaryFg,
  ) {
    final UsageBudgetConfig? cfg = usage.budgetConfig;
    final double limitUsd = cfg?.effectiveLimitUsd ?? 0.0;
    final double ratio = limitUsd > 0.0 ? (usage.todayCostUsd / limitUsd) : 0.0;
    final Color barColor = ratio >= 1.0
        ? BfPalette.rose
        : (ratio >= 0.8 ? BfPalette.amber : BfPalette.emeraldBright);

    Widget budgetBody;
    if (usage.budgetError != null) {
      budgetBody = Row(
        children: <Widget>[
          const BfLinearIcon(BfIconKind.alertCircle, size: 15, color: BfPalette.amber),
          const SizedBox(width: 6),
          Expanded(
            child: Text('日预算读取失败：${usage.budgetError}', style: TextStyle(fontSize: 11.5, color: secondaryFg)),
          ),
          TextButton(
            onPressed: () => ref.read(usageProvider.notifier).refreshBudget(projId: projId),
            child: const Text('重试'),
          ),
        ],
      );
    } else if (cfg != null && cfg.enabled && limitUsd > 0.0) {
      budgetBody = Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          Row(
            children: <Widget>[
              Text('日预算水位', style: TextStyle(fontSize: 11.5, fontWeight: FontWeight.w600, color: primaryFg)),
              const Spacer(),
              Text(
                '今日 \$${usage.todayCostUsd.toStringAsFixed(2)} / \$${limitUsd.toStringAsFixed(2)} (${(ratio * 100).toStringAsFixed(0)}%)',
                key: const Key('usage_budget_progress_text'),
                style: TextStyle(fontFamily: 'monospace', fontSize: 11.5, fontWeight: FontWeight.w600, color: barColor),
              ),
            ],
          ),
          const SizedBox(height: 6),
          ClipRRect(
            borderRadius: BorderRadius.circular(4),
            child: LinearProgressIndicator(
              value: ratio.clamp(0.0, 1.0),
              minHeight: 6,
              backgroundColor: BfPalette.border(isDark),
              valueColor: AlwaysStoppedAnimation<Color>(barColor),
            ),
          ),
        ],
      );
    } else {
      budgetBody = Row(
        children: <Widget>[
          BfLinearIcon(BfIconKind.shield, size: 14, color: secondaryFg),
          const SizedBox(width: 6),
          Text('未启用日预算预警', key: const Key('usage_budget_disabled_label'), style: TextStyle(fontSize: 11.5, color: secondaryFg)),
        ],
      );
    }

    return BfSurfaceCard(
      key: const Key('usage_hero_kpi_card'),
      darkMode: isDark,
      borderRadius: 18,
      padding: const EdgeInsets.all(14),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          Row(
            children: <Widget>[
              Expanded(
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: <Widget>[
                    Text('周期总消耗', style: TextStyle(fontSize: 11.5, color: secondaryFg)),
                    const SizedBox(height: 2),
                    Text(
                      formatCompactTokens(usage.totalRangeTokens),
                      key: const Key('usage_hero_total_tokens'),
                      style: TextStyle(fontSize: 22, fontWeight: FontWeight.w800, fontFamily: 'monospace', color: primaryFg),
                    ),
                  ],
                ),
              ),
              Column(
                crossAxisAlignment: CrossAxisAlignment.end,
                children: <Widget>[
                  Text(
                    '\$${usage.totalRangeCostUsd.toStringAsFixed(2)}',
                    key: const Key('usage_hero_total_cost'),
                    style: const TextStyle(fontSize: 16, fontWeight: FontWeight.w700, fontFamily: 'monospace', color: BfPalette.brandOrange),
                  ),
                  const SizedBox(height: 3),
                  Text(
                    '缓存命中 ${usage.rangeCacheHitRatePct.toStringAsFixed(1)}%',
                    key: const Key('usage_hero_cache_hit'),
                    style: TextStyle(fontSize: 11, color: secondaryFg),
                  ),
                ],
              ),
            ],
          ),
          const SizedBox(height: 12),
          Container(
            key: const Key('usage_budget_bar_section'),
            width: double.infinity,
            padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 8),
            decoration: BoxDecoration(color: BfPalette.cardSubtle(isDark), borderRadius: BorderRadius.circular(12)),
            child: budgetBody,
          ),
        ],
      ),
    );
  }

  Widget _buildRankRow(int rank, UsageDestinationRankItem item, bool isDark, Color primaryFg, Color secondaryFg) {
    final String detailText = item.cacheReadTokens > 0
        ? '总计 ${item.totalTokens} · 输入 ${item.inputTokens} · 输出 ${item.outputTokens} · 缓存读 ${item.cacheReadTokens}'
        : '输入 ${item.inputTokens} · 输出 ${item.outputTokens} tokens';
    return Padding(
      padding: const EdgeInsets.only(bottom: 8),
      child: BfSurfaceCard(
        key: Key('usage_rank_row_${item.dim}_${item.key}'),
        darkMode: isDark,
        borderRadius: 16,
        padding: const EdgeInsets.all(13),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: <Widget>[
            Row(
              children: <Widget>[
                Container(
                  width: 20,
                  height: 20,
                  alignment: Alignment.center,
                  decoration: BoxDecoration(
                    color: rank == 1 ? BfPalette.brandOrange.withValues(alpha: 0.16) : BfPalette.cardSubtle(isDark),
                    borderRadius: BorderRadius.circular(6),
                  ),
                  child: Text('$rank', style: TextStyle(fontSize: 11, fontWeight: FontWeight.w700, color: rank == 1 ? BfPalette.brandOrange : secondaryFg)),
                ),
                const SizedBox(width: 8),
                Expanded(
                  child: Text(item.label, maxLines: 1, overflow: TextOverflow.ellipsis, style: TextStyle(fontSize: 13.5, fontWeight: FontWeight.w700, color: primaryFg)),
                ),
                const SizedBox(width: 6),
                Text('${formatCompactTokens(item.totalTokens)} (${item.sharePct.toStringAsFixed(0)}%)', style: TextStyle(fontFamily: 'monospace', fontSize: 11.5, color: secondaryFg)),
                const SizedBox(width: 8),
                Text('\$${item.costUsd.toStringAsFixed(2)}', style: TextStyle(fontFamily: 'monospace', fontSize: 12.5, fontWeight: FontWeight.w600, color: primaryFg)),
              ],
            ),
            const SizedBox(height: 6),
            ClipRRect(
              borderRadius: BorderRadius.circular(3),
              child: LinearProgressIndicator(
                value: (item.sharePct / 100.0).clamp(0.0, 1.0),
                minHeight: 4,
                backgroundColor: BfPalette.cardSubtle(isDark),
                valueColor: const AlwaysStoppedAnimation<Color>(BfPalette.sky),
              ),
            ),
            const SizedBox(height: 5),
            Text(detailText, style: TextStyle(fontSize: 11.5, color: secondaryFg)),
          ],
        ),
      ),
    );
  }

  Widget _buildChartCard(
    UsageState usage,
    List<UsageTrendPoint> chartPoints,
    bool isDark,
    Color primaryFg,
    Color secondaryFg,
  ) {
    final int maxTokens = chartPoints.fold<int>(1, (int prev, UsageTrendPoint p) => math.max(prev, p.tokens));
    final UsageTrendPoint? selectedPt = chartPoints.cast<UsageTrendPoint?>().firstWhere(
          (UsageTrendPoint? p) => p != null && p.selectionKey == _selectedKey,
          orElse: () => pickDefaultUsagePoint(chartPoints),
        );
    return BfSurfaceCard(
      key: const Key('usage_trend_chart_card'),
      darkMode: isDark,
      borderRadius: 18,
      padding: const EdgeInsets.all(14),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          Text(_chartTitle(usage.selectedUsageRange), key: const Key('usage_trend_chart_title'), style: TextStyle(fontSize: 13.5, fontWeight: FontWeight.w700, color: primaryFg)),
          if (selectedPt != null) ...<Widget>[
            const SizedBox(height: 8),
            Container(
              key: const Key('usage_selected_day_summary'),
              width: double.infinity,
              padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 7),
              decoration: BoxDecoration(color: BfPalette.cardSubtle(isDark), borderRadius: BorderRadius.circular(10)),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  Row(
                    children: <Widget>[
                      Text(selectedPt.selectionKey, style: TextStyle(fontSize: 12, fontWeight: FontWeight.w700, color: primaryFg)),
                      const Spacer(),
                      Text('\$${selectedPt.costUsd.toStringAsFixed(2)}', style: const TextStyle(fontFamily: 'monospace', fontSize: 12, fontWeight: FontWeight.w700, color: BfPalette.brandOrange)),
                    ],
                  ),
                  const SizedBox(height: 2),
                  Text(formatUsagePointBreakdown(selectedPt), style: TextStyle(fontSize: 11, color: secondaryFg)),
                ],
              ),
            ),
          ],
          const SizedBox(height: 12),
          SizedBox(
            height: 140,
            child: chartPoints.isEmpty
                ? Center(child: Text('暂无该周期用量记录', style: TextStyle(fontSize: 12, color: secondaryFg)))
                : (chartPoints.length > 10
                    ? SingleChildScrollView(
                        key: const Key('usage_trend_hscroll'),
                        scrollDirection: Axis.horizontal,
                        child: Row(
                          crossAxisAlignment: CrossAxisAlignment.end,
                          children: chartPoints
                              .map((UsageTrendPoint p) => SizedBox(width: 44, child: _buildBarColumn(p, maxTokens, secondaryFg, selectedPt?.selectionKey == p.selectionKey)))
                              .toList(),
                        ),
                      )
                    : Row(
                        crossAxisAlignment: CrossAxisAlignment.end,
                        children: chartPoints
                            .map((UsageTrendPoint p) => Expanded(child: _buildBarColumn(p, maxTokens, secondaryFg, selectedPt?.selectionKey == p.selectionKey)))
                            .toList(),
                      )),
          ),
        ],
      ),
    );
  }

  Widget _buildDailyRowsCard(List<UsageTrendPoint> dailyPoints, bool isDark, Color primaryFg, Color secondaryFg) {
    return BfSurfaceCard(
      key: const Key('usage_daily_rows_section'),
      darkMode: isDark,
      borderRadius: 16,
      padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 10),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          InkWell(
            key: const Key('usage_daily_rows_toggle'),
            onTap: () => setState(() => _dailyRowsExpanded = !_dailyRowsExpanded),
            child: Row(
              children: <Widget>[
                BfLinearIcon(BfIconKind.barChart, size: 15, color: secondaryFg),
                const SizedBox(width: 6),
                Text('每日 SQL 汇总明细（${dailyPoints.length} 天）', style: TextStyle(fontSize: 12.5, fontWeight: FontWeight.w600, color: primaryFg)),
                const Spacer(),
                BfLinearIcon(_dailyRowsExpanded ? BfIconKind.chevronDown : BfIconKind.chevronRight, size: 15, color: secondaryFg),
              ],
            ),
          ),
          if (_dailyRowsExpanded) ...<Widget>[
            const SizedBox(height: 8),
            for (final UsageTrendPoint p in dailyPoints.reversed)
              Padding(
                padding: const EdgeInsets.symmetric(vertical: 4),
                child: Row(
                  children: <Widget>[
                    SizedBox(width: 82, child: Text(p.selectionKey, style: TextStyle(fontFamily: 'monospace', fontSize: 11.5, color: primaryFg))),
                    Expanded(child: Text('${formatCompactTokens(p.tokens)} · ${p.turns} 轮', style: TextStyle(fontSize: 11.5, color: secondaryFg))),
                    Text('\$${p.costUsd.toStringAsFixed(2)}', style: TextStyle(fontFamily: 'monospace', fontSize: 11.5, fontWeight: FontWeight.w600, color: primaryFg)),
                  ],
                ),
              ),
          ],
        ],
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final UsageState usage = ref.watch(usageProvider);
    final ({int projId, Map<int, String> projNames, Map<int, String> botNames}) wsMeta = ref.watch(
      workspaceProvider.select(
        (WorkspaceState s) => (
          projId: s.selectedProjectId,
          projNames: <int, String>{for (final ProjectItem p in s.projects) p.id: p.name},
          botNames: <int, String>{for (final BotItem b in s.bots) b.id: b.name},
        ),
      ),
    );
    final List<UsageTrendPoint> dailyPoints = usage.activeUsageTrend;
    final List<UsageTrendPoint> chartPoints =
        usage.selectedUsageRange == '1d' && usage.hourlyPoints.isNotEmpty ? usage.hourlyPoints : dailyPoints;
    final List<UsageDestinationRankItem> rankings = buildDestinationRankings(
      dim: _rankDim,
      vendorBuckets: usage.usageBuckets,
      turns: usage.recentTurns,
      projectNames: wsMeta.projNames,
      botNames: wsMeta.botNames,
    );
    final bool hasRpcError = usage.usageError != null || usage.budgetError != null;

    return ListView(
      key: const Key('usage_trend_sub_view'),
      padding: const EdgeInsets.all(14),
      children: <Widget>[
        BfPillSegmentedControl<String>(
          key: const Key('usage_range_selector'),
          selected: usage.selectedUsageRange,
          segments: const <BfPillSegment<String>>[
            BfPillSegment<String>(value: '1d', label: '1 天'),
            BfPillSegment<String>(value: '7d', label: '7 天'),
            BfPillSegment<String>(value: '30d', label: '30 天'),
          ],
          onChanged: (String next) {
            setState(() => _selectedKey = null);
            unawaited(ref.read(usageProvider.notifier).selectUsageRange(next, projId: wsMeta.projId));
          },
        ),
        if (hasRpcError) ...<Widget>[
          const SizedBox(height: 10),
          BfSurfaceCard(
            key: const Key('usage_rpc_error'),
            darkMode: isDark,
            borderRadius: 14,
            borderColor: BfPalette.rose.withValues(alpha: 0.45),
            padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 10),
            child: Row(
              children: <Widget>[
                const BfLinearIcon(BfIconKind.alertCircle, size: 16, color: BfPalette.rose),
                const SizedBox(width: 8),
                Expanded(child: Text(usage.usageError ?? usage.budgetError ?? '数据查询失败', style: TextStyle(fontSize: 12, color: primaryFg))),
                TextButton(
                  key: const Key('usage_rpc_retry_btn'),
                  onPressed: () => ref.read(usageProvider.notifier).selectUsageRange(usage.selectedUsageRange, projId: wsMeta.projId),
                  child: const Text('重试'),
                ),
              ],
            ),
          ),
        ],
        const SizedBox(height: 12),
        _buildHeroAndBudgetCard(usage, wsMeta.projId, isDark, primaryFg, secondaryFg),
        const SizedBox(height: 12),
        _buildChartCard(usage, chartPoints, isDark, primaryFg, secondaryFg),
        const SizedBox(height: 14),
        Row(
          children: <Widget>[
            Expanded(
              child: Text(
                _vendorHeaderTitle(usage.selectedUsageRange),
                key: const Key('usage_vendor_section_title'),
                style: TextStyle(fontSize: 12.5, fontWeight: FontWeight.w600, color: secondaryFg),
              ),
            ),
            if (_rankDim != 'vendor' && usage.isSampled)
              Container(
                key: const Key('usage_sampled_badge'),
                padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 3),
                decoration: BoxDecoration(
                  color: BfPalette.amber.withValues(alpha: isDark ? 0.2 : 0.14),
                  borderRadius: BorderRadius.circular(999),
                ),
                child: const Text('基于最近 500 轮明细', style: TextStyle(fontSize: 10.5, fontWeight: FontWeight.w600, color: BfPalette.amber)),
              ),
          ],
        ),
        const SizedBox(height: 8),
        BfPillSegmentedControl<String>(
          key: const Key('usage_rank_tabs'),
          selected: _rankDim,
          segments: const <BfPillSegment<String>>[
            BfPillSegment<String>(value: 'vendor', label: '按平台', itemKey: Key('usage_rank_tab_vendor')),
            BfPillSegment<String>(value: 'project', label: '按项目', itemKey: Key('usage_rank_tab_project')),
            BfPillSegment<String>(value: 'bot', label: '按 Bot', itemKey: Key('usage_rank_tab_bot')),
            BfPillSegment<String>(value: 'model', label: '按模型', itemKey: Key('usage_rank_tab_model')),
          ],
          onChanged: (String next) => setState(() => _rankDim = next),
        ),
        const SizedBox(height: 10),
        if (rankings.isEmpty)
          BfSurfaceCard(
            darkMode: isDark,
            borderRadius: 14,
            padding: const EdgeInsets.all(14),
            child: Center(child: Text('暂无该维度消耗排行数据', style: TextStyle(fontSize: 12, color: secondaryFg))),
          )
        else
          for (int i = 0; i < rankings.length; i += 1) _buildRankRow(i + 1, rankings[i], isDark, primaryFg, secondaryFg),
        if (dailyPoints.isNotEmpty) ...<Widget>[
          const SizedBox(height: 8),
          _buildDailyRowsCard(dailyPoints, isDark, primaryFg, secondaryFg),
        ],
      ],
    );
  }
}

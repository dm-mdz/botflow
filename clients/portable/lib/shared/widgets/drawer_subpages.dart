import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/account_state.dart';
import '../state/app_providers.dart';
import '../state/cluster_state.dart';
import '../state/todos_tasks_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'desktop_modal_frame.dart';
import 'quota_usage_popover.dart';

export '../../layouts/tools_mcp_skills_view.dart';
export 'usage_trend_sub_view.dart';

/// Collapsible Drawer quota progress card (`acct.quota.get(4869)`), collapsed by default.
class QuotaAccordionCard extends ConsumerStatefulWidget {
  const QuotaAccordionCard({super.key});

  @override
  ConsumerState<QuotaAccordionCard> createState() => _QuotaAccordionCardState();
}

class _QuotaAccordionCardState extends ConsumerState<QuotaAccordionCard> {
  bool _expanded = false;
  double _quotaTapTurns = 0.0;
  String _lastFallbackKey = '';

  void _scheduleFallbackIfNeeded(
    ClusterState cluster,
    String selectedDeviceId,
  ) {
    final String sel = selectedDeviceId.trim();
    if (sel.isEmpty) {
      _lastFallbackKey = '';
      return;
    }
    final List<ClusterNode> eligible = resolveEligibleQuotaNodes(cluster);
    if (eligible.any((ClusterNode n) => n.deviceId == sel)) {
      _lastFallbackKey = '';
      return;
    }
    final ClusterNode? fallback =
        resolveQuotaFallbackNode(eligible, cluster.primaryDeviceId);
    final String fbId = fallback?.deviceId ?? '';
    final String guardKey = '$sel->$fbId';
    if (_lastFallbackKey == guardKey) {
      return;
    }
    _lastFallbackKey = guardKey;
    WidgetsBinding.instance.addPostFrameCallback((_) {
      if (!mounted) {
        return;
      }
      ref.read(accountProvider.notifier).reconcileQuotaDeviceWithOnlineHosts(
            onlineHarnessDeviceIds:
                eligible.map((ClusterNode n) => n.deviceId).toList(),
            fallbackDeviceId: fbId,
            fallbackVendors: resolveQuotaVendorsForNode(fallback),
          );
    });
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final AccountState acct = ref.watch(accountProvider);
    final ClusterState cluster = ref.watch(clusterProvider);
    final List<ClusterNode> eligibleNodes = resolveEligibleQuotaNodes(cluster);
    final ClusterNode? fallbackNode =
        resolveQuotaFallbackNode(eligibleNodes, cluster.primaryDeviceId);
    final ClusterNode? activeNode = resolveActiveQuotaNode(
      eligibleNodes,
      acct.selectedQuotaDeviceId,
      primaryDeviceId: cluster.primaryDeviceId,
    );
    _scheduleFallbackIfNeeded(cluster, acct.selectedQuotaDeviceId);
    // Hide unbound/unauthenticated and zero-quota/zero-usage channels by default (`BF-396`).
    final List<QuotaBucketItem> buckets =
        acct.activeQuotaBuckets.where(isVisibleQuotaBucket).toList();

    return Padding(
      key: const Key('quota_accordion_card'),
      padding: const EdgeInsets.symmetric(vertical: 6),
      child: BfSurfaceCard(
        darkMode: isDark,
        borderRadius: 16,
        padding: EdgeInsets.zero,
        child: Column(
          children: <Widget>[
            InkWell(
              key: const Key('quota_accordion_toggle'),
              borderRadius: BorderRadius.circular(16),
              onTap: () {
                final bool nextExp = !_expanded;
                setState(() => _expanded = nextExp);
                if (nextExp && eligibleNodes.length <= 1) {
                  unawaited(ref.read(clusterProvider.notifier).refreshCluster());
                }
              },
              child: Padding(
                padding: const EdgeInsets.symmetric(
                  horizontal: 13,
                  vertical: 11,
                ),
                child: Row(
                  children: <Widget>[
                    BfLinearIcon(
                      BfIconKind.pieChart,
                      size: 16,
                      color: primaryFg,
                    ),
                    const SizedBox(width: 10),
                    Expanded(
                      child: Column(
                        crossAxisAlignment: CrossAxisAlignment.start,
                        children: <Widget>[
                          Text(
                            '账号额度',
                            style: TextStyle(
                              fontSize: 13.5,
                              fontWeight: FontWeight.w600,
                              color: primaryFg,
                            ),
                          ),
                          Text(
                            '${buckets.length} 个配额窗口',
                            style: TextStyle(fontSize: 11, color: secondaryFg),
                          ),
                        ],
                      ),
                    ),
                    IconButton(
                      key: const Key('quota_refresh_btn'),
                      visualDensity: VisualDensity.compact,
                      icon: QuotaRefreshSpinIcon(spinning: acct.quotaRefreshing, tapTurns: _quotaTapTurns, size: 14.5, color: secondaryFg),
                      tooltip: '刷新配额',
                      onPressed: acct.quotaRefreshing ? null : () {
                        setState(() => _quotaTapTurns += 1.0);
                        ref.read(accountProvider.notifier).refreshQuota(
                          targetDeviceId: activeNode?.deviceId, force: true,
                          vendors: resolveQuotaVendorsForNode(activeNode),
                          fallbackDeviceId: fallbackNode?.deviceId,
                          fallbackVendors: resolveQuotaVendorsForNode(fallbackNode),
                        );
                      },
                    ),
                    AnimatedRotation(
                      duration: const Duration(milliseconds: 160),
                      turns: _expanded ? 0.5 : 0,
                      child: BfLinearIcon(BfIconKind.chevronDown, size: 14, color: secondaryFg),
                    ),
                  ],
                ),
              ),
            ),
            if (_expanded)
              Padding(
                padding: const EdgeInsets.fromLTRB(13, 0, 13, 13),
                child: Column(
                  children: <Widget>[
                    Divider(color: BfPalette.border(isDark), height: 1),
                    Align(alignment: Alignment.centerLeft, child: QuotaMetaStatusLine(acct: acct, isDark: isDark)),
                    if (eligibleNodes.isNotEmpty) ...<Widget>[
                      const SizedBox(height: 10),
                      QuotaHostSwitcherBar(
                        eligibleNodes: eligibleNodes,
                        activeNode: activeNode,
                        primaryDeviceId: cluster.primaryDeviceId,
                        isDark: isDark,
                        onSelectNode: (ClusterNode node) {
                          ref.read(accountProvider.notifier).selectQuotaDevice(
                                node.deviceId,
                                vendors: resolveQuotaVendorsForNode(node),
                                isOnline: true,
                                previousDeviceId: activeNode?.deviceId,
                              );
                        },
                      ),
                    ],
                    if (buckets.isEmpty)
                      Padding(
                        padding: const EdgeInsets.only(top: 10),
                        child: Align(
                          alignment: Alignment.centerLeft,
                          child: Text(
                            '暂无活跃配额窗口',
                            style: TextStyle(fontSize: 11.5, color: secondaryFg),
                          ),
                        ),
                      ),
                    for (final QuotaChannelGroup ch
                        in groupVisibleQuotaBuckets(buckets))
                      () {
                        final List<QuotaPoolGroup> pools =
                            groupQuotaBucketsByPool(ch.buckets);
                        final bool usePoolLayout =
                            shouldUseAgyDualPoolLayout(ch.vendorId, pools);
                        if (usePoolLayout) {
                          return Padding(
                            padding: const EdgeInsets.only(top: 10),
                            child: QuotaDualPoolSection(
                              vendorId: ch.vendorId,
                              vendorLabel: ch.vendorLabel,
                              pools: pools,
                              isDark: isDark,
                              showVendorHeader: true,
                            ),
                          );
                        }
                        return Column(
                          crossAxisAlignment: CrossAxisAlignment.start,
                          children: <Widget>[
                            for (final QuotaBucketItem b in ch.buckets)
                              () {
                                final Color barColor = b.usedRatio >= 0.85
                                    ? BfPalette.rose
                                    : (b.usedRatio >= 0.65
                                        ? BfPalette.amber
                                        : BfPalette.emeraldBright);
                                return Padding(
                                  padding: const EdgeInsets.only(top: 10),
                                  child: Column(
                                    crossAxisAlignment:
                                        CrossAxisAlignment.start,
                                    children: <Widget>[
                                      Row(
                                        children: <Widget>[
                                          Expanded(
                                            child: Text(
                                              '${b.vendorLabel} · ${b.windowLabel}',
                                              style: TextStyle(
                                                fontSize: 12,
                                                fontWeight: FontWeight.w600,
                                                color: primaryFg,
                                              ),
                                            ),
                                          ),
                                          Text(
                                            b.remainingLabel,
                                            style: TextStyle(
                                              fontSize: 11,
                                              color: secondaryFg,
                                            ),
                                          ),
                                        ],
                                      ),
                                      const SizedBox(height: 5),
                                      BfSegmentedProgressBar(
                                        key: Key(quotaBarWidgetKey(b)),
                                        ratio:
                                            (1.0 - b.usedRatio).clamp(0.0, 1.0),
                                        segments: 4,
                                        height: 6,
                                        gap: 4,
                                        activeColor: barColor,
                                      ),
                                      const SizedBox(height: 3),
                                      Text(
                                        b.resetLabel,
                                        style: TextStyle(
                                          fontSize: 10.5,
                                          color: BfPalette.textMuted(isDark),
                                        ),
                                      ),
                                    ],
                                  ),
                                );
                              }(),
                          ],
                        );
                      }(),
                  ],
                ),
              ),
          ],
        ),
      ),
    );
  }
}

/// Interactive schedules manager supporting create/toggle/delete
/// via `task.schedule.upsert(6157)` and `task.schedule.delete(6158)`.
class SchedulesSubView extends ConsumerWidget {
  const SchedulesSubView({super.key, this.bottomPadding = 14});

  final double bottomPadding;

  Future<void> _openAddScheduleDialog(
    BuildContext context,
    WidgetRef ref,
  ) async {
    final WorkspaceState ws = ref.read(workspaceProvider);
    final List<BotItem> bots = ws.botsForActiveProject;
    final Map<String, Object?>? res = await showDialog<Map<String, Object?>>(
      context: context,
      builder: (_) => _AddScheduleDialog(bots: bots),
    );
    if (res != null) {
      await ref.read(tasksScheduleProvider.notifier).upsertSchedule(
            projId: ws.selectedProjectId,
            botId: (res['bot_id'] as int?) ?? 101,
            name: res['name']! as String,
            cronExpr: res['cron']! as String,
            botName: res['bot']! as String,
          );
    }
  }

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final List<PortableScheduleItem> schedules = ref.watch(
      tasksScheduleProvider.select((TasksScheduleState s) => s.schedules),
    );

    return Column(
      key: const Key('schedules_sub_view'),
      children: <Widget>[
        Padding(
          padding: const EdgeInsets.fromLTRB(14, 12, 14, 6),
          child: Row(
            children: <Widget>[
              Text(
                '定时任务（${schedules.length}）',
                style: TextStyle(
                  fontSize: 14,
                  fontWeight: FontWeight.w700,
                  color: primaryFg,
                ),
              ),
              const Spacer(),
              FilledButton.icon(
                key: const Key('add_schedule_btn'),
                onPressed: () => _openAddScheduleDialog(context, ref),
                icon: BfLinearIcon(
                  BfIconKind.plus,
                  size: 14,
                  color: BfPalette.ctaFg(isDark),
                ),
                label: const Text('新增定时'),
              ),
            ],
          ),
        ),
        Expanded(
          child: schedules.isEmpty
              ? Center(
                  child: Text(
                    '暂无定时任务',
                    style: TextStyle(fontSize: 13.5, color: secondaryFg),
                  ),
                )
              : ListView.builder(
                  padding: EdgeInsets.fromLTRB(14, 14, 14, bottomPadding),
                  itemCount: schedules.length,
                  itemBuilder: (BuildContext context, int idx) {
                    final PortableScheduleItem s = schedules[idx];
                    return Padding(
                      padding: const EdgeInsets.only(bottom: 8),
                      child: BfSurfaceCard(
                        darkMode: isDark,
                        borderRadius: 16,
                        padding: const EdgeInsets.symmetric(
                          horizontal: 10,
                          vertical: 4,
                        ),
                        child: ListTile(
                          contentPadding: EdgeInsets.zero,
                          leading: Switch(
                            value: s.enabled,
                            onChanged: (bool next) => ref
                                .read(tasksScheduleProvider.notifier)
                                .upsertSchedule(
                                  id: s.id,
                                  name: s.name,
                                  cronExpr: s.cronExpr,
                                  botName: s.botName,
                                  enabled: next,
                                ),
                          ),
                          title: Text(
                            s.name,
                            style: TextStyle(
                              fontWeight: FontWeight.w600,
                              color: primaryFg,
                            ),
                          ),
                          subtitle: Text(
                            '${s.cronExpr} · ${s.botName}',
                            style: TextStyle(fontSize: 12, color: secondaryFg),
                          ),
                          trailing: IconButton(
                            key: Key('delete_schedule_${s.id}'),
                            icon: BfLinearIcon(
                              BfIconKind.trash,
                              size: 16,
                              color: secondaryFg,
                            ),
                            onPressed: () => ref
                                .read(tasksScheduleProvider.notifier)
                                .deleteSchedule(s.id),
                          ),
                        ),
                      ),
                    );
                  },
                ),
        ),
      ],
    );
  }
}

class _AddScheduleDialog extends StatefulWidget {
  const _AddScheduleDialog({required this.bots});
  final List<BotItem> bots;

  @override
  State<_AddScheduleDialog> createState() => _AddScheduleDialogState();
}

class _AddScheduleDialogState extends State<_AddScheduleDialog> {
  final TextEditingController _nameCtrl = TextEditingController();
  final TextEditingController _cronCtrl =
      TextEditingController(text: '0 9 * * 1-5');
  late int _botId;

  @override
  void initState() {
    super.initState();
    _botId = widget.bots.isNotEmpty ? widget.bots.first.id : 101;
  }

  @override
  void dispose() {
    _nameCtrl.dispose();
    _cronCtrl.dispose();
    super.dispose();
  }

  String _botNameFor(int id) {
    for (final BotItem b in widget.bots) {
      if (b.id == id) {
        return b.name;
      }
    }
    return '管理 Bot';
  }

  @override
  Widget build(BuildContext context) {
    return BfDesktopModalFrame(
      key: const Key('add_schedule_dialog'),
      title: '新增定时任务',
      maxWidth: 440,
      actions: <Widget>[
        BfModalButton.secondary(
          label: '取消',
          onPressed: () => Navigator.of(context).pop(),
        ),
        BfModalButton.primary(
          key: const Key('schedule_save_btn'),
          label: '保存',
          onPressed: () {
            final String name = _nameCtrl.text.trim();
            final String cron = _cronCtrl.text.trim();
            if (name.isEmpty || cron.isEmpty) {
              return;
            }
            Navigator.of(context).pop(<String, Object?>{
              'name': name,
              'cron': cron,
              'bot_id': _botId,
              'bot': _botNameFor(_botId),
            });
          },
        ),
      ],
      child: Column(
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          TextField(
            key: const Key('schedule_name_input'),
            controller: _nameCtrl,
            decoration: const InputDecoration(
              labelText: '任务名称',
              border: OutlineInputBorder(),
              isDense: true,
            ),
          ),
          const SizedBox(height: 10),
          TextField(
            key: const Key('schedule_cron_input'),
            controller: _cronCtrl,
            decoration: const InputDecoration(
              labelText: 'Cron 表达式（如 0 9 * * 1-5）',
              border: OutlineInputBorder(),
              isDense: true,
            ),
          ),
          const SizedBox(height: 10),
          DropdownButtonFormField<int>(
            initialValue: _botId,
            decoration: const InputDecoration(
              labelText: '执行 Bot',
              border: OutlineInputBorder(),
              isDense: true,
            ),
            items: widget.bots
                .map(
                  (BotItem b) => DropdownMenuItem<int>(
                    value: b.id,
                    child: Text(b.name),
                  ),
                )
                .toList(),
            onChanged: (int? v) {
              if (v != null) {
                setState(() => _botId = v);
              }
            },
          ),
        ],
      ),
    );
  }
}

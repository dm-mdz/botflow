import 'dart:async';
import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/account_state.dart';
import '../state/app_providers.dart';
import '../state/cluster_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'quota_host_switcher_bar.dart';

export 'quota_host_switcher_bar.dart';

/// Continuous spin refresh icon strictly driven by [spinning] (`BF-670`: 0 idle CPU).
class QuotaRefreshSpinIcon extends StatefulWidget {
  const QuotaRefreshSpinIcon({
    super.key,
    required this.spinning,
    required this.color,
    this.size = 14,
    this.tapTurns = 0.0,
  });

  final bool spinning;
  final Color color;
  final double size;
  final double tapTurns;

  @override
  State<QuotaRefreshSpinIcon> createState() => _QuotaRefreshSpinIconState();
}

class _QuotaRefreshSpinIconState extends State<QuotaRefreshSpinIcon>
    with SingleTickerProviderStateMixin {
  AnimationController? _ctrl;

  void _sync() {
    if (widget.spinning) {
      _ctrl ??= AnimationController(
        vsync: this,
        duration: const Duration(milliseconds: 900),
      )..repeat();
    } else {
      final AnimationController? c = _ctrl;
      _ctrl = null;
      c?.stop();
      c?.dispose();
    }
  }

  @override
  void initState() {
    super.initState();
    _sync();
  }

  @override
  void didUpdateWidget(covariant QuotaRefreshSpinIcon oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.spinning != widget.spinning) _sync();
  }

  @override
  void dispose() {
    _ctrl?.dispose();
    _ctrl = null;
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final Widget icon = BfLinearIcon(
      BfIconKind.refresh,
      size: widget.size,
      color: widget.color,
    );
    final AnimationController? ctrl = _ctrl;
    final Widget inner = ctrl == null ? icon : RotationTransition(turns: ctrl, child: icon);
    return AnimatedRotation(
      turns: widget.tapTurns,
      duration: const Duration(milliseconds: 650),
      curve: Curves.easeOutCubic,
      child: inner,
    );
  }
}

/// Compact quota metadata row (`更新于 X 分钟前`, `缓存快照` pill, inline error, `BF-670`).
class QuotaMetaStatusLine extends StatelessWidget {
  const QuotaMetaStatusLine({
    super.key,
    required this.acct,
    required this.isDark,
  });

  final AccountState acct;
  final bool isDark;

  @override
  Widget build(BuildContext context) {
    final String ago = formatQuotaUpdatedAgo(acct.lastProbedAtMs);
    final bool hasErr = acct.quotaError != null && acct.quotaError!.trim().isNotEmpty;
    if (ago.isEmpty && !acct.isStale && !hasErr) {
      return const SizedBox.shrink();
    }
    return Padding(
      padding: const EdgeInsets.only(top: 6),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          if (ago.isNotEmpty || acct.isStale)
            Row(
              children: <Widget>[
                if (ago.isNotEmpty)
                  Text(
                    ago,
                    key: const Key('quota_updated_ago_label'),
                    style: TextStyle(fontSize: 10.5, color: BfPalette.textMuted(isDark)),
                  ),
                if (ago.isNotEmpty && acct.isStale) const SizedBox(width: 6),
                if (acct.isStale)
                  Container(
                    key: const Key('quota_stale_snapshot_pill'),
                    padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 1.5),
                    decoration: BoxDecoration(
                      color: BfPalette.amber.withValues(alpha: 0.16),
                      borderRadius: BorderRadius.circular(999),
                    ),
                    child: const Text(
                      '缓存快照',
                      style: TextStyle(
                        fontSize: 10,
                        fontWeight: FontWeight.w600,
                        color: BfPalette.amber,
                      ),
                    ),
                  ),
              ],
            ),
          if (hasErr) ...<Widget>[
            const SizedBox(height: 3),
            Text(
              acct.quotaError!,
              key: const Key('quota_error_inline'),
              style: const TextStyle(fontSize: 10.5, color: BfPalette.rose),
            ),
          ],
        ],
      ),
    );
  }
}

/// Slim ~268px Tablet & Duo account quota popover (`BF-396`), 1:1 aligned with Desktop:
/// - Light hairline divider list (ZERO nested boxes or filler copy)
/// - Wide single-row bar: 4 segments (6px height, 4px gap)
/// - Dual same-row narrow bars (e.g. Claude/GPT or dual pools): 2 segments each
/// - Hides unconfigured & zero-quota/zero-usage channels by default.
class QuotaUsagePopover {
  const QuotaUsagePopover._();

  static const double popoverWidth = 268.0;

  static Future<void> show(
    BuildContext triggerContext, {
    bool anchorLeftOfTrigger = false,
    VoidCallback? onOpenSettings,
  }) async {
    final RenderBox? box = triggerContext.findRenderObject() as RenderBox?;
    final Size screen = MediaQuery.sizeOf(triggerContext);
    final EdgeInsets pad = MediaQuery.paddingOf(triggerContext);
    final Rect anchorRect = (box != null && box.hasSize)
        ? (box.localToGlobal(Offset.zero) & box.size)
        : Rect.fromLTWH(
            anchorLeftOfTrigger ? screen.width - 52 : 8,
            screen.height - 96,
            36,
            36,
          );

    const double edgeMargin = 10.0;
    final double rawLeft = anchorLeftOfTrigger
        ? anchorRect.left - popoverWidth - 8.0
        : anchorRect.right + 8.0;
    final double clampedLeft = rawLeft.clamp(
      edgeMargin,
      math.max(edgeMargin, screen.width - popoverWidth - edgeMargin),
    );
    final double bottomOffset = (screen.height - anchorRect.bottom).clamp(
      pad.bottom + edgeMargin,
      math.max(pad.bottom + edgeMargin, screen.height - 260.0),
    );

    await showGeneralDialog<void>(
      context: triggerContext,
      barrierDismissible: true,
      barrierLabel: '关闭账号额度浮层',
      barrierColor: Colors.transparent,
      transitionDuration: const Duration(milliseconds: 120),
      pageBuilder: (
        BuildContext dialogContext,
        Animation<double> animation,
        Animation<double> secondaryAnimation,
      ) {
        return Stack(
          children: <Widget>[
            Positioned(
              left: clampedLeft,
              bottom: bottomOffset,
              child: Material(
                color: Colors.transparent,
                child: _QuotaUsagePopoverBody(
                  onClose: () => Navigator.of(dialogContext).pop(),
                  onOpenSettings: onOpenSettings,
                ),
              ),
            ),
          ],
        );
      },
    );
  }
}

class _QuotaUsagePopoverBody extends ConsumerStatefulWidget {
  const _QuotaUsagePopoverBody({
    required this.onClose,
    this.onOpenSettings,
  });

  final VoidCallback onClose;
  final VoidCallback? onOpenSettings;

  @override
  ConsumerState<_QuotaUsagePopoverBody> createState() =>
      _QuotaUsagePopoverBodyState();
}

class _QuotaUsagePopoverBodyState
    extends ConsumerState<_QuotaUsagePopoverBody> {
  String _lastFallbackKey = '';

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addPostFrameCallback((_) {
      if (!mounted) return;
      if (resolveEligibleQuotaNodes(ref.read(clusterProvider)).length <= 1) {
        unawaited(ref.read(clusterProvider.notifier).refreshCluster());
      }
    });
  }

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

  Color _barColor(double remainingRatio) {
    if (remainingRatio < 0.15) {
      return BfPalette.rose;
    }
    if (remainingRatio < 0.35) {
      return BfPalette.amber;
    }
    return BfPalette.emeraldBright;
  }

  Widget _buildBarCell({
    required QuotaBucketItem bucket,
    required int segments,
    required bool isDark,
    required Color primaryFg,
    required Color secondaryFg,
  }) {
    final double remainingRatio = (1.0 - bucket.usedRatio).clamp(0.0, 1.0);
    final int remainPct = (remainingRatio * 100).round();
    final Color color = _barColor(remainingRatio);
    return Column(
      crossAxisAlignment: CrossAxisAlignment.start,
      mainAxisSize: MainAxisSize.min,
      children: <Widget>[
        Row(
          children: <Widget>[
            Expanded(
              child: Text(
                bucket.windowLabel.isNotEmpty
                    ? bucket.windowLabel
                    : bucket.vendorLabel,
                maxLines: 1,
                overflow: TextOverflow.ellipsis,
                style: TextStyle(fontSize: 11, color: secondaryFg),
              ),
            ),
            const SizedBox(width: 4),
            Text(
              bucket.remainingLabel.isNotEmpty
                  ? bucket.remainingLabel
                  : '$remainPct%',
              style: TextStyle(
                fontSize: 11,
                fontWeight: FontWeight.w600,
                fontFamily: 'monospace',
                color: primaryFg,
              ),
            ),
          ],
        ),
        const SizedBox(height: 4),
        BfSegmentedProgressBar(
          key: Key(quotaBarWidgetKey(bucket)),
          ratio: remainingRatio,
          segments: segments,
          height: 6.0,
          gap: 4.0,
          activeColor: color,
        ),
        if (bucket.resetLabel.trim().isNotEmpty) ...<Widget>[
          const SizedBox(height: 2),
          Text(
            bucket.resetLabel,
            maxLines: 1,
            overflow: TextOverflow.ellipsis,
            style: TextStyle(fontSize: 10, color: BfPalette.textMuted(isDark)),
          ),
        ],
      ],
    );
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
    final List<QuotaBucketItem> activeBuckets = acct.activeQuotaBuckets;
    final List<QuotaChannelGroup> groups =
        groupVisibleQuotaBuckets(activeBuckets);

    // Pair consecutive single-bucket channels (e.g., Claude + GPT) into a compact
    // dual narrow 2-segment row when two single-bucket vendors appear side by side.
    final List<Widget> rows = <Widget>[];
    int i = 0;
    while (i < groups.length) {
      final QuotaChannelGroup cur = groups[i];
      if (rows.isNotEmpty) {
        rows.add(
          Padding(
            padding: const EdgeInsets.symmetric(vertical: 8),
            child: Divider(color: BfPalette.border(isDark), height: 1),
          ),
        );
      }

      final bool canPairNext = cur.buckets.length == 1 &&
          i + 1 < groups.length &&
          groups[i + 1].buckets.length == 1 &&
          _isNarrowPairVendor(cur.vendorId) &&
          _isNarrowPairVendor(groups[i + 1].vendorId);

      if (canPairNext) {
        final QuotaChannelGroup next = groups[i + 1];
        Widget buildHalf(QuotaChannelGroup g) => Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  Text(
                    g.vendorLabel,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: TextStyle(
                      fontSize: 11.5,
                      fontWeight: FontWeight.w700,
                      color: primaryFg,
                    ),
                  ),
                  const SizedBox(height: 4),
                  _buildBarCell(
                    bucket: g.buckets.first,
                    segments: 2,
                    isDark: isDark,
                    primaryFg: primaryFg,
                    secondaryFg: secondaryFg,
                  ),
                ],
              ),
            );
        rows.add(
          Row(
            key: Key('quota_dual_row_${cur.vendorId}_${next.vendorId}'),
            crossAxisAlignment: CrossAxisAlignment.start,
            children: <Widget>[
              buildHalf(cur),
              const SizedBox(width: 10),
              buildHalf(next),
            ],
          ),
        );
        i += 2;
        continue;
      }

      final List<QuotaPoolGroup> pools = groupQuotaBucketsByPool(cur.buckets);
      final bool usePoolLayout = shouldUseAgyDualPoolLayout(cur.vendorId, pools);

      rows.add(
        Column(
          key: Key('quota_channel_${cur.vendorId}'),
          crossAxisAlignment: CrossAxisAlignment.start,
          children: <Widget>[
            Text(
              cur.vendorLabel,
              maxLines: 1,
              overflow: TextOverflow.ellipsis,
              style: TextStyle(
                fontSize: 12,
                fontWeight: FontWeight.w700,
                color: primaryFg,
              ),
            ),
            const SizedBox(height: 5),
            if (usePoolLayout)
              QuotaDualPoolSection(
                vendorId: cur.vendorId,
                vendorLabel: cur.vendorLabel,
                pools: pools,
                isDark: isDark,
                showVendorHeader: false,
              )
            else if (cur.isDualNarrowRow)
              Row(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  Expanded(
                    child: _buildBarCell(
                      bucket: cur.buckets[0],
                      segments: 2,
                      isDark: isDark,
                      primaryFg: primaryFg,
                      secondaryFg: secondaryFg,
                    ),
                  ),
                  const SizedBox(width: 10),
                  Expanded(
                    child: _buildBarCell(
                      bucket: cur.buckets[1],
                      segments: 2,
                      isDark: isDark,
                      primaryFg: primaryFg,
                      secondaryFg: secondaryFg,
                    ),
                  ),
                ],
              )
            else
              for (int k = 0; k < cur.buckets.length; k++) ...<Widget>[
                if (k > 0) const SizedBox(height: 7),
                _buildBarCell(
                  bucket: cur.buckets[k],
                  segments: 4,
                  isDark: isDark,
                  primaryFg: primaryFg,
                  secondaryFg: secondaryFg,
                ),
              ],
          ],
        ),
      );
      i += 1;
    }

    return Container(
      key: const Key('quota_usage_popover'),
      width: QuotaUsagePopover.popoverWidth,
      constraints: const BoxConstraints(maxHeight: 420),
      padding: const EdgeInsets.fromLTRB(12, 10, 12, 10),
      decoration: BoxDecoration(
        color: BfPalette.card(isDark),
        borderRadius: BorderRadius.circular(14),
        border: Border.all(color: BfPalette.border(isDark)),
        boxShadow: <BoxShadow>[
          BoxShadow(
            color: Colors.black.withValues(alpha: isDark ? 0.48 : 0.14),
            blurRadius: 20,
            offset: const Offset(0, 8),
          ),
        ],
      ),
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            children: <Widget>[
              Text(
                '账号额度',
                style: TextStyle(
                  fontSize: 13,
                  fontWeight: FontWeight.w700,
                  color: primaryFg,
                ),
              ),
              const Spacer(),
              Tooltip(
                message: '刷新配额',
                child: InkWell(
                  key: const Key('quota_popover_refresh_btn'),
                  borderRadius: BorderRadius.circular(6),
                  onTap: acct.quotaRefreshing
                      ? null
                      : () {
                          ref.read(accountProvider.notifier).refreshQuota(
                                targetDeviceId: activeNode?.deviceId,
                                force: true,
                                vendors: resolveQuotaVendorsForNode(activeNode),
                                fallbackDeviceId: fallbackNode?.deviceId,
                                fallbackVendors:
                                    resolveQuotaVendorsForNode(fallbackNode),
                              );
                        },
                  child: Padding(
                    padding: const EdgeInsets.all(4),
                    child: QuotaRefreshSpinIcon(
                      spinning: acct.quotaRefreshing,
                      size: 14,
                      color: secondaryFg,
                    ),
                  ),
                ),
              ),
            ],
          ),
          QuotaMetaStatusLine(acct: acct, isDark: isDark),
          const SizedBox(height: 8),
          Divider(color: BfPalette.border(isDark), height: 1),
          if (eligibleNodes.isNotEmpty) ...<Widget>[
            const SizedBox(height: 8),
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
          const SizedBox(height: 8),
          if (rows.isEmpty)
            Padding(
              padding: const EdgeInsets.symmetric(vertical: 8),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  Text(
                    '暂无活跃配额通道',
                    style: TextStyle(fontSize: 12, color: secondaryFg),
                  ),
                  if (widget.onOpenSettings != null) ...<Widget>[
                    const SizedBox(height: 6),
                    InkWell(
                      key: const Key('quota_popover_open_settings_btn'),
                      borderRadius: BorderRadius.circular(6),
                      onTap: () {
                        widget.onClose();
                        widget.onOpenSettings!();
                      },
                      child: const Padding(
                        padding: EdgeInsets.symmetric(vertical: 2),
                        child: Text(
                          '前往配置账号 ›',
                          style: TextStyle(
                            fontSize: 12,
                            fontWeight: FontWeight.w600,
                            color: BfPalette.sky,
                          ),
                        ),
                      ),
                    ),
                  ],
                ],
              ),
            )
          else
            Flexible(
              child: SingleChildScrollView(
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.stretch,
                  mainAxisSize: MainAxisSize.min,
                  children: rows,
                ),
              ),
            ),
        ],
      ),
    );
  }

  static bool _isNarrowPairVendor(String vendorId) {
    final String v = vendorId.toLowerCase();
    return v.contains('claude') ||
        v.contains('anthropic') ||
        v.contains('openai') ||
        v.contains('codex') ||
        v.contains('gpt');
  }
}

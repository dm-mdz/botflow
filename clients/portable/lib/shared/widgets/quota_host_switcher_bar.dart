// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/account_state.dart';
import '../state/cluster_state.dart';
import '../theme/bf_ui_primitives.dart';

/// Filter hiding unlinked/unconfigured channels and zero-quota + zero-usage
/// channels by default (`BF-396`).
bool isVisibleQuotaBucket(QuotaBucketItem b) {
  final String vid = b.vendorId.trim();
  final String vlabel = b.vendorLabel.trim();
  if (vid.isEmpty || vlabel.isEmpty) return false;
  final String rem = b.remainingLabel.trim();
  final String lowRem = rem.toLowerCase();
  if (rem.contains('未登录') ||
      rem.contains('未绑定') ||
      lowRem.contains('unlinked') ||
      lowRem.contains('unavailable')) {
    return false;
  }
  final bool zeroRemainingHint = rem.isEmpty ||
      const <String>{'—', '-', '0', '0%', r'$0', r'$0.00'}.contains(rem) ||
      lowRem == 'no quota' ||
      rem.contains('无配额');
  return !(b.usedRatio <= 0.0 && zeroRemainingHint);
}

/// Groups visible buckets by vendor channel while preserving order.
class QuotaChannelGroup {
  const QuotaChannelGroup({
    required this.vendorId,
    required this.vendorLabel,
    required this.buckets,
  });

  final String vendorId;
  final String vendorLabel;
  final List<QuotaBucketItem> buckets;

  bool get isDualNarrowRow => buckets.length == 2;
}

/// Shared dual-pool renderer (`BF-741` / `BF-758`) used by both `QuotaAccordionCard`
/// and `QuotaUsagePopover`: renders all Antigravity pools (`Gemini` first, `Claude/GPT`
/// second) in identical 4-seg 6px (gap 4px) bar format + inline % & reset.
class QuotaDualPoolSection extends StatelessWidget {
  const QuotaDualPoolSection({
    super.key,
    required this.vendorId,
    required this.vendorLabel,
    required this.pools,
    required this.isDark,
    this.showVendorHeader = true,
  });

  final String vendorId;
  final String vendorLabel;
  final List<QuotaPoolGroup> pools;
  final bool isDark;
  final bool showVendorHeader;

  static Color _barColor(double remainingRatio) {
    if (remainingRatio < 0.15) return BfPalette.rose;
    if (remainingRatio < 0.35) return BfPalette.amber;
    return BfPalette.emeraldBright;
  }

  static String _inlineMeta(QuotaBucketItem b) {
    final double remRatio = (1.0 - b.usedRatio).clamp(0.0, 1.0);
    final String rem = b.remainingLabel.trim().isNotEmpty
        ? b.remainingLabel.trim()
        : '${(remRatio * 100).round()}%';
    final String rst = b.resetLabel.trim();
    if (rst.isEmpty || rst == rem) return rem;
    return '$rem · $rst';
  }

  @override
  Widget build(BuildContext context) {
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    return Column(
      crossAxisAlignment: CrossAxisAlignment.start,
      mainAxisSize: MainAxisSize.min,
      children: <Widget>[
        if (showVendorHeader) ...<Widget>[
          Text(
            vendorLabel,
            maxLines: 1,
            overflow: TextOverflow.ellipsis,
            style: TextStyle(
              fontSize: 12,
              fontWeight: FontWeight.w700,
              color: primaryFg,
            ),
          ),
          const SizedBox(height: 5),
        ],
        for (int pIdx = 0; pIdx < pools.length; pIdx++) ...<Widget>[
          if (pIdx > 0) ...<Widget>[
            const SizedBox(height: 8),
            Divider(color: BfPalette.border(isDark), height: 1),
            const SizedBox(height: 6),
          ],
          _buildPool(pools[pIdx], primaryFg, secondaryFg),
        ],
      ],
    );
  }

  Widget _buildPool(
    QuotaPoolGroup pool,
    Color primaryFg,
    Color secondaryFg,
  ) {
    final Key poolKey = Key('quota_pool_${vendorId}_${pool.groupLabel}');
    return Column(
      key: poolKey,
      crossAxisAlignment: CrossAxisAlignment.start,
      mainAxisSize: MainAxisSize.min,
      children: <Widget>[
        if (pool.groupLabel.isNotEmpty) ...<Widget>[
          Text(
            pool.groupLabel,
            maxLines: 1,
            overflow: TextOverflow.ellipsis,
            style: TextStyle(
              fontSize: 11.5,
              fontWeight: FontWeight.w600,
              color: primaryFg,
            ),
          ),
          const SizedBox(height: 4),
        ],
        for (int k = 0; k < pool.buckets.length; k++) ...<Widget>[
          if (k > 0) const SizedBox(height: 6),
          _buildBucketRow(pool.buckets[k], primaryFg, secondaryFg),
        ],
      ],
    );
  }

  Widget _buildBucketRow(
    QuotaBucketItem b,
    Color primaryFg,
    Color secondaryFg,
  ) {
    final double remRatio = (1.0 - b.usedRatio).clamp(0.0, 1.0);
    return Column(
      crossAxisAlignment: CrossAxisAlignment.start,
      mainAxisSize: MainAxisSize.min,
      children: <Widget>[
        Row(
          children: <Widget>[
            Text(
              b.windowLabel,
              style: TextStyle(
                fontSize: 11.5,
                fontWeight: FontWeight.w600,
                color: primaryFg,
              ),
            ),
            const SizedBox(width: 8),
            Expanded(
              child: Text(
                _inlineMeta(b),
                textAlign: TextAlign.right,
                maxLines: 1,
                overflow: TextOverflow.ellipsis,
                style: TextStyle(fontSize: 11, color: secondaryFg),
              ),
            ),
          ],
        ),
        const SizedBox(height: 4),
        BfSegmentedProgressBar(
          key: Key(quotaBarWidgetKey(b)),
          ratio: remRatio,
          segments: 4,
          height: 6.0,
          gap: 4.0,
          activeColor: _barColor(remRatio),
        ),
      ],
    );
  }
}

List<QuotaChannelGroup> groupVisibleQuotaBuckets(List<QuotaBucketItem> raw) {
  final List<QuotaBucketItem> visible =
      raw.where(isVisibleQuotaBucket).toList();
  final Map<String, List<QuotaBucketItem>> byVendor =
      <String, List<QuotaBucketItem>>{};
  final Map<String, String> labels = <String, String>{};
  for (final QuotaBucketItem b in visible) {
    final String key = b.vendorId.trim().toLowerCase();
    byVendor.putIfAbsent(key, () => <QuotaBucketItem>[]).add(b);
    labels.putIfAbsent(key, () => b.vendorLabel.trim());
  }
  return byVendor.entries
      .map(
        (MapEntry<String, List<QuotaBucketItem>> e) => QuotaChannelGroup(
          vendorId: e.key,
          vendorLabel: labels[e.key] ?? e.key,
          buckets: List<QuotaBucketItem>.unmodifiable(e.value),
        ),
      )
      .toList();
}

/// Compact online-only multi-host selector bar (`BF-640`), shared 1:1 by
/// `QuotaAccordionCard` and `QuotaUsagePopover` (fits 268px, 0 offline items).
class QuotaHostSwitcherBar extends StatefulWidget {
  const QuotaHostSwitcherBar({
    super.key,
    required this.eligibleNodes,
    required this.activeNode,
    required this.primaryDeviceId,
    required this.onSelectNode,
    required this.isDark,
  });

  final List<ClusterNode> eligibleNodes;
  final ClusterNode? activeNode;
  final String primaryDeviceId;
  final ValueChanged<ClusterNode> onSelectNode;
  final bool isDark;

  @override
  State<QuotaHostSwitcherBar> createState() => _QuotaHostSwitcherBarState();
}

class _QuotaHostSwitcherBarState extends State<QuotaHostSwitcherBar> {
  bool _menuOpen = false;

  @override
  void didUpdateWidget(covariant QuotaHostSwitcherBar oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (_menuOpen &&
        (oldWidget.activeNode?.deviceId != widget.activeNode?.deviceId ||
            widget.eligibleNodes.length <= 1)) {
      _menuOpen = false;
    }
  }

  bool _isPrimary(ClusterNode node) =>
      node.isPrimary ||
      (widget.primaryDeviceId.isNotEmpty &&
          node.deviceId == widget.primaryDeviceId);

  Widget _onlineDot() => Container(
        width: 6,
        height: 6,
        decoration: const BoxDecoration(
          shape: BoxShape.circle,
          color: BfPalette.emeraldBright,
        ),
      );

  Widget _primaryPill() => Container(
        padding: const EdgeInsets.symmetric(horizontal: 5, vertical: 1.5),
        decoration: BoxDecoration(
          color: BfPalette.cardElevated(widget.isDark),
          borderRadius: BorderRadius.circular(4),
          border: Border.all(color: BfPalette.border(widget.isDark)),
        ),
        child: Text(
          '主控',
          style: TextStyle(
            fontSize: 9.5,
            fontWeight: FontWeight.w600,
            color: BfPalette.textSecondary(widget.isDark),
          ),
        ),
      );

  @override
  Widget build(BuildContext context) {
    final List<ClusterNode> nodes = widget.eligibleNodes;
    final ClusterNode? active = widget.activeNode;
    if (nodes.isEmpty || active == null) return const SizedBox.shrink();
    final Color primaryFg = BfPalette.textPrimary(widget.isDark);
    final Color secondaryFg = BfPalette.textSecondary(widget.isDark);

    if (nodes.length == 1) {
      final String prefix = _isPrimary(active) ? '主控 · ' : '';
      return Container(
        key: const Key('mobile_quota_host_single'),
        height: 24,
        padding: const EdgeInsets.symmetric(horizontal: 2),
        child: Row(
          children: <Widget>[
            _onlineDot(),
            const SizedBox(width: 6),
            Expanded(
              child: Text(
                '$prefix${active.displayName}',
                maxLines: 1,
                overflow: TextOverflow.ellipsis,
                style: TextStyle(
                  fontSize: 11,
                  fontWeight: FontWeight.w600,
                  color: secondaryFg,
                ),
              ),
            ),
          ],
        ),
      );
    }

    return Column(
      mainAxisSize: MainAxisSize.min,
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        InkWell(
          key: const Key('mobile_quota_host_switcher'),
          borderRadius: BorderRadius.circular(8),
          onTap: () => setState(() => _menuOpen = !_menuOpen),
          child: Container(
            height: 32,
            padding: const EdgeInsets.symmetric(horizontal: 9),
            decoration: BoxDecoration(
              color: BfPalette.cardSubtle(widget.isDark),
              borderRadius: BorderRadius.circular(8),
              border: Border.all(color: BfPalette.border(widget.isDark)),
            ),
            child: Row(
              children: <Widget>[
                _onlineDot(),
                const SizedBox(width: 7),
                Expanded(
                  child: Text(
                    active.displayName,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: TextStyle(
                      fontSize: 11.5,
                      fontWeight: FontWeight.w600,
                      color: primaryFg,
                    ),
                  ),
                ),
                if (_isPrimary(active)) ...<Widget>[
                  const SizedBox(width: 6),
                  _primaryPill(),
                ],
                const SizedBox(width: 5),
                AnimatedRotation(
                  duration: const Duration(milliseconds: 140),
                  turns: _menuOpen ? 0.5 : 0.0,
                  child: BfLinearIcon(
                    BfIconKind.chevronDown,
                    size: 12.5,
                    color: secondaryFg,
                  ),
                ),
              ],
            ),
          ),
        ),
        if (_menuOpen) ...<Widget>[
          const SizedBox(height: 5),
          Container(
            key: const Key('mobile_quota_host_list'),
            constraints: const BoxConstraints(maxHeight: 132),
            decoration: BoxDecoration(
              color: BfPalette.card(widget.isDark),
              borderRadius: BorderRadius.circular(8),
              border: Border.all(color: BfPalette.border(widget.isDark)),
            ),
            child: SingleChildScrollView(
              padding: const EdgeInsets.symmetric(vertical: 3),
              child: Column(
                mainAxisSize: MainAxisSize.min,
                children: <Widget>[
                  for (final ClusterNode node in nodes)
                    InkWell(
                      key: Key('mobile_quota_host_opt_${node.deviceId}'),
                      onTap: () {
                        setState(() => _menuOpen = false);
                        widget.onSelectNode(node);
                      },
                      child: Padding(
                        padding: const EdgeInsets.symmetric(
                          horizontal: 9,
                          vertical: 6,
                        ),
                        child: Row(
                          children: <Widget>[
                            _onlineDot(),
                            const SizedBox(width: 7),
                            Expanded(
                              child: Text(
                                node.displayName,
                                maxLines: 1,
                                overflow: TextOverflow.ellipsis,
                                style: TextStyle(
                                  fontSize: 11.5,
                                  fontWeight: node.deviceId == active.deviceId
                                      ? FontWeight.w700
                                      : FontWeight.w500,
                                  color: primaryFg,
                                ),
                              ),
                            ),
                            if (_isPrimary(node)) ...<Widget>[
                              const SizedBox(width: 5),
                              _primaryPill(),
                            ],
                            if (node.deviceId == active.deviceId) ...<Widget>[
                              const SizedBox(width: 5),
                              const BfLinearIcon(BfIconKind.check, size: 12.5, color: BfPalette.sky),
                            ],
                          ],
                        ),
                      ),
                    ),
                ],
              ),
            ),
          ),
        ],
      ],
    );
  }
}

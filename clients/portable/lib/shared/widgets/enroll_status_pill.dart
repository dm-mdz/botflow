// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/account_state.dart';
import '../theme/bf_ui_primitives.dart';

/// Top discovery & target-host status capsule on [EnrollScreen].
/// Clearly distinguishes `PRIMARY` master nodes (`主节点` badge) and unreachable
/// candidates (`不可达`) so users never accidentally submit to a stale follower (`BF-370`).
class EnrollStatusPill extends StatelessWidget {
  const EnrollStatusPill({
    super.key,
    required this.acct,
    required this.activeLan,
    required this.isDark,
    required this.secondaryFg,
    required this.borderColor,
    required this.onCycleLanPeer,
    required this.onRefreshLanDiscovery,
  });

  final AccountState acct;
  final LanDiscoveredPeer? activeLan;
  final bool isDark;
  final Color secondaryFg;
  final Color borderColor;
  final VoidCallback onCycleLanPeer;
  final VoidCallback onRefreshLanDiscovery;

  @override
  Widget build(BuildContext context) {
    final bool peerReady = acct.enrolled || activeLan != null;
    final bool lanUnreachable = !acct.enrolled && activeLan?.reachable == false;
    final bool showPrimaryBadge =
        !acct.enrolled && (activeLan?.isPrimary ?? false);

    final String statusLine;
    if (acct.enrolled) {
      statusLine = acct.accountName.isNotEmpty
          ? '已连接主电脑 · ${acct.accountName}'
          : '已连接主电脑';
    } else if (activeLan != null) {
      statusLine = '已发现局域网主电脑：${activeLan!.deviceName}';
    } else {
      statusLine = '正在自动搜索同局域网主电脑…';
    }

    final Color dotColor = lanUnreachable
        ? BfPalette.amber
        : (peerReady
            ? BfPalette.emeraldBright
            : secondaryFg.withValues(alpha: 0.55));

    return Center(
      child: InkWell(
        key: const Key('enroll_lan_status_row'),
        borderRadius: BorderRadius.circular(999),
        onTap: acct.lanPeers.length > 1
            ? onCycleLanPeer
            : (!peerReady || lanUnreachable ? onRefreshLanDiscovery : null),
        child: Container(
          padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 5),
          decoration: BoxDecoration(
            color: BfPalette.cardSubtle(isDark),
            borderRadius: BorderRadius.circular(999),
            border: Border.all(
              color: lanUnreachable
                  ? BfPalette.amber.withValues(alpha: 0.55)
                  : borderColor,
            ),
          ),
          child: Row(
            mainAxisSize: MainAxisSize.min,
            children: <Widget>[
              Container(
                width: 7,
                height: 7,
                decoration: BoxDecoration(
                  color: dotColor,
                  shape: BoxShape.circle,
                ),
              ),
              const SizedBox(width: 6),
              Flexible(
                child: Text(
                  statusLine,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 12,
                    color: secondaryFg,
                    fontWeight: FontWeight.w500,
                  ),
                ),
              ),
              if (showPrimaryBadge) ...<Widget>[
                const SizedBox(width: 6),
                Container(
                  key: const Key('enroll_primary_badge'),
                  padding: const EdgeInsets.symmetric(
                    horizontal: 6,
                    vertical: 1.5,
                  ),
                  decoration: BoxDecoration(
                    color: BfPalette.emeraldBright.withValues(alpha: 0.16),
                    borderRadius: BorderRadius.circular(999),
                  ),
                  child: const Text(
                    '主节点',
                    style: TextStyle(
                      fontSize: 10.5,
                      fontWeight: FontWeight.w700,
                      color: BfPalette.emerald,
                    ),
                  ),
                ),
              ],
              if (lanUnreachable) ...<Widget>[
                const SizedBox(width: 5),
                Container(
                  key: const Key('enroll_unreachable_badge'),
                  padding: const EdgeInsets.symmetric(
                    horizontal: 5,
                    vertical: 1.5,
                  ),
                  decoration: BoxDecoration(
                    color: BfPalette.amber.withValues(alpha: 0.18),
                    borderRadius: BorderRadius.circular(999),
                  ),
                  child: const Text(
                    '不可达',
                    style: TextStyle(
                      fontSize: 10,
                      fontWeight: FontWeight.w700,
                      color: BfPalette.amber,
                    ),
                  ),
                ),
              ],
              if (acct.lanPeers.length > 1) ...<Widget>[
                const SizedBox(width: 4),
                Icon(Icons.swap_horiz_outlined, size: 14, color: secondaryFg),
              ] else if (!peerReady) ...<Widget>[
                const SizedBox(width: 4),
                Icon(
                  Icons.refresh_outlined,
                  key: const Key('enroll_lan_refresh_btn'),
                  size: 13.5,
                  color: secondaryFg,
                ),
              ],
            ],
          ),
        ),
      ),
    );
  }
}

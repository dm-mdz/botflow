// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/account_quota_helpers.dart';
import '../state/cluster_state.dart';
import '../state/model_tier_aggregator.dart';
import '../theme/bf_ui_primitives.dart';

/// Stateless thinking-tier selector footer rendered inside [ModelTierSelectorSection].
class ModelThinkingTierFooter extends StatelessWidget {
  const ModelThinkingTierFooter({
    super.key,
    required this.isDark,
    required this.tierChoices,
    required this.selectedTier,
    required this.onSelectTier,
  });

  final bool isDark;
  final List<String> tierChoices;
  final String selectedTier;
  final ValueChanged<String> onSelectTier;

  @override
  Widget build(BuildContext context) {
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color borderColor = BfPalette.border(isDark);

    return Container(
      key: const Key('model_thinking_tier_footer'),
      padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 7),
      decoration: BoxDecoration(
        color: BfPalette.cardSubtle(isDark),
        borderRadius: BorderRadius.circular(12),
        border: Border.all(color: borderColor),
      ),
      child: Row(
        children: <Widget>[
          BfLinearIcon(BfIconKind.brain, size: 14.5, color: secondaryFg),
          const SizedBox(width: 6),
          Text(
            '思考强度',
            style: TextStyle(
              fontSize: 12.5,
              fontWeight: FontWeight.w600,
              color: primaryFg,
            ),
          ),
          const SizedBox(width: 8),
          Expanded(
            child: Align(
              alignment: Alignment.centerRight,
              child: SingleChildScrollView(
                scrollDirection: Axis.horizontal,
                child: Row(
                  mainAxisSize: MainAxisSize.min,
                  children: tierChoices.map((String tier) {
                    return Padding(
                      padding: const EdgeInsets.only(left: 4),
                      child: BfSelectPill(
                        key: Key('reasoning_opt_$tier'),
                        label: formatThinkingTierPill(tier, compact: true),
                        selected: selectedTier == tier,
                        compact: true,
                        onTap: () => onSelectTier(tier),
                      ),
                    );
                  }).toList(),
                ),
              ),
            ),
          ),
        ],
      ),
    );
  }
}

/// BF-481: Stateless icon-free collapsible「工作设备」selector below「思考强度」.
class ModelExecDeviceAccordion extends StatelessWidget {
  const ModelExecDeviceAccordion({
    super.key,
    required this.isDark,
    required this.activeVendorId,
    required this.computers,
    required this.activeExecDeviceId,
    required this.expanded,
    required this.switching,
    required this.onToggleExpanded,
    this.onSelectExecDevice,
  });

  final bool isDark;
  final String activeVendorId;
  final List<ClusterNode> computers;
  final String activeExecDeviceId;
  final bool expanded;
  final bool switching;
  final VoidCallback onToggleExpanded;
  final ValueChanged<ClusterNode>? onSelectExecDevice;

  @override
  Widget build(BuildContext context) {
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final Color borderColor = BfPalette.border(isDark);
    ClusterNode? current;
    for (final ClusterNode n in computers) {
      if (n.deviceId == activeExecDeviceId) {
        current = n;
        break;
      }
    }
    final String currentLabel = current?.displayName ??
        (activeExecDeviceId.isNotEmpty ? activeExecDeviceId : '未绑定');

    return Container(
      key: const Key('model_exec_device_accordion'),
      decoration: BoxDecoration(
        color: BfPalette.cardSubtle(isDark),
        borderRadius: BorderRadius.circular(12),
        border: Border.all(color: borderColor),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          InkWell(
            key: const Key('model_exec_device_toggle'),
            borderRadius: BorderRadius.circular(12),
            onTap: onToggleExpanded,
            child: Padding(
              padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 8),
              child: Row(
                children: <Widget>[
                  Text(
                    '工作设备',
                    style: TextStyle(
                      fontSize: 12.5,
                      fontWeight: FontWeight.w600,
                      color: primaryFg,
                    ),
                  ),
                  const SizedBox(width: 8),
                  Expanded(
                    child: Text(
                      currentLabel,
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      textAlign: TextAlign.right,
                      style: TextStyle(fontSize: 11.5, color: secondaryFg),
                    ),
                  ),
                  const SizedBox(width: 6),
                  Text(
                    expanded ? '收起' : '展开',
                    style: TextStyle(fontSize: 11, color: mutedFg),
                  ),
                ],
              ),
            ),
          ),
          if (expanded)
            Padding(
              key: const Key('model_exec_device_list'),
              padding: const EdgeInsets.fromLTRB(8, 0, 8, 8),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.stretch,
                children: <Widget>[
                  Divider(color: borderColor, height: 1),
                  const SizedBox(height: 6),
                  for (final ClusterNode node in computers.where(isNodeHarnessReady))
                    () {
                      final bool isCur = node.deviceId == activeExecDeviceId;
                      final bool hasEngine = node.hasHarnessEnabled(activeVendorId);
                      final bool canPick = !isCur && node.online && hasEngine && !switching && onSelectExecDevice != null;
                      final String stateHint = !node.online ? '离线' : (!hasEngine ? '未启用引擎' : (isCur ? '当前' : '${node.rttMs}ms'));
                      return InkWell(
                        key: Key('model_exec_device_opt_${node.deviceId}'),
                        borderRadius: BorderRadius.circular(8),
                        onTap: canPick ? () => onSelectExecDevice!(node) : null,
                        child: Opacity(
                          opacity: (node.online && hasEngine) || isCur ? 1.0 : 0.52,
                          child: Container(
                            margin: const EdgeInsets.only(bottom: 4),
                            padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 6),
                            decoration: BoxDecoration(
                              color: isCur ? BfPalette.sky.withValues(alpha: isDark ? 0.18 : 0.10) : BfPalette.card(isDark),
                              borderRadius: BorderRadius.circular(8),
                              border: Border.all(color: isCur ? BfPalette.sky.withValues(alpha: 0.55) : borderColor),
                            ),
                            child: Row(
                              children: <Widget>[
                                Expanded(
                                  child: Text(
                                    '${node.displayName} · ${node.osLabel}',
                                    maxLines: 1,
                                    overflow: TextOverflow.ellipsis,
                                    style: TextStyle(fontSize: 12, fontWeight: isCur ? FontWeight.w600 : FontWeight.w500, color: primaryFg),
                                  ),
                                ),
                                const SizedBox(width: 6),
                                Text(
                                  stateHint,
                                  style: TextStyle(
                                    fontSize: 11,
                                    color: isCur ? BfPalette.sky : (node.online && hasEngine ? BfPalette.emeraldBright : mutedFg),
                                  ),
                                ),
                              ],
                            ),
                          ),
                        ),
                      );
                    }(),
                ],
              ),
            ),
        ],
      ),
    );
  }
}

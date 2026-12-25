// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/cluster_state.dart';
import '../state/model_tier_aggregator.dart';
import '../theme/bf_ui_primitives.dart';
import 'composer_floating_popover.dart';

/// Footer section of [ComposerModelPopover] matching Desktop `ComposerModelPopover.svelte`:
/// - `思考强度` segmented radio bar (`低 / 中 / 高 / 超高`)
/// - `响应档位` segmented radio bar (`标准 / Fast / Flex`, when supported)
/// - Collapsible `工作设备` accordion listing online desktop compute nodes.
class ComposerModelPopoverFooter extends StatelessWidget {
  const ComposerModelPopoverFooter({
    super.key,
    required this.vendorId,
    required this.tierChoices,
    required this.selectedTier,
    required this.hasServiceTier,
    required this.selectedServiceTier,
    required this.computers,
    required this.activeExecDeviceId,
    required this.deviceListOpen,
    required this.switchingDevice,
    required this.onSelectTier,
    required this.onSelectServiceTier,
    required this.onToggleDeviceList,
    required this.onSelectExecDevice,
    this.onRefreshDevices,
    this.loadingDevices = false,
  });

  final String vendorId;
  final List<String> tierChoices;
  final String selectedTier;
  final bool hasServiceTier;
  final String selectedServiceTier;
  final List<ClusterNode> computers;
  final String activeExecDeviceId;
  final bool deviceListOpen;
  final bool switchingDevice;
  final ValueChanged<String> onSelectTier;
  final ValueChanged<String> onSelectServiceTier;
  final VoidCallback onToggleDeviceList;
  final ValueChanged<ClusterNode> onSelectExecDevice;
  final VoidCallback? onRefreshDevices;
  final bool loadingDevices;

  Widget _buildSegmentedControl({
    required bool isDark,
    required List<Widget> segments,
  }) {
    return Container(
      padding: const EdgeInsets.all(2),
      decoration: BoxDecoration(
        color: BfPalette.cardElevated(isDark),
        borderRadius: BorderRadius.circular(9),
        border: Border.all(color: BfPalette.borderSubtle(isDark)),
      ),
      child: Row(mainAxisSize: MainAxisSize.min, children: segments),
    );
  }

  Widget _buildSegmentBtn({
    required Key btnKey,
    required bool isDark,
    required bool active,
    required String label,
    required VoidCallback onTap,
    bool fastStyle = false,
    bool flexStyle = false,
    BfIconKind? icon,
    String? tooltip,
  }) {
    final Color bg;
    final Color border;
    final Color fg;
    if (active) {
      if (fastStyle) {
        bg = BfPalette.amber.withValues(alpha: isDark ? 0.20 : 0.14);
        border = BfPalette.amber;
        fg = BfPalette.amber;
      } else if (flexStyle) {
        bg = BfPalette.emeraldBright.withValues(alpha: isDark ? 0.18 : 0.12);
        border = BfPalette.emeraldBright;
        fg = BfPalette.emeraldBright;
      } else {
        bg = BfPalette.surfaceCard(isDark);
        border = BfPalette.sky;
        fg = BfPalette.sky;
      }
    } else {
      bg = Colors.transparent;
      border = Colors.transparent;
      fg = BfPalette.textSecondary(isDark);
    }

    Widget button = Material(
      color: bg,
      shape: RoundedRectangleBorder(
        borderRadius: BorderRadius.circular(7),
        side: BorderSide(color: border),
      ),
      clipBehavior: Clip.antiAlias,
      child: InkWell(
        key: btnKey,
        onTap: onTap,
        child: Padding(
          padding: const EdgeInsets.symmetric(horizontal: 7, vertical: 4.5),
          child: Row(
            mainAxisSize: MainAxisSize.min,
            mainAxisAlignment: MainAxisAlignment.center,
            children: <Widget>[
              if (icon != null) ...<Widget>[
                BfLinearIcon(icon, size: 11, strokeWidth: 1.9, color: fg),
                const SizedBox(width: 2.5),
              ],
              Flexible(
                child: Text(
                  label,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 11.5,
                    fontWeight: active ? FontWeight.w600 : FontWeight.w500,
                    color: fg,
                  ),
                ),
              ),
            ],
          ),
        ),
      ),
    );
    if (tooltip != null && tooltip.isNotEmpty) {
      button = Tooltip(message: tooltip, child: button);
    }
    return Flexible(child: button);
  }

  Widget _buildExecDeviceSection(bool isDark) {
    // BF-692 Single UI Visibility Law: permanently render working device bar
    // listing all `can_run_bot` compute nodes (offline greyed, never hidden).
    final List<ClusterNode> computeNodes =
        computers.where((ClusterNode n) => n.canRunBot).toList();
    final String activeId = activeExecDeviceId.trim();
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    ClusterNode? currentNode;
    for (final ClusterNode n in computeNodes) {
      if (n.deviceId == activeId) {
        currentNode = n;
        break;
      }
    }
    if (currentNode == null && activeId.isNotEmpty) {
      for (final ClusterNode n in computers) {
        if (n.deviceId == activeId) {
          currentNode = n;
          break;
        }
      }
    }
    if (currentNode == null && computeNodes.isNotEmpty) {
      currentNode = computeNodes.firstWhere(
        (ClusterNode n) => n.isPrimary,
        orElse: () => computeNodes.first,
      );
    }
    final String currentLabel = switchingDevice
        ? '切换中…'
        : (currentNode?.displayName ??
            (activeId.isNotEmpty ? activeId : '未选择设备'));

    return Column(
      key: const Key('model_exec_device_accordion'),
      mainAxisSize: MainAxisSize.min,
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        Material(
          color: BfPalette.cardElevated(isDark),
          shape: RoundedRectangleBorder(
            borderRadius: BorderRadius.circular(9),
            side: BorderSide(
              color: deviceListOpen
                  ? BfPalette.borderStrong(isDark)
                  : BfPalette.borderSubtle(isDark),
            ),
          ),
          clipBehavior: Clip.antiAlias,
          child: InkWell(
            key: const Key('model_exec_device_toggle'),
            onTap: onToggleDeviceList,
            child: Padding(
              padding: const EdgeInsets.symmetric(horizontal: 9, vertical: 6.5),
              child: Row(
                children: <Widget>[
                  BfLinearIcon(
                    deviceListOpen
                        ? BfIconKind.chevronDown
                        : BfIconKind.chevronRight,
                    size: 13,
                    color: deviceListOpen ? primaryFg : secondaryFg,
                  ),
                  const SizedBox(width: 5),
                  Text(
                    '工作设备',
                    style: TextStyle(
                      fontSize: 12,
                      fontWeight: FontWeight.w600,
                      color: deviceListOpen ? primaryFg : secondaryFg,
                    ),
                  ),
                  const SizedBox(width: 8),
                  Expanded(
                    child: Text(
                      currentLabel,
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      textAlign: TextAlign.right,
                      style: TextStyle(fontSize: 11.5, color: mutedFg),
                    ),
                  ),
                ],
              ),
            ),
          ),
        ),
        if (deviceListOpen)
          ConstrainedBox(
            key: const Key('model_exec_device_list'),
            constraints: const BoxConstraints(maxHeight: 118),
            child: SingleChildScrollView(
              padding: const EdgeInsets.only(top: 4),
              child: Column(
                mainAxisSize: MainAxisSize.min,
                crossAxisAlignment: CrossAxisAlignment.stretch,
                children: <Widget>[
                  for (final ClusterNode node in computeNodes)
                    () {
                      final bool active = node.deviceId == activeExecDeviceId;
                      final bool offline = !node.online;
                      final bool hasEngine = node.isVendorReadyFor(vendorId);
                      final bool canPick =
                          !active && !offline && hasEngine && !switchingDevice;
                      final String tag = offline
                          ? '离线'
                          : (!hasEngine
                              ? '未配置该引擎'
                              : (node.isPrimary ? '本机' : ''));
                      return Padding(
                        padding: const EdgeInsets.only(bottom: 2),
                        child: Opacity(
                          opacity:
                              (!offline && hasEngine) || active ? 1.0 : 0.5,
                          child: Material(
                            color: active
                                ? BfPalette.sky.withValues(
                                    alpha: isDark ? 0.16 : 0.10,
                                  )
                                : Colors.transparent,
                            shape: RoundedRectangleBorder(
                              borderRadius: BorderRadius.circular(7),
                              side: BorderSide(
                                color: active
                                    ? BfPalette.sky.withValues(alpha: 0.45)
                                    : Colors.transparent,
                              ),
                            ),
                            clipBehavior: Clip.antiAlias,
                            child: InkWell(
                              key: Key('model_exec_device_opt_${node.deviceId}'),
                              onTap:
                                  canPick ? () => onSelectExecDevice(node) : null,
                              child: Padding(
                                padding: const EdgeInsets.symmetric(
                                  horizontal: 9,
                                  vertical: 6,
                                ),
                                child: Row(
                                  children: <Widget>[
                                    Expanded(
                                      child: Text(
                                        node.displayName,
                                        maxLines: 1,
                                        overflow: TextOverflow.ellipsis,
                                        style: TextStyle(
                                          fontSize: 12,
                                          fontWeight: active
                                              ? FontWeight.w600
                                              : FontWeight.w500,
                                          color: active
                                              ? BfPalette.sky
                                              : secondaryFg,
                                        ),
                                      ),
                                    ),
                                    if (tag.isNotEmpty) ...<Widget>[
                                      const SizedBox(width: 6),
                                      Text(
                                        tag,
                                        style: TextStyle(
                                          fontSize: 10.5,
                                          color: mutedFg,
                                        ),
                                      ),
                                    ],
                                    if (active) ...<Widget>[
                                      const SizedBox(width: 5),
                                      const BfLinearIcon(
                                        BfIconKind.check,
                                        size: 13,
                                        color: BfPalette.sky,
                                      ),
                                    ],
                                  ],
                                ),
                              ),
                            ),
                          ),
                        ),
                      );
                    }(),
                  if (computeNodes.isEmpty)
                    Padding(
                      key: const Key('model_exec_device_empty_row'),
                      padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 4),
                      child: Row(
                        children: <Widget>[
                          Expanded(
                            child: Text(
                              loadingDevices ? '正在同步设备列表…' : '暂无可切换工作设备',
                              maxLines: 1,
                              overflow: TextOverflow.ellipsis,
                              style: TextStyle(fontSize: 11, color: mutedFg),
                            ),
                          ),
                          if (onRefreshDevices != null)
                            InkWell(
                              key: const Key('model_exec_device_refresh_btn'),
                              onTap: loadingDevices ? null : onRefreshDevices,
                              borderRadius: BorderRadius.circular(6),
                              child: Padding(
                                padding: const EdgeInsets.symmetric(
                                  horizontal: 6,
                                  vertical: 3,
                                ),
                                child: Text(
                                  '刷新',
                                  style: TextStyle(
                                    fontSize: 11,
                                    fontWeight: FontWeight.w600,
                                    color: loadingDevices ? mutedFg : BfPalette.sky,
                                  ),
                                ),
                              ),
                            ),
                        ],
                      ),
                    ),
                ],
              ),
            ),
          ),
      ],
    );
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final bool hasMultiTiers = tierChoices.length > 1;

    return Padding(
      padding: const EdgeInsets.fromLTRB(12, 10, 12, 11),
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          if (hasMultiTiers)
            Row(
              key: const Key('model_thinking_tier_footer'),
              children: <Widget>[
                BfLinearIcon(BfIconKind.brain, size: 13.5, color: secondaryFg),
                const SizedBox(width: 5),
                Text(
                  '思考强度',
                  style: TextStyle(
                    fontSize: 12,
                    fontWeight: FontWeight.w600,
                    color: secondaryFg,
                  ),
                ),
                const SizedBox(width: 8),
                Expanded(
                  child: Align(
                    alignment: Alignment.centerRight,
                    child: _buildSegmentedControl(
                      isDark: isDark,
                      segments: <Widget>[
                        for (final String tier in tierChoices)
                          _buildSegmentBtn(
                            btnKey: Key('reasoning_opt_$tier'),
                            isDark: isDark,
                            active: selectedTier == tier,
                            label: formatThinkingTierPill(tier, compact: true),
                            onTap: () => onSelectTier(tier),
                          ),
                      ],
                    ),
                  ),
                ),
              ],
            ),
          if (hasServiceTier) ...<Widget>[
            if (hasMultiTiers) const SizedBox(height: 8),
            Row(
              key: const Key('composer_service_tier_section'),
              children: <Widget>[
                BfLinearIcon(BfIconKind.zap, size: 13.5, color: secondaryFg),
                const SizedBox(width: 5),
                Text(
                  '响应档位',
                  style: TextStyle(
                    fontSize: 12,
                    fontWeight: FontWeight.w600,
                    color: secondaryFg,
                  ),
                ),
                const SizedBox(width: 8),
                Expanded(
                  child: Align(
                    alignment: Alignment.centerRight,
                    child: _buildSegmentedControl(
                      isDark: isDark,
                      segments: <Widget>[
                        _buildSegmentBtn(
                          btnKey: const Key('composer_service_tier_standard'),
                          isDark: isDark,
                          active: selectedServiceTier.isEmpty ||
                              selectedServiceTier == 'default',
                          label: '标准',
                          onTap: () => onSelectServiceTier(''),
                        ),
                        _buildSegmentBtn(
                          btnKey: const Key('composer_service_tier_fast'),
                          isDark: isDark,
                          active: selectedServiceTier == 'fast',
                          label: 'Fast',
                          icon: BfIconKind.zap,
                          fastStyle: true,
                          onTap: () => onSelectServiceTier('fast'),
                        ),
                        _buildSegmentBtn(
                          btnKey: const Key('composer_service_tier_flex'),
                          isDark: isDark,
                          active: selectedServiceTier == 'flex',
                          label: 'Flex',
                          icon: BfIconKind.leaf,
                          flexStyle: true,
                          tooltip: 'Flex 弹性节能：低优先弹性算力，适合非紧急任务',
                          onTap: () => onSelectServiceTier('flex'),
                        ),
                      ],
                    ),
                  ),
                ),
              ],
            ),
          ],
          if (hasMultiTiers || hasServiceTier) ...<Widget>[
            const SizedBox(height: 9),
            ComposerPopoverHairline(isDark: isDark),
            const SizedBox(height: 9),
          ],
          _buildExecDeviceSection(isDark),
        ],
      ),
    );
  }
}

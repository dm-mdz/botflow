// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/cluster_state.dart';
import '../theme/bf_ui_primitives.dart';

/// Smart remote connection mode determined by device GUI capability (`BF-482`).
enum DeviceConnectMode {
  remote,
  terminal,
}

/// Square 2x2 device card 1:1 aligned with Desktop `DeviceSquareCard.svelte` (`BF-482`):
/// - Top-left: online emerald / offline gray dot + optional `本机`/`SSH` chip
/// - Top-right: managed authorization checkbox (locked checked on current primary exec node)
/// - Center: device form icon + bold hostname + OS & latency/offline meta
/// - Bottom: full-width `远程控制连接` button routing GUI -> remote desktop, headless -> terminal.
class DeviceSquareCard extends StatelessWidget {
  const DeviceSquareCard({
    super.key,
    required this.node,
    required this.managed,
    required this.isCurrent,
    required this.onToggleManaged,
    required this.onConnect,
    this.saving = false,
  });

  final ClusterNode node;
  final bool managed;
  final bool isCurrent;
  final ValueChanged<bool> onToggleManaged;
  final void Function(ClusterNode node, DeviceConnectMode mode) onConnect;
  final bool saving;

  bool get isHeadless {
    if (node.headless) {
      return true;
    }
    final String lower = node.osLabel.toLowerCase();
    return lower.contains('headless') || lower.contains('no-gui');
  }

  DeviceConnectMode get connectMode =>
      isHeadless ? DeviceConnectMode.terminal : DeviceConnectMode.remote;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final String onlineTag =
        node.online ? (node.rttMs > 0 ? '${node.rttMs}ms' : '在线') : '离线';
    final bool canConnect = node.online &&
        (isHeadless || node.allowDesktopTakeover);

    return Opacity(
      opacity: node.online ? 1.0 : 0.72,
      child: Container(
        key: Key('device_square_card_${node.deviceId}'),
        padding: const EdgeInsets.all(10),
        decoration: BoxDecoration(
          color: BfPalette.card(isDark),
          borderRadius: BorderRadius.circular(12),
          border: Border.all(
            color: managed
                ? BfPalette.sky.withValues(alpha: isDark ? 0.55 : 0.45)
                : BfPalette.border(isDark),
          ),
        ),
        child: Column(
          mainAxisAlignment: MainAxisAlignment.spaceBetween,
          crossAxisAlignment: CrossAxisAlignment.stretch,
          children: <Widget>[
            // Top bar: online dot + chip (left) & managed checkbox (right)
            Row(
              children: <Widget>[
                Container(
                  width: 7.5,
                  height: 7.5,
                  decoration: BoxDecoration(
                    color: node.online ? BfPalette.emeraldBright : mutedFg,
                    shape: BoxShape.circle,
                  ),
                ),
                if (node.isPrimary || isHeadless) ...<Widget>[
                  const SizedBox(width: 5),
                  Container(
                    padding: const EdgeInsets.symmetric(
                      horizontal: 5.5,
                      vertical: 1.5,
                    ),
                    decoration: BoxDecoration(
                      color: BfPalette.cardElevated(isDark),
                      borderRadius: BorderRadius.circular(999),
                    ),
                    child: Text(
                      node.isPrimary ? '本机' : 'SSH',
                      style: TextStyle(
                        fontSize: 9.5,
                        fontWeight: FontWeight.w600,
                        color: mutedFg,
                      ),
                    ),
                  ),
                ],
                const Spacer(),
                Tooltip(
                  message: isCurrent ? '当前主运行设备默认已纳管' : '勾选允许 Bot 纳管此设备',
                  child: SizedBox(
                    width: 20,
                    height: 20,
                    child: Checkbox(
                      key: Key('device_managed_chk_${node.deviceId}'),
                      value: managed,
                      materialTapTargetSize: MaterialTapTargetSize.shrinkWrap,
                      visualDensity: VisualDensity.compact,
                      onChanged: (isCurrent || saving)
                          ? null
                          : (bool? checked) {
                              if (checked != null) {
                                onToggleManaged(checked);
                              }
                            },
                    ),
                  ),
                ),
              ],
            ),

            // Center icon + hostname + OS/status
            Expanded(
              child: Column(
                mainAxisAlignment: MainAxisAlignment.center,
                mainAxisSize: MainAxisSize.min,
                children: <Widget>[
                  Container(
                    width: 34,
                    height: 34,
                    decoration: BoxDecoration(
                      color: BfPalette.cardElevated(isDark),
                      borderRadius: BorderRadius.circular(10),
                      border: Border.all(color: BfPalette.border(isDark)),
                    ),
                    alignment: Alignment.center,
                    child: Icon(
                      bfDeviceFormIcon(
                        displayName: node.displayName,
                        osLabel: node.osLabel,
                        formFactor: node.formFactor.wireValue,
                        headless: isHeadless,
                      ),
                      size: 18,
                      color: node.online ? primaryFg : secondaryFg,
                    ),
                  ),
                  const SizedBox(height: 5),
                  Text(
                    node.displayName,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    textAlign: TextAlign.center,
                    style: TextStyle(
                      fontSize: 12,
                      fontWeight: FontWeight.w600,
                      color: primaryFg,
                    ),
                  ),
                  const SizedBox(height: 1),
                  Text(
                    '${node.osLabel} · $onlineTag',
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    textAlign: TextAlign.center,
                    style: TextStyle(
                      fontSize: 10,
                      color: node.online ? BfPalette.emeraldBright : mutedFg,
                    ),
                  ),
                ],
              ),
            ),

            // Bottom smart connect button (GUI -> remote, headless -> terminal)
            Opacity(
              opacity: canConnect ? 1.0 : 0.45,
              child: Material(
                color: BfPalette.cardElevated(isDark),
                shape: RoundedRectangleBorder(
                  borderRadius: BorderRadius.circular(8),
                  side: BorderSide(color: BfPalette.border(isDark)),
                ),
                clipBehavior: Clip.antiAlias,
                child: InkWell(
                  key: Key('device_connect_btn_${node.deviceId}'),
                  onTap: canConnect ? () => onConnect(node, connectMode) : null,
                  child: Padding(
                    padding: const EdgeInsets.symmetric(
                      horizontal: 6,
                      vertical: 6,
                    ),
                    child: Row(
                      mainAxisAlignment: MainAxisAlignment.center,
                      children: <Widget>[
                        BfLinearIcon(
                          isHeadless
                              ? BfIconKind.terminal
                              : BfIconKind.remoteScreen,
                          size: 12.5,
                          color: primaryFg,
                        ),
                        const SizedBox(width: 4),
                        Flexible(
                          child: Text(
                            '远程控制连接',
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(
                              fontSize: 11,
                              fontWeight: FontWeight.w600,
                              color: primaryFg,
                            ),
                          ),
                        ),
                      ],
                    ),
                  ),
                ),
              ),
            ),
          ],
        ),
      ),
    );
  }
}

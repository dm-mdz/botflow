// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../../shared/state/cluster_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';

/// Online/offline cluster computer card rendered inside [PhoneMeDevicesTab] grid.
class PhoneComputerGridCard extends StatelessWidget {
  const PhoneComputerGridCard({
    super.key,
    required this.node,
    required this.boundBotsCount,
    required this.headless,
    required this.canSetPrimary,
    required this.isPendingPrimary,
    required this.onTapCard,
    required this.onConnect,
    this.onSetPrimary,
  });

  final ClusterNode node;
  final int boundBotsCount;
  final bool headless;
  final bool canSetPrimary;
  final bool isPendingPrimary;
  final VoidCallback onTapCard;
  final VoidCallback onConnect;
  final VoidCallback? onSetPrimary;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final bool canConnect =
        node.online && (headless || node.allowDesktopTakeover);
    final String statusText =
        node.online ? (node.rttMs > 0 ? '${node.rttMs}ms' : '在线') : '离线';
    final String roleTag = node.isPrimary
        ? '主电脑'
        : (isPendingPrimary
            ? '切主中'
            : (headless ? 'SSH' : (boundBotsCount > 0 ? '执行机' : '算力')));

    return Opacity(
      opacity: node.online ? 1.0 : 0.68,
      child: BfSurfaceCard(
        key: Key('phone_device_card_${node.deviceId}'),
        darkMode: isDark,
        borderRadius: 16,
        padding: const EdgeInsets.all(11),
        borderColor: node.isPrimary
            ? BfPalette.brandOrange.withValues(alpha: isDark ? 0.50 : 0.40)
            : BfPalette.border(isDark),
        onTap: onTapCard,
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.stretch,
          children: <Widget>[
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
                const SizedBox(width: 5),
                Container(
                  padding: const EdgeInsets.symmetric(
                    horizontal: 6,
                    vertical: 1.5,
                  ),
                  decoration: BoxDecoration(
                    color: node.isPrimary
                        ? BfPalette.brandOrange.withValues(alpha: 0.14)
                        : BfPalette.cardSubtle(isDark),
                    borderRadius: BorderRadius.circular(999),
                  ),
                  child: Text(
                    roleTag,
                    style: TextStyle(
                      fontSize: 9.5,
                      fontWeight: FontWeight.w600,
                      color:
                          node.isPrimary ? BfPalette.brandOrange : secondaryFg,
                    ),
                  ),
                ),
                const Spacer(),
                Text(
                  statusText,
                  style: TextStyle(
                    fontSize: 10,
                    fontFamily: 'monospace',
                    color: node.online ? BfPalette.emeraldBright : mutedFg,
                  ),
                ),
              ],
            ),
            Expanded(
              child: Column(
                mainAxisAlignment: MainAxisAlignment.center,
                children: <Widget>[
                  Container(
                    width: 36,
                    height: 36,
                    decoration: BoxDecoration(
                      color: BfPalette.cardElevated(isDark),
                      borderRadius: BorderRadius.circular(11),
                      border: Border.all(color: BfPalette.border(isDark)),
                    ),
                    alignment: Alignment.center,
                    child: Icon(
                      bfDeviceFormIcon(
                        displayName: node.displayName,
                        osLabel: node.osLabel,
                        formFactor: node.formFactor.wireValue,
                        headless: headless,
                      ),
                      size: 19,
                      color: node.online ? primaryFg : secondaryFg,
                    ),
                  ),
                  const SizedBox(height: 6),
                  Text(
                    node.displayName,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    textAlign: TextAlign.center,
                    style: TextStyle(
                      fontSize: 12.5,
                      fontWeight: FontWeight.w700,
                      color: primaryFg,
                    ),
                  ),
                  const SizedBox(height: 2),
                  Text(
                    boundBotsCount > 0
                        ? '${node.osLabel} · $boundBotsCount 位 Bot'
                        : node.osLabel,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    textAlign: TextAlign.center,
                    style: TextStyle(fontSize: 10.5, color: secondaryFg),
                  ),
                ],
              ),
            ),
            Opacity(
              opacity: canConnect ? 1.0 : 0.62,
              child: Material(
                color: BfPalette.cardElevated(isDark),
                shape: RoundedRectangleBorder(
                  borderRadius: BorderRadius.circular(9),
                  side: BorderSide(color: BfPalette.border(isDark)),
                ),
                clipBehavior: Clip.antiAlias,
                child: InkWell(
                  key: Key('phone_device_connect_btn_${node.deviceId}'),
                  onTap: canConnect ? onConnect : null,
                  child: Padding(
                    padding: const EdgeInsets.symmetric(
                      horizontal: 6,
                      vertical: 6.5,
                    ),
                    child: Row(
                      mainAxisAlignment: MainAxisAlignment.center,
                      children: <Widget>[
                        BfLinearIcon(
                          canConnect
                              ? (headless
                                  ? BfIconKind.terminal
                                  : BfIconKind.remoteScreen)
                              : (node.online
                                  ? BfIconKind.lock
                                  : BfIconKind.alertCircle),
                          size: 12.5,
                          color: canConnect ? primaryFg : secondaryFg,
                        ),
                        const SizedBox(width: 4),
                        Flexible(
                          child: Text(
                            canConnect
                                ? (headless ? '终端连接' : '远程桌面')
                                : (node.online ? '未开启远控' : '已离线'),
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(
                              fontSize: 11,
                              fontWeight: FontWeight.w600,
                              color: canConnect ? primaryFg : secondaryFg,
                            ),
                          ),
                        ),
                      ],
                    ),
                  ),
                ),
              ),
            ),
            if (canSetPrimary && onSetPrimary != null) ...<Widget>[
              const SizedBox(height: 5),
              Material(
                color: BfPalette.brandOrange.withValues(alpha: 0.12),
                shape: RoundedRectangleBorder(
                  borderRadius: BorderRadius.circular(9),
                  side: BorderSide(
                    color: BfPalette.brandOrange.withValues(alpha: 0.35),
                  ),
                ),
                clipBehavior: Clip.antiAlias,
                child: InkWell(
                  key: Key('phone_device_set_primary_btn_${node.deviceId}'),
                  onTap: isPendingPrimary ? null : onSetPrimary,
                  child: Padding(
                    padding: const EdgeInsets.symmetric(
                      horizontal: 6,
                      vertical: 5,
                    ),
                    child: Text(
                      isPendingPrimary ? '切主中…' : '设为主设备',
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      textAlign: TextAlign.center,
                      style: const TextStyle(
                        fontSize: 10.5,
                        fontWeight: FontWeight.w600,
                        color: BfPalette.brandOrange,
                      ),
                    ),
                  ),
                ),
              ),
            ],
          ],
        ),
      ),
    );
  }
}

/// Label-value metadata row shown inside the computer detail bottom sheet.
class PhoneDeviceDetailMetaRow extends StatelessWidget {
  const PhoneDeviceDetailMetaRow({
    super.key,
    required this.label,
    required this.value,
    required this.primaryFg,
    required this.secondaryFg,
  });

  final String label;
  final String value;
  final Color primaryFg;
  final Color secondaryFg;

  @override
  Widget build(BuildContext context) {
    return Padding(
      padding: const EdgeInsets.symmetric(vertical: 4),
      child: Row(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          SizedBox(
            width: 84,
            child: Text(
              label,
              style: TextStyle(fontSize: 12, color: secondaryFg),
            ),
          ),
          Expanded(
            child: Text(
              value,
              style: TextStyle(
                fontSize: 12,
                fontWeight: FontWeight.w600,
                color: primaryFg,
              ),
            ),
          ),
        ],
      ),
    );
  }
}

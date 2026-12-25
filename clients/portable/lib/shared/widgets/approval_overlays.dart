// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../theme/bf_ui_primitives.dart';

/// Non-blocking amber countdown banner shown after primary device unreachable >= 30s.
/// Portable phone/tablet NEVER renders a "Promote self to primary" button.
class PrimaryUnreachableBanner extends StatelessWidget {
  const PrimaryUnreachableBanner({
    super.key,
    required this.visible,
    required this.countdownSeconds,
    required this.onInspectDevices,
  });

  final bool visible;
  final int countdownSeconds;
  final VoidCallback onInspectDevices;

  @override
  Widget build(BuildContext context) {
    if (!visible) {
      return const SizedBox.shrink();
    }
    final bool isDark = BfPalette.isDark(context);
    return Container(
      key: const Key('primary_unreachable_banner'),
      width: double.infinity,
      padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 8),
      decoration: BoxDecoration(
        color: isDark
            ? BfPalette.amber.withValues(alpha: 0.16)
            : const Color(0xFFFEF3C7),
        border: Border(
          bottom: BorderSide(color: BfPalette.amber.withValues(alpha: 0.35)),
        ),
      ),
      child: Row(
        children: <Widget>[
          const BfLinearIcon(
            BfIconKind.alertCircle,
            size: 16,
            color: BfPalette.amber,
          ),
          const SizedBox(width: 8),
          Expanded(
            child: Text(
              '主设备暂时离线 · 自动切换倒计时 ${countdownSeconds}s',
              style: TextStyle(
                color: isDark
                    ? const Color(0xFFFDE68A)
                    : const Color(0xFF92400E),
                fontWeight: FontWeight.w600,
                fontSize: 12,
              ),
            ),
          ),
          TextButton(
            onPressed: onInspectDevices,
            child: const Text('查看设备'),
          ),
        ],
      ),
    );
  }
}

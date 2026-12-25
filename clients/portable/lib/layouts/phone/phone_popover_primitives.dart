import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../../shared/theme/bf_ui_primitives.dart';

const double kPhonePopoverEdgePad = 12.0;
const double kPhonePopoverAnchorGap = 4.0;

/// Anchored floating popover layout delegate aligning to [anchorRect] right edge
/// and flipping cleanly upward when near the bottom of the viewport.
class AnchoredPopoverLayoutDelegate extends SingleChildLayoutDelegate {
  const AnchoredPopoverLayoutDelegate({
    required this.anchorRect,
    required this.viewPadding,
    required this.menuWidth,
  });

  final Rect? anchorRect;
  final EdgeInsets viewPadding;
  final double menuWidth;

  @override
  BoxConstraints getConstraintsForChild(BoxConstraints constraints) {
    final double maxW = math.max(
      140.0,
      math.min(menuWidth, constraints.maxWidth - kPhonePopoverEdgePad * 2),
    );
    final double minTop = viewPadding.top + 8.0;
    final double maxBottom =
        constraints.maxHeight - viewPadding.bottom - kPhonePopoverEdgePad;
    final double maxH = math.max(140.0, maxBottom - minTop);
    return BoxConstraints(
      minWidth: maxW,
      maxWidth: maxW,
      maxHeight: maxH,
    );
  }

  @override
  Offset getPositionForChild(Size size, Size childSize) {
    final double maxLeft = math.max(
      kPhonePopoverEdgePad,
      size.width - childSize.width - kPhonePopoverEdgePad,
    );
    final double rawLeft = anchorRect != null
        ? anchorRect!.right - childSize.width
        : size.width - childSize.width - 14.0;
    final double dx = rawLeft.clamp(kPhonePopoverEdgePad, maxLeft);

    final double minTop = viewPadding.top + 8.0;
    final double maxBottom =
        size.height - viewPadding.bottom - kPhonePopoverEdgePad;
    final double maxTop = math.max(minTop, maxBottom - childSize.height);

    double dy;
    if (anchorRect != null) {
      final double belowTop = anchorRect!.bottom + kPhonePopoverAnchorGap;
      final double aboveTop =
          anchorRect!.top - kPhonePopoverAnchorGap - childSize.height;
      if (belowTop + childSize.height <= maxBottom) {
        dy = belowTop;
      } else if (aboveTop >= minTop) {
        dy = aboveTop;
      } else {
        final double spaceBelow = maxBottom - belowTop;
        final double spaceAbove =
            anchorRect!.top - kPhonePopoverAnchorGap - minTop;
        dy = spaceBelow >= spaceAbove ? belowTop : aboveTop;
      }
    } else {
      dy = (size.height - childSize.height) * 0.34;
    }
    return Offset(dx, dy.clamp(minTop, maxTop));
  }

  @override
  bool shouldRelayout(covariant AnchoredPopoverLayoutDelegate oldDelegate) =>
      oldDelegate.anchorRect != anchorRect ||
      oldDelegate.viewPadding != viewPadding ||
      oldDelegate.menuWidth != menuWidth;
}

/// Subtle 0.5pt hairline divider matching Desktop context menu separators.
class PopoverGroupDivider extends StatelessWidget {
  const PopoverGroupDivider({super.key, required this.isDark});

  final bool isDark;

  @override
  Widget build(BuildContext context) {
    return Container(
      height: 0.5,
      margin: const EdgeInsets.symmetric(horizontal: 6, vertical: 3),
      color: BfPalette.border(isDark),
    );
  }
}

/// Single compact row inside an anchored floating popover menu.
class PopoverMenuItemRow extends StatelessWidget {
  const PopoverMenuItemRow({
    super.key,
    required this.icon,
    required this.label,
    required this.isDark,
    required this.onTap,
    this.iconColor,
    this.danger = false,
    this.trailing,
  });

  final BfIconKind icon;
  final String label;
  final bool isDark;
  final VoidCallback onTap;
  final Color? iconColor;
  final bool danger;
  final Widget? trailing;

  @override
  Widget build(BuildContext context) {
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color fg = danger ? BfPalette.rose : primaryFg;
    final Color resolvedIconColor = iconColor ??
        (danger ? BfPalette.rose : primaryFg.withValues(alpha: 0.82));

    return InkWell(
      borderRadius: BorderRadius.circular(8),
      hoverColor: danger
          ? BfPalette.rose.withValues(alpha: isDark ? 0.16 : 0.08)
          : null,
      splashColor: danger
          ? BfPalette.rose.withValues(alpha: isDark ? 0.20 : 0.10)
          : null,
      onTap: onTap,
      child: ConstrainedBox(
        constraints: const BoxConstraints(minHeight: 36),
        child: Padding(
          padding: const EdgeInsets.symmetric(horizontal: 9, vertical: 7),
          child: Row(
            children: <Widget>[
              BfLinearIcon(
                icon,
                size: 14.5,
                strokeWidth: 1.7,
                color: resolvedIconColor,
              ),
              const SizedBox(width: 9),
              Expanded(
                child: Text(
                  label,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 13.5,
                    fontWeight: FontWeight.w500,
                    color: fg,
                  ),
                ),
              ),
              if (trailing != null) ...<Widget>[
                const SizedBox(width: 6),
                trailing!,
              ],
            ],
          ),
        ),
      ),
    );
  }
}

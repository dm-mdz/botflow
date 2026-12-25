import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../theme/bf_ui_primitives.dart';

const double kComposerPopoverEdgeMargin = 12.0;
const double kComposerPopoverAnchorGap = 8.0;
const double kComposerPopoverRadius = 15.0;

/// Horizontal alignment of an anchored floating composer popover relative to its trigger.
enum ComposerPopoverAlign { left, right }

/// Measures the global rect of [triggerContext] safely, falling back to a bottom-bar
/// anchor rect if detached or unlaid-out.
Rect resolveComposerAnchorRect(
  BuildContext triggerContext, {
  double fallbackWidth = 80.0,
}) {
  final RenderObject? ro = triggerContext.findRenderObject();
  if (ro is RenderBox && ro.hasSize && ro.attached) {
    return ro.localToGlobal(Offset.zero) & ro.size;
  }
  final Size screen = MediaQuery.sizeOf(triggerContext);
  return Rect.fromLTWH(
    (screen.width - fallbackWidth) * 0.5,
    screen.height - 96.0,
    fallbackWidth,
    32.0,
  );
}

/// Anchored layout delegate placing a floating composer popover directly above
/// [anchorRect] (or below when space above is tighter), clamped cleanly inside
/// screen SafeArea + soft-keyboard insets with [edgeMargin] horizontal padding.
class ComposerPopoverLayoutDelegate extends SingleChildLayoutDelegate {
  const ComposerPopoverLayoutDelegate({
    required this.anchorRect,
    required this.viewPadding,
    required this.viewInsets,
    required this.preferredWidth,
    required this.maxHeight,
    required this.align,
    this.anchorGap = kComposerPopoverAnchorGap,
    this.edgeMargin = kComposerPopoverEdgeMargin,
  });

  final Rect anchorRect;
  final EdgeInsets viewPadding;
  final EdgeInsets viewInsets;
  final double preferredWidth;
  final double maxHeight;
  final ComposerPopoverAlign align;
  final double anchorGap;
  final double edgeMargin;

  double _safeTop() => viewPadding.top + 8.0;

  double _safeBottom(double viewportH) =>
      viewportH - math.max(viewPadding.bottom, viewInsets.bottom) - edgeMargin;

  bool _shouldPlaceAbove(double viewportH) {
    final double availAbove = anchorRect.top - anchorGap - _safeTop();
    final double availBelow =
        _safeBottom(viewportH) - (anchorRect.bottom + anchorGap);
    return availAbove >= 140.0 || availAbove >= availBelow;
  }

  @override
  BoxConstraints getConstraintsForChild(BoxConstraints constraints) {
    final double maxW = math.max(
      160.0,
      math.min(preferredWidth, constraints.maxWidth - edgeMargin * 2),
    );
    final bool placeAbove = _shouldPlaceAbove(constraints.maxHeight);
    final double availVertical = placeAbove
        ? (anchorRect.top - anchorGap - _safeTop())
        : (_safeBottom(constraints.maxHeight) -
            (anchorRect.bottom + anchorGap));
    final double clampedH = math.min(
      maxHeight,
      math.max(120.0, availVertical),
    );
    return BoxConstraints(
      minWidth: maxW,
      maxWidth: maxW,
      maxHeight: clampedH,
    );
  }

  @override
  Offset getPositionForChild(Size size, Size childSize) {
    final double maxLeft = math.max(
      edgeMargin,
      size.width - childSize.width - edgeMargin,
    );
    final double rawLeft = align == ComposerPopoverAlign.right
        ? (anchorRect.right - childSize.width)
        : anchorRect.left;
    final double dx = rawLeft.clamp(edgeMargin, maxLeft);

    final double minTop = _safeTop();
    final double safeBottom = _safeBottom(size.height);
    final double maxTop = math.max(minTop, safeBottom - childSize.height);
    final bool placeAbove = _shouldPlaceAbove(size.height);
    final double rawTop = placeAbove
        ? (anchorRect.top - anchorGap - childSize.height)
        : (anchorRect.bottom + anchorGap);
    return Offset(dx, rawTop.clamp(minTop, maxTop));
  }

  @override
  bool shouldRelayout(covariant ComposerPopoverLayoutDelegate oldDelegate) =>
      oldDelegate.anchorRect != anchorRect ||
      oldDelegate.viewPadding != viewPadding ||
      oldDelegate.viewInsets != viewInsets ||
      oldDelegate.preferredWidth != preferredWidth ||
      oldDelegate.maxHeight != maxHeight ||
      oldDelegate.align != align ||
      oldDelegate.anchorGap != anchorGap ||
      oldDelegate.edgeMargin != edgeMargin;
}

/// Subtle hairline separator for floating composer popovers.
class ComposerPopoverHairline extends StatelessWidget {
  const ComposerPopoverHairline({
    super.key,
    required this.isDark,
    this.margin = EdgeInsets.zero,
  });

  final bool isDark;
  final EdgeInsetsGeometry margin;

  @override
  Widget build(BuildContext context) {
    return Container(
      height: 0.75,
      margin: margin,
      color: BfPalette.borderSubtle(isDark),
    );
  }
}

/// Displays a crisp, lightweight, anchored floating popover right above the tapped
/// composer toolbar control (1:1 Desktop & BF-625 aesthetic):
/// - Pure `BfPalette.surfaceCard` surface, `r=15`, subtle `1px` `BfPalette.borderSubtle`
/// - Soft float shadow (`blurRadius: 24, offset: (0, 8)`)
/// - 120ms subtle scale + fade entrance anchored toward the trigger
/// - Tap-outside immediate dismiss; zero drag handle, zero dark black dividers.
Future<T?> showComposerFloatingPopover<T>({
  required BuildContext triggerContext,
  required WidgetBuilder builder,
  required double width,
  double maxHeight = 460.0,
  ComposerPopoverAlign align = ComposerPopoverAlign.left,
  Key? cardKey,
  String barrierLabel = '关闭浮层',
}) {
  final Rect anchorRect = resolveComposerAnchorRect(triggerContext);
  final bool hostDark = BfPalette.isDark(triggerContext);

  return showGeneralDialog<T>(
    context: triggerContext,
    barrierDismissible: true,
    barrierLabel: barrierLabel,
    barrierColor: Colors.black.withValues(alpha: hostDark ? 0.14 : 0.03),
    transitionDuration: const Duration(milliseconds: 120),
    pageBuilder: (
      BuildContext dialogCtx,
      Animation<double> animation,
      Animation<double> secondaryAnimation,
    ) {
      final bool isDark = BfPalette.isDark(dialogCtx);
      final MediaQueryData mq = MediaQuery.of(dialogCtx);
      final double availAbove =
          anchorRect.top - kComposerPopoverAnchorGap - (mq.padding.top + 8.0);
      final double safeBottom = mq.size.height -
          math.max(mq.padding.bottom, mq.viewInsets.bottom) -
          kComposerPopoverEdgeMargin;
      final double availBelow =
          safeBottom - (anchorRect.bottom + kComposerPopoverAnchorGap);
      final bool openAbove = availAbove >= 140.0 || availAbove >= availBelow;
      final Alignment scaleOrigin = openAbove
          ? (align == ComposerPopoverAlign.right
              ? Alignment.bottomRight
              : Alignment.bottomLeft)
          : (align == ComposerPopoverAlign.right
              ? Alignment.topRight
              : Alignment.topLeft);

      final CurvedAnimation curved = CurvedAnimation(
        parent: animation,
        curve: Curves.easeOutCubic,
      );

      return CustomSingleChildLayout(
        delegate: ComposerPopoverLayoutDelegate(
          anchorRect: anchorRect,
          viewPadding: mq.padding,
          viewInsets: mq.viewInsets,
          preferredWidth: width,
          maxHeight: maxHeight,
          align: align,
        ),
        child: FadeTransition(
          opacity: curved,
          child: ScaleTransition(
            scale: Tween<double>(begin: 0.95, end: 1.0).animate(curved),
            alignment: scaleOrigin,
            child: DecoratedBox(
              key: cardKey,
              decoration: BoxDecoration(
                color: BfPalette.surfaceCard(isDark),
                borderRadius: BorderRadius.circular(kComposerPopoverRadius),
                border: Border.all(
                  color: BfPalette.borderSubtle(isDark),
                  width: 1.0,
                ),
                boxShadow: <BoxShadow>[
                  BoxShadow(
                    color: Colors.black.withValues(alpha: isDark ? 0.44 : 0.12),
                    blurRadius: 24,
                    offset: const Offset(0, 8),
                  ),
                  BoxShadow(
                    color: Colors.black.withValues(alpha: isDark ? 0.18 : 0.04),
                    blurRadius: 4,
                    offset: const Offset(0, 1),
                  ),
                ],
              ),
              child: ClipRRect(
                borderRadius: BorderRadius.circular(kComposerPopoverRadius),
                child: Material(
                  type: MaterialType.transparency,
                  child: builder(dialogCtx),
                ),
              ),
            ),
          ),
        ),
      );
    },
  );
}

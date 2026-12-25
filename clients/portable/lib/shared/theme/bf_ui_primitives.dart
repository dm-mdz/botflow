// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import 'bf_linear_icons.dart';
import 'bf_theme_tokens.dart';

export 'bf_linear_icons.dart';
export 'bf_theme_tokens.dart';

/// Floating liquid-glass capsule surface adapting cleanly to light and dark themes.
class BfGlassCapsule extends StatelessWidget {
  const BfGlassCapsule({
    super.key,
    required this.child,
    this.padding = const EdgeInsets.symmetric(horizontal: 12, vertical: 6),
    this.borderRadius = 999,
    this.darkMode,
    this.selected = false,
    this.height,
  });

  final Widget child;
  final EdgeInsetsGeometry padding;
  final double borderRadius;
  final bool? darkMode;
  final bool selected;
  final double? height;

  @override
  Widget build(BuildContext context) {
    final bool isDark = darkMode ?? BfPalette.isDark(context);
    final Color bgColor = selected
        ? BfPalette.cardSubtle(isDark)
        : BfPalette.card(isDark);
    final Color borderColor = selected
        ? (isDark ? const Color(0x30FFFFFF) : const Color(0x240F172A))
        : BfPalette.border(isDark);

    return Container(
      height: height,
      padding: padding,
      decoration: BoxDecoration(
        color: bgColor,
        borderRadius: BorderRadius.circular(borderRadius),
        border: Border.all(color: borderColor, width: 1),
        boxShadow: <BoxShadow>[
          BoxShadow(
            color: Colors.black.withValues(alpha: 0.06),
            blurRadius: 6,
            offset: const Offset(0, 2),
          ),
        ],
      ),
      child: child,
    );
  }
}

/// 36pt circular liquid-glass button used in PhoneShell topbar & overlays.
class BfGlassCircleButton extends StatelessWidget {
  const BfGlassCircleButton({
    super.key,
    required this.onTap,
    required this.child,
    this.size = 36,
    this.darkMode,
    this.tooltip,
  });

  final VoidCallback onTap;
  final Widget child;
  final double size;
  final bool? darkMode;
  final String? tooltip;

  @override
  Widget build(BuildContext context) {
    final bool isDark = darkMode ?? BfPalette.isDark(context);
    final Widget button = GestureDetector(
      behavior: HitTestBehavior.opaque,
      onTap: onTap,
      child: Container(
        width: size,
        height: size,
        decoration: BoxDecoration(
          color: BfPalette.card(isDark),
          shape: BoxShape.circle,
          border: Border.all(color: BfPalette.border(isDark), width: 1),
          boxShadow: <BoxShadow>[
            BoxShadow(
              color: Colors.black.withValues(alpha: 0.06),
              blurRadius: 6,
              offset: const Offset(0, 2),
            ),
          ],
        ),
        alignment: Alignment.center,
        child: child,
      ),
    );
    if (tooltip != null && tooltip!.isNotEmpty) {
      return Tooltip(message: tooltip!, child: button);
    }
    return button;
  }
}

/// Pill liquid-glass button (36pt high) for topbar actions & perspective switcher.
class BfGlassPillButton extends StatelessWidget {
  const BfGlassPillButton({
    super.key,
    required this.onTap,
    required this.child,
    this.highlighted = false,
    this.darkMode,
  });

  final VoidCallback onTap;
  final Widget child;
  final bool highlighted;
  final bool? darkMode;

  @override
  Widget build(BuildContext context) {
    final bool isDark = darkMode ?? BfPalette.isDark(context);
    return GestureDetector(
      behavior: HitTestBehavior.opaque,
      onTap: onTap,
      child: Container(
        height: 36,
        padding: const EdgeInsets.symmetric(horizontal: 11),
        decoration: BoxDecoration(
          color: highlighted
              ? BfPalette.sky.withValues(alpha: isDark ? 0.22 : 0.14)
              : BfPalette.card(isDark),
          borderRadius: BorderRadius.circular(999),
          border: Border.all(
            color: highlighted
                ? BfPalette.sky.withValues(alpha: 0.45)
                : BfPalette.border(isDark),
            width: 1,
          ),
        ),
        child: Center(widthFactor: 1.0, child: child),
      ),
    );
  }
}

/// Refined elevated card container with hairline border, zero Material shadow mud,
/// and subtle interaction-only press scale (`1.0 -> 0.98`, zero idle animation).
class BfSurfaceCard extends StatefulWidget {
  const BfSurfaceCard({
    super.key,
    required this.child,
    this.padding = const EdgeInsets.all(16),
    this.borderRadius = 20,
    this.darkMode,
    this.backgroundColor,
    this.borderColor,
    this.onTap,
    this.onLongPress,
  });

  final Widget child;
  final EdgeInsetsGeometry padding;
  final double borderRadius;
  final bool? darkMode;
  final Color? backgroundColor;
  final Color? borderColor;
  final VoidCallback? onTap;
  final VoidCallback? onLongPress;

  @override
  State<BfSurfaceCard> createState() => _BfSurfaceCardState();
}

class _BfSurfaceCardState extends State<BfSurfaceCard> {
  bool _pressed = false;

  void _setPressed(bool next) {
    if (_pressed != next) {
      setState(() => _pressed = next);
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = widget.darkMode ?? BfPalette.isDark(context);
    final BorderRadius radius = BorderRadius.circular(widget.borderRadius);
    final bool isInteractive = widget.onTap != null || widget.onLongPress != null;
    final Widget padded = Padding(padding: widget.padding, child: widget.child);
    final Widget interactive = isInteractive
        ? InkWell(
            borderRadius: radius,
            onTap: widget.onTap,
            onLongPress: widget.onLongPress,
            onHighlightChanged: _setPressed,
            child: padded,
          )
        : padded;
    final Widget card = DecoratedBox(
      decoration: BoxDecoration(
        color: widget.backgroundColor ?? BfPalette.card(isDark),
        borderRadius: radius,
        border: Border.all(
          color: widget.borderColor ?? BfPalette.border(isDark),
          width: 1,
        ),
        boxShadow: <BoxShadow>[
          BoxShadow(
            color: isDark ? const Color(0x2E000000) : const Color(0x0A0F172A),
            blurRadius: 12,
            offset: const Offset(0, 3),
          ),
        ],
      ),
      child: Material(
        type: MaterialType.transparency,
        borderRadius: radius,
        clipBehavior: Clip.antiAlias,
        child: interactive,
      ),
    );
    if (!isInteractive) {
      return card;
    }
    return AnimatedScale(
      scale: _pressed ? 0.985 : 1.0,
      duration: const Duration(milliseconds: 110),
      curve: Curves.easeOutCubic,
      child: card,
    );
  }
}

/// Compact semantic risk or status pill badge (emerald / sky / amber / rose / orange).
class BfStatusPill extends StatelessWidget {
  const BfStatusPill({
    super.key,
    required this.label,
    required this.color,
    this.dot = false,
  });

  final String label;
  final Color color;
  final bool dot;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 7, vertical: 2),
      decoration: BoxDecoration(
        color: color.withValues(alpha: isDark ? 0.18 : 0.12),
        borderRadius: BorderRadius.circular(999),
        border: Border.all(color: color.withValues(alpha: isDark ? 0.34 : 0.24)),
      ),
      child: Row(
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          if (dot) ...<Widget>[
            Container(
              width: 5.5,
              height: 5.5,
              decoration: BoxDecoration(color: color, shape: BoxShape.circle),
            ),
            const SizedBox(width: 4),
          ],
          Text(
            label,
            maxLines: 1,
            softWrap: false,
            overflow: TextOverflow.ellipsis,
            style: TextStyle(
              fontSize: 10.5,
              fontWeight: FontWeight.w600,
              color: color,
            ),
          ),
        ],
      ),
    );
  }
}

/// Segment descriptor for [BfPillSegmentedControl].
class BfPillSegment<T> {
  const BfPillSegment({
    required this.value,
    required this.label,
    this.itemKey,
    this.icon,
  });

  final T value;
  final String label;
  final Key? itemKey;
  final BfIconKind? icon;
}

/// Neutral pill segmented control (e.g. `动态 | 电脑 | 资料库`, `浅色 | 深色 | 自动`).
class BfPillSegmentedControl<T> extends StatelessWidget {
  const BfPillSegmentedControl({
    super.key,
    required this.segments,
    required this.selected,
    required this.onChanged,
    this.darkMode,
    this.expand = true,
    this.invertedActive = false,
  });

  final List<BfPillSegment<T>> segments;
  final T selected;
  final ValueChanged<T> onChanged;
  final bool? darkMode;
  final bool expand;
  final bool invertedActive;

  @override
  Widget build(BuildContext context) {
    final bool isDark = darkMode ?? BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color activeBg =
        invertedActive ? BfPalette.ctaBg(isDark) : BfPalette.card(isDark);
    final Color activeFg =
        invertedActive ? BfPalette.ctaFg(isDark) : primaryFg;

    Widget buildSlot(BfPillSegment<T> seg) {
      final bool active = seg.value == selected;
      final Color fg = active ? activeFg : secondaryFg;
      final Widget tile = GestureDetector(
        key: seg.itemKey,
        behavior: HitTestBehavior.opaque,
        onTap: () => onChanged(seg.value),
        child: AnimatedContainer(
          duration: const Duration(milliseconds: 160),
          curve: Curves.easeOutCubic,
          padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 7),
          decoration: BoxDecoration(
            color: active ? activeBg : Colors.transparent,
            borderRadius: BorderRadius.circular(999),
            boxShadow: active && !invertedActive
                ? <BoxShadow>[
                    BoxShadow(
                      color: Colors.black.withValues(alpha: isDark ? 0.30 : 0.08),
                      blurRadius: 8,
                      offset: const Offset(0, 2),
                    ),
                  ]
                : null,
          ),
          alignment: Alignment.center,
          child: Row(
            mainAxisSize: MainAxisSize.min,
            mainAxisAlignment: MainAxisAlignment.center,
            children: <Widget>[
              if (seg.icon != null) ...<Widget>[
                BfLinearIcon(seg.icon!, size: 13.5, color: fg),
                const SizedBox(width: 4),
              ],
              Flexible(
                child: Text(
                  seg.label,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 12.5,
                    fontWeight: active ? FontWeight.w700 : FontWeight.w500,
                    color: fg,
                  ),
                ),
              ),
            ],
          ),
        ),
      );
      return expand ? Expanded(child: tile) : tile;
    }

    return Container(
      padding: const EdgeInsets.all(3),
      decoration: BoxDecoration(
        color: BfPalette.cardSubtle(isDark),
        borderRadius: BorderRadius.circular(999),
        border: Border.all(color: BfPalette.border(isDark)),
      ),
      child: Row(
        mainAxisSize: expand ? MainAxisSize.max : MainAxisSize.min,
        children: segments.map(buildSlot).toList(),
      ),
    );
  }
}

/// Custom BotFlow selectable pill replacing native Material 3 `ChoiceChip` / `FilterChip` (`BF-375`).
class BfSelectPill extends StatelessWidget {
  const BfSelectPill({
    super.key,
    required this.label,
    required this.selected,
    required this.onTap,
    this.compact = false,
    this.accentColor,
    this.icon,
    this.darkMode,
  });

  final String label;
  final bool selected;
  final VoidCallback onTap;
  final bool compact;
  final Color? accentColor;
  final BfIconKind? icon;
  final bool? darkMode;

  @override
  Widget build(BuildContext context) {
    final bool isDark = darkMode ?? BfPalette.isDark(context);
    final Color bg;
    final Color fg;
    final Color border;
    if (selected) {
      if (accentColor != null) {
        bg = accentColor!.withValues(alpha: isDark ? 0.22 : 0.14);
        fg = accentColor!;
        border = accentColor!.withValues(alpha: 0.45);
      } else {
        bg = BfPalette.ctaBg(isDark);
        fg = BfPalette.ctaFg(isDark);
        border = BfPalette.ctaBg(isDark);
      }
    } else {
      bg = BfPalette.cardSubtle(isDark);
      fg = BfPalette.textSecondary(isDark);
      border = BfPalette.border(isDark);
    }

    return GestureDetector(
      behavior: HitTestBehavior.opaque,
      onTap: onTap,
      child: AnimatedContainer(
        duration: const Duration(milliseconds: 140),
        curve: Curves.easeOutCubic,
        padding: EdgeInsets.symmetric(
          horizontal: compact ? 10 : 12,
          vertical: compact ? 5 : 6.5,
        ),
        decoration: BoxDecoration(
          color: bg,
          borderRadius: BorderRadius.circular(999),
          border: Border.all(color: border),
        ),
        child: Row(
          mainAxisSize: MainAxisSize.min,
          children: <Widget>[
            if (icon != null) ...<Widget>[
              BfLinearIcon(icon!, size: compact ? 12.5 : 13.5, color: fg),
              const SizedBox(width: 4),
            ],
            Text(
              label,
              maxLines: 1,
              overflow: TextOverflow.ellipsis,
              style: TextStyle(
                fontSize: compact ? 11.5 : 12.5,
                fontWeight: selected ? FontWeight.w600 : FontWeight.w500,
                color: fg,
              ),
            ),
          ],
        ),
      ),
    );
  }
}

/// Static 5-segment (or N-segment) rounded block progress bar (`BF-615`, zero
/// `AnimationController`, zero `Ticker`) supporting:
/// - Determinate `percent` (`0..100` -> `ceil(percent / 20).clamp(0, segments)` blocks)
/// - Indeterminate status (`'running'` -> 3 blocks, `'blocked'` -> 2 amber blocks,
///   `'idle'` -> 2 translucent 0.42 blocks, 1:1 aligned with Desktop `BotDynamicTab`)
/// - Legacy fractional `ratio` (`0.0..1.0`) for quota & telemetry popovers.
class BfSegmentedProgressBar extends StatelessWidget {
  const BfSegmentedProgressBar({
    super.key,
    this.ratio = 0.0,
    this.percent,
    this.indeterminateStatus,
    this.segments = 5,
    this.height = 5.0,
    this.activeColor,
    this.trackColor,
    this.gap = 4.0,
  });

  const BfSegmentedProgressBar.percent({
    super.key,
    required int percent,
    this.segments = 5,
    this.height = 5.0,
    this.activeColor,
    this.trackColor,
    this.gap = 4.0,
  })  : percent = percent,
        indeterminateStatus = null,
        ratio = percent / 100.0;

  const BfSegmentedProgressBar.indeterminate({
    super.key,
    required String status,
    this.segments = 5,
    this.height = 5.0,
    this.activeColor,
    this.trackColor,
    this.gap = 4.0,
  })  : indeterminateStatus = status,
        percent = null,
        ratio = 0.0;

  final double ratio;
  final int? percent;
  final String? indeterminateStatus;
  final int segments;
  final double height;
  final Color? activeColor;
  final Color? trackColor;
  final double gap;

  /// Computes lit block count for determinate [percent] (`ceil(percent / 20).clamp(0, segments)`).
  static int litBlocksForPercent(int percent, {int segments = 5}) {
    final int segCount = segments <= 0 ? 5 : segments;
    if (percent <= 0) return 0;
    final int clampedPct = percent.clamp(0, 100);
    return ((clampedPct * segCount + 99) ~/ 100).clamp(0, segCount);
  }

  /// Computes lit block count for indeterminate status (`running` -> 3, `blocked`/`idle` -> 2).
  static int litBlocksForStatus(String status, {int segments = 5}) {
    final int segCount = segments <= 0 ? 5 : segments;
    final String norm = status.trim().toLowerCase();
    final int lit = norm == 'running' ? 3 : 2;
    return lit.clamp(0, segCount);
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final int segCount = segments <= 0 ? 5 : segments;
    final Color empty = trackColor ?? BfPalette.cardSubtle(isDark);

    if (indeterminateStatus != null) {
      final String norm = indeterminateStatus!.trim().toLowerCase();
      final int litCount = litBlocksForStatus(norm, segments: segCount);
      final Color fill = switch (norm) {
        'blocked' => activeColor ?? BfPalette.amber,
        'idle' =>
          (activeColor ?? BfPalette.textSecondary(isDark)).withValues(alpha: 0.42),
        _ => activeColor ?? BfPalette.sky,
      };
      return _buildDiscreteBlocks(
        segCount: segCount,
        litCount: litCount,
        fill: fill,
        empty: empty,
      );
    }

    if (percent != null) {
      final int litCount = litBlocksForPercent(percent!, segments: segCount);
      final Color fill = activeColor ??
          (percent! >= 100 ? BfPalette.emeraldBright : BfPalette.sky);
      return _buildDiscreteBlocks(
        segCount: segCount,
        litCount: litCount,
        fill: fill,
        empty: empty,
      );
    }

    final double clamped =
        (ratio.isNaN || ratio.isInfinite) ? 0.0 : ratio.clamp(0.0, 1.0);
    final Color fill = activeColor ?? BfPalette.sky;

    return Row(
      children: List<Widget>.generate(segCount, (int idx) {
        final double segStart = idx / segCount;
        final double segEnd = (idx + 1) / segCount;
        final double segFill = clamped <= segStart
            ? 0.0
            : (clamped >= segEnd
                ? 1.0
                : ((clamped - segStart) / (segEnd - segStart)).clamp(0.0, 1.0));
        return Expanded(
          child: Padding(
            padding: EdgeInsets.only(right: idx == segCount - 1 ? 0 : gap),
            child: ClipRRect(
              borderRadius: BorderRadius.circular(999),
              child: SizedBox(
                height: height,
                child: Stack(
                  fit: StackFit.expand,
                  children: <Widget>[
                    ColoredBox(color: empty),
                    if (segFill > 0)
                      FractionallySizedBox(
                        alignment: Alignment.centerLeft,
                        widthFactor: segFill,
                        child: ColoredBox(color: fill),
                      ),
                  ],
                ),
              ),
            ),
          ),
        );
      }),
    );
  }

  Widget _buildDiscreteBlocks({
    required int segCount,
    required int litCount,
    required Color fill,
    required Color empty,
  }) {
    return Row(
      children: List<Widget>.generate(segCount, (int idx) {
        final bool isLit = idx < litCount;
        return Expanded(
          child: Padding(
            padding: EdgeInsets.only(right: idx == segCount - 1 ? 0 : gap),
            child: ClipRRect(
              borderRadius: BorderRadius.circular(999),
              child: SizedBox(
                height: height,
                child: ColoredBox(color: isLit ? fill : empty),
              ),
            ),
          ),
        );
      }),
    );
  }
}

/// Semantic device form-factor icon mapper (mini/laptop/monitor/server/phone/tablet).
IconData bfDeviceFormIcon({
  required String displayName,
  required String osLabel,
  required String formFactor,
  bool headless = false,
}) {
  final String ff = formFactor.toLowerCase();
  if (ff == 'phone') {
    return Icons.smartphone_outlined;
  }
  if (ff == 'tablet') {
    return Icons.tablet_mac_outlined;
  }
  final String lower = '$displayName $osLabel'.toLowerCase();
  if (lower.contains('mini') ||
      lower.contains('nuc') ||
      lower.contains('studio')) {
    return Icons.storage_outlined;
  }
  if (headless ||
      lower.contains('server') ||
      lower.contains('srv') ||
      lower.contains('linux')) {
    return Icons.dns_outlined;
  }
  if (lower.contains('book') ||
      lower.contains('laptop') ||
      lower.contains('thinkpad') ||
      lower.contains('air') ||
      lower.contains('pro')) {
    return Icons.laptop_mac_outlined;
  }
  return Icons.desktop_windows_outlined;
}

/// 5-tier non-repeating semantic permission mode icons (`eye`, `shield`, `pencil`,
/// `sparkles`, `shieldAlert`) and amber high-privilege accent.
({BfIconKind iconKind, IconData icon, Color? accent}) bfPermModeStyle(
  String permMode,
) {
  final String low = permMode.trim().toLowerCase();
  if (low == 'plan' || low == 'readonly' || low == 'read_only') {
    return (
      iconKind: BfIconKind.eye,
      icon: Icons.visibility_outlined,
      accent: null,
    );
  }
  if (low == 'acceptedits' ||
      low == 'autoedit' ||
      low == 'accept_edits' ||
      low == 'accept-edits') {
    return (
      iconKind: BfIconKind.pencil,
      icon: Icons.edit_outlined,
      accent: null,
    );
  }
  if (low == 'auto' || low == 'dontask' || low == 'dont_ask') {
    return (
      iconKind: BfIconKind.sparkles,
      icon: Icons.auto_awesome_outlined,
      accent: BfPalette.sky,
    );
  }
  if (low == 'turbo' ||
      low == 'fullauto' ||
      low == 'full_auto' ||
      low == 'bypasspermissions' ||
      low == 'bypass' ||
      low == 'yolo') {
    return (
      iconKind: BfIconKind.shieldAlert,
      icon: Icons.gpp_maybe_outlined,
      accent: BfPalette.amber,
    );
  }
  return (
    iconKind: BfIconKind.shield,
    icon: Icons.verified_user_outlined,
    accent: null,
  );
}

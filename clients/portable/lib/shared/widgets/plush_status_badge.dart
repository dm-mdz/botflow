import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/presence_state.dart';
import '../theme/bf_ui_primitives.dart';

/// Resolves semantic dot/pill color for [BotDisplayStatus] (`BF-642` 1:1 Desktop parity).
Color plushStatusColor(BotDisplayStatus status, bool isDark) {
  return switch (status) {
    BotDisplayStatus.busy || BotDisplayStatus.thinking => BfPalette.sky,
    BotDisplayStatus.waiting ||
    BotDisplayStatus.unauthenticated =>
      BfPalette.amber,
    BotDisplayStatus.error => BfPalette.rose,
    BotDisplayStatus.paused ||
    BotDisplayStatus.offline ||
    BotDisplayStatus.uninstalled ||
    BotDisplayStatus.probing =>
      BfPalette.textMuted(isDark),
    BotDisplayStatus.idle => BfPalette.emeraldBright,
  };
}

/// Bottom-right semantic status dot aligned with Desktop `BotAvatar` (`BF-496`).
class PlushStatusDot extends StatelessWidget {
  const PlushStatusDot({
    super.key,
    required this.status,
    required this.avatarSize,
    this.tooltip,
  });

  final BotDisplayStatus status;
  final double avatarSize;
  final String? tooltip;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final double dotSize = (avatarSize * 0.24).clamp(7.0, 10.0);
    final Color color = plushStatusColor(status, isDark);

    final Widget dot = Container(
      key: Key('plush_status_dot_${status.name}'),
      width: dotSize,
      height: dotSize,
      decoration: BoxDecoration(
        color: color,
        shape: BoxShape.circle,
        border: Border.all(
          color: BfPalette.card(isDark),
          width: avatarSize < 26 ? 1.5 : 2.0,
        ),
      ),
    );
    if (tooltip != null && tooltip!.isNotEmpty) {
      return Tooltip(message: tooltip!, child: dot);
    }
    return dot;
  }
}

/// Corner status micro-prop aligned 1:1 with Desktop `BotAvatar` (`BF-496` / `BF-642`):
/// - `busy`: bottom-left vector laptop icon with lightweight working pulse while mounted
/// - `thinking`: top-right card-surface pill with 3 `BfPalette.sky` staggered wave dots while mounted
/// - `waiting`: amber `!` pill
/// - `error`: rose `!` pill
/// - `paused` / `offline` / `idle`: neutral status dot only (0 corner micro-prop)
/// Zero timers/animations when idle or steady (`G-idle-cpu-1pct`).
class PlushStatusMicroProp extends StatelessWidget {
  const PlushStatusMicroProp({
    super.key,
    required this.status,
    required this.avatarSize,
  });

  final BotDisplayStatus status;
  final double avatarSize;

  @override
  Widget build(BuildContext context) {
    if (avatarSize < 18) {
      return const SizedBox.shrink();
    }
    final bool isDark = BfPalette.isDark(context);
    final bool compact = avatarSize < 30;

    switch (status) {
      case BotDisplayStatus.busy:
        return _BusyLaptopProp(
          isDark: isDark,
          compact: compact,
        );
      case BotDisplayStatus.thinking:
        return _ThinkingDotsPill(
          isDark: isDark,
          dotColor: BfPalette.sky,
          compact: compact,
        );
      case BotDisplayStatus.waiting:
        return _PropBadgePill(
          key: const Key('plush_prop_wait'),
          text: '!',
          bg: BfPalette.amber,
          fg: const Color(0xFF1C1917),
          compact: compact,
        );
      case BotDisplayStatus.error:
        return _PropBadgePill(
          key: const Key('plush_prop_error'),
          text: '!',
          bg: BfPalette.rose,
          fg: Colors.white,
          compact: compact,
        );
      case BotDisplayStatus.paused:
      case BotDisplayStatus.offline:
      case BotDisplayStatus.idle:
      case BotDisplayStatus.unauthenticated:
      case BotDisplayStatus.uninstalled:
      case BotDisplayStatus.probing:
        return const SizedBox.shrink();
    }
  }
}

/// Crisp small top-right amber star badge rendered ONLY on Tier-1 「一级项目管理」
/// rows in the Bot list (100% unified with Desktop `BotAvatar.svelte` — opt-in via
/// `PlushAvatar.showManagerStar`, never on Foremen, workers, or non-list surfaces).
class PlushManagerStarBadge extends StatelessWidget {
  const PlushManagerStarBadge({
    super.key,
    required this.avatarSize,
  });

  final double avatarSize;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final double badgeSize = (avatarSize * 0.22).clamp(8.5, 12.0);
    final double iconSize = (badgeSize * 0.64).clamp(5.5, 8.0);
    return Container(
      key: const Key('plush_manager_star_badge'),
      width: badgeSize,
      height: badgeSize,
      decoration: BoxDecoration(
        color: const Color(0xFFF59E0B),
        shape: BoxShape.circle,
        border: Border.all(
          color: BfPalette.card(isDark),
          width: 1.0,
        ),
        boxShadow: <BoxShadow>[
          BoxShadow(
            color: Colors.black.withValues(alpha: isDark ? 0.24 : 0.10),
            blurRadius: 1.8,
            offset: const Offset(0, 1),
          ),
        ],
      ),
      alignment: Alignment.center,
      child: Icon(
        Icons.star_rounded,
        size: iconSize,
        color: Colors.white,
      ),
    );
  }
}

/// Combined status overlay placed inside [PlushAvatar]'s `Stack(clipBehavior: Clip.none)`.
class PlushStatusOverlay extends StatelessWidget {
  const PlushStatusOverlay({
    super.key,
    required this.status,
    required this.avatarSize,
    this.statusTitle,
    this.showProps = true,
    this.hasTopRightStar = false,
  });

  final BotDisplayStatus status;
  final double avatarSize;
  final String? statusTitle;
  final bool showProps;
  final bool hasTopRightStar;

  bool get _hasProp =>
      status == BotDisplayStatus.busy ||
      status == BotDisplayStatus.thinking ||
      status == BotDisplayStatus.waiting ||
      status == BotDisplayStatus.paused ||
      status == BotDisplayStatus.offline ||
      status == BotDisplayStatus.error;

  @override
  Widget build(BuildContext context) {
    final double propOffset = avatarSize < 28 ? -4 : -5;
    final bool isBottomLeftProp = status == BotDisplayStatus.busy;
    return Stack(
      clipBehavior: Clip.none,
      children: <Widget>[
        if (showProps && _hasProp && avatarSize >= 18)
          if (isBottomLeftProp)
            Positioned(
              left: propOffset,
              bottom: -2,
              child: IgnorePointer(
                child: PlushStatusMicroProp(
                  status: status,
                  avatarSize: avatarSize,
                ),
              ),
            )
          else
            Positioned(
              top: propOffset,
              left: hasTopRightStar ? propOffset : null,
              right: hasTopRightStar ? null : propOffset,
              child: IgnorePointer(
                child: PlushStatusMicroProp(
                  status: status,
                  avatarSize: avatarSize,
                ),
              ),
            ),
        Positioned(
          right: -1,
          bottom: -1,
          child: PlushStatusDot(
            status: status,
            avatarSize: avatarSize,
            tooltip: statusTitle ?? status.label,
          ),
        ),
      ],
    );
  }
}

class _BusyLaptopProp extends StatefulWidget {
  const _BusyLaptopProp({
    required this.isDark,
    required this.compact,
  });

  final bool isDark;
  final bool compact;

  @override
  State<_BusyLaptopProp> createState() => _BusyLaptopPropState();
}

class _BusyLaptopPropState extends State<_BusyLaptopProp>
    with SingleTickerProviderStateMixin {
  static const int _quantizedSteps = 18; // ~15fps over 1200ms

  late final AnimationController _ctrl;
  final ValueNotifier<int> _stepNotifier = ValueNotifier<int>(0);

  void _onTick() {
    final int nextStep = (_ctrl.value * _quantizedSteps).floor() % _quantizedSteps;
    if (nextStep != _stepNotifier.value) {
      _stepNotifier.value = nextStep;
    }
  }

  @override
  void initState() {
    super.initState();
    _ctrl = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 1200),
    )
      ..addListener(_onTick)
      ..repeat();
  }

  @override
  void dispose() {
    _ctrl.removeListener(_onTick);
    _ctrl.dispose();
    _stepNotifier.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = widget.isDark;
    final bool compact = widget.compact;
    return RepaintBoundary(
      child: ValueListenableBuilder<int>(
        valueListenable: _stepNotifier,
        builder: (BuildContext context, int step, Widget? _) {
          final double t = step / _quantizedSteps;
          final double wave = 0.5 - 0.5 * math.cos(t * 2.0 * math.pi);
          final double scale = 1.0 + 0.045 * wave;
          return Transform.scale(
            scale: scale,
            child: Container(
              key: const Key('plush_prop_laptop'),
              width: compact ? 13 : 16,
              height: compact ? 10 : 12,
              decoration: BoxDecoration(
                color: BfPalette.card(isDark),
                borderRadius: BorderRadius.circular(3),
                border: Border.all(
                  color: BfPalette.sky,
                  width: 1.1,
                ),
                boxShadow: <BoxShadow>[
                  BoxShadow(
                    color: Colors.black.withValues(alpha: isDark ? 0.35 : 0.12),
                    blurRadius: 3,
                    offset: const Offset(0, 1),
                  ),
                ],
              ),
              child: CustomPaint(
                painter: _TinyLaptopPainter(
                  lineColor: BfPalette.sky,
                  baseColor: BfPalette.textSecondary(isDark),
                  pulse: wave,
                ),
              ),
            ),
          );
        },
      ),
    );
  }
}

class _ThinkingDotsPill extends StatefulWidget {
  const _ThinkingDotsPill({
    required this.isDark,
    required this.dotColor,
    required this.compact,
  });

  final bool isDark;
  final Color dotColor;
  final bool compact;

  @override
  State<_ThinkingDotsPill> createState() => _ThinkingDotsPillState();
}

class _ThinkingDotsPillState extends State<_ThinkingDotsPill>
    with SingleTickerProviderStateMixin {
  static const int _quantizedSteps = 16; // ~14.5fps over 1100ms

  late final AnimationController _ctrl;
  final ValueNotifier<int> _stepNotifier = ValueNotifier<int>(0);

  void _onTick() {
    final int nextStep = (_ctrl.value * _quantizedSteps).floor() % _quantizedSteps;
    if (nextStep != _stepNotifier.value) {
      _stepNotifier.value = nextStep;
    }
  }

  @override
  void initState() {
    super.initState();
    _ctrl = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 1100),
    )
      ..addListener(_onTick)
      ..repeat();
  }

  @override
  void dispose() {
    _ctrl.removeListener(_onTick);
    _ctrl.dispose();
    _stepNotifier.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = widget.isDark;
    final bool compact = widget.compact;
    final double dotSize = compact ? 2.4 : 3.0;
    final double gap = compact ? 1.5 : 2.0;

    return RepaintBoundary(
      child: Container(
        key: const Key('plush_prop_think'),
        constraints: BoxConstraints(
          minWidth: compact ? 14 : 18,
          minHeight: compact ? 11 : 13,
        ),
        padding: EdgeInsets.symmetric(
          horizontal: compact ? 3.0 : 4.5,
          vertical: compact ? 2.5 : 3.0,
        ),
        decoration: BoxDecoration(
          color: BfPalette.card(isDark),
          borderRadius: BorderRadius.circular(999),
          border: Border.all(
            color: BfPalette.border(isDark),
            width: 1.0,
          ),
          boxShadow: <BoxShadow>[
            BoxShadow(
              color: Colors.black.withValues(alpha: isDark ? 0.35 : 0.12),
              blurRadius: 3,
              offset: const Offset(0, 1),
            ),
          ],
        ),
        alignment: Alignment.center,
        child: ValueListenableBuilder<int>(
          valueListenable: _stepNotifier,
          builder: (BuildContext context, int step, Widget? _) {
            final double t = step / _quantizedSteps;
            Widget dot(int idx) {
              final double phase = (t - idx * 0.18) % 1.0;
              final double wave =
                  phase < 0.52 ? math.sin((phase / 0.52) * math.pi) : 0.0;
              final double dy = -(compact ? 1.3 : 1.7) * wave;
              final double scale = 0.78 + 0.22 * wave;
              return Transform.translate(
                offset: Offset(0, dy),
                child: Transform.scale(
                  scale: scale,
                  child: Container(
                    key: Key('plush_prop_think_dot_$idx'),
                    width: dotSize,
                    height: dotSize,
                    decoration: BoxDecoration(
                      color: widget.dotColor,
                      shape: BoxShape.circle,
                    ),
                  ),
                ),
              );
            }

            return Row(
              mainAxisSize: MainAxisSize.min,
              children: <Widget>[
                dot(0),
                SizedBox(width: gap),
                dot(1),
                SizedBox(width: gap),
                dot(2),
              ],
            );
          },
        ),
      ),
    );
  }
}

class _PropBadgePill extends StatelessWidget {
  const _PropBadgePill({
    super.key,
    required this.text,
    required this.bg,
    required this.fg,
    required this.compact,
  });

  final String text;
  final Color bg;
  final Color fg;
  final bool compact;

  @override
  Widget build(BuildContext context) {
    return Container(
      constraints: BoxConstraints(
        minWidth: compact ? 12 : 15,
        minHeight: compact ? 11 : 13,
      ),
      padding: EdgeInsets.symmetric(
        horizontal: compact ? 2.5 : 3.5,
        vertical: 0.5,
      ),
      decoration: BoxDecoration(
        color: bg,
        borderRadius: BorderRadius.circular(999),
      ),
      alignment: Alignment.center,
      child: Text(
        text,
        maxLines: 1,
        style: TextStyle(
          fontSize: compact ? 7.5 : 8.5,
          height: 1.05,
          fontWeight: FontWeight.w800,
          color: fg,
        ),
      ),
    );
  }
}

class _TinyLaptopPainter extends CustomPainter {
  const _TinyLaptopPainter({
    required this.lineColor,
    required this.baseColor,
    this.pulse = 0.0,
  });

  final Color lineColor;
  final Color baseColor;
  final double pulse;

  @override
  void paint(Canvas canvas, Size size) {
    final Paint topLinePaint = Paint()
      ..color = lineColor.withValues(alpha: 0.65 + 0.35 * pulse)
      ..strokeWidth = 1.2
      ..strokeCap = StrokeCap.round;
    final Paint bottomLinePaint = Paint()
      ..color = lineColor.withValues(alpha: 0.65 + 0.35 * (1.0 - pulse))
      ..strokeWidth = 1.2
      ..strokeCap = StrokeCap.round;
    canvas.drawLine(
      Offset(size.width * 0.22, size.height * 0.34),
      Offset(size.width * 0.78, size.height * 0.34),
      topLinePaint,
    );
    canvas.drawLine(
      Offset(size.width * 0.22, size.height * 0.62),
      Offset(size.width * 0.58, size.height * 0.62),
      bottomLinePaint,
    );
    final Paint basePaint = Paint()
      ..color = baseColor
      ..strokeWidth = 1.3
      ..strokeCap = StrokeCap.round;
    canvas.drawLine(
      Offset(size.width * 0.12, size.height * 0.88),
      Offset(size.width * 0.88, size.height * 0.88),
      basePaint,
    );
  }

  @override
  bool shouldRepaint(covariant _TinyLaptopPainter oldDelegate) =>
      oldDelegate.lineColor != lineColor ||
      oldDelegate.baseColor != baseColor ||
      (oldDelegate.pulse - pulse).abs() > 0.01;
}

import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../theme/bf_ui_primitives.dart';

/// Portal side identifier matching original Desktop `boot.js` (`'L'` / `'R'`).
enum PortalSide { left, right }

/// Theme palette matching original BF-090 `#boot` CSS variables 1:1.
class PortalSplashPalette {
  const PortalSplashPalette({
    required this.bg,
    required this.hole,
    required this.rim,
    required this.ink,
  });

  final Color bg;
  final Color hole;
  final Color rim;
  final Color ink;

  static const PortalSplashPalette light = PortalSplashPalette(
    bg: Color(0xFFF4F5F8),
    hole: Color(0xFF262A36),
    rim: Color(0xB3FFFFFF),
    ink: Color(0xFF6B7079),
  );

  static const PortalSplashPalette dark = PortalSplashPalette(
    bg: Color(0xFF16171B),
    hole: Color(0xFF05060A),
    rim: Color(0x29FFFFFF),
    ink: Color(0xFF9A9EA9),
  );

  static PortalSplashPalette of(bool isDark) => isDark ? dark : light;
}

/// Vertical semi-ellipse portal slit geometry (`slit(side)` in `boot.js`).
class PortalSlit {
  const PortalSlit({
    required this.x,
    required this.y,
    required this.rx,
    required this.ry,
  });

  final double x;
  final double y;
  final double rx;
  final double ry;
}

/// Portrait-adaptive responsive layout metrics for the 3-bot BF-090 portal queue.
class PortalSplashGeometry {
  const PortalSplashGeometry({
    required this.width,
    required this.height,
    this.maxQueue = 3,
  });

  final double width;
  final double height;
  final int maxQueue;

  double get groundY => height * 0.56;

  double get botSize {
    final double minSize = width < 291.0 ? 36.0 : 48.0;
    return math.min(width * 0.165, height * 0.12).clamp(minSize, 72.0);
  }

  double slotX(int index) {
    return width / 2.0 + (index - (maxQueue - 1) / 2.0) * botSize * 1.12;
  }

  double portalX(PortalSide side) {
    return side == PortalSide.left
        ? slotX(0) - botSize * 1.45
        : slotX(maxQueue - 1) + botSize * 1.45;
  }

  PortalSlit slit(PortalSide side, double openProgress) {
    final double s = botSize;
    final double p = openProgress.clamp(0.0, 2.0);
    return PortalSlit(
      x: portalX(side),
      y: groundY - s * 0.5,
      rx: s * 0.13 * p,
      ry: s * 0.64 * p,
    );
  }

  double get wordmarkFontSize => math.max(13.0, botSize * 0.16);
  double get wordmarkBaselineY => groundY + botSize * 0.55;

  bool arePortalsInsideViewport({double maxOvershoot = 1.15}) {
    final PortalSlit left = slit(PortalSide.left, maxOvershoot);
    final PortalSlit right = slit(PortalSide.right, maxOvershoot);
    return (left.x - left.rx) >= 0.0 && (right.x + right.rx) <= width;
  }
}

/// Easing and slit-envelope curves shared by BF-090 splash and dock blackhole portal.
class PortalEasing {
  const PortalEasing._();

  static double easeOut(double t) => 1.0 - math.pow(1.0 - t, 3).toDouble();

  static double easeInOut(double t) => t < 0.5
      ? 4.0 * t * t * t
      : 1.0 - math.pow(-2.0 * t + 2.0, 3).toDouble() / 2.0;

  static double easeBack(double t) {
    const double c = 1.9;
    return 1.0 +
        (c + 1.0) * math.pow(t - 1.0, 3).toDouble() +
        c * math.pow(t - 1.0, 2).toDouble();
  }

  static double easeLinear(double t) => t;
  static double easeIn(double t) => t * t * t;
  static double lerp(double a, double b, double t) => a + (b - a) * t;

  static double slitOpenEnvelope(double t, double openEnd, double closeStart) {
    if (t <= 0.0 || t >= 1.0) {
      return 0.0;
    }
    if (t < openEnd) {
      return Curves.easeOutBack.transform((t / openEnd).clamp(0.0, 1.0));
    }
    if (t <= closeStart) {
      return 1.0;
    }
    final double closeT =
        ((t - closeStart) / (1.0 - closeStart)).clamp(0.0, 1.0);
    return (1.0 - Curves.easeInCubic.transform(closeT)).clamp(0.0, 1.0);
  }
}

typedef PortalEasingFn = double Function(double t);

class PortalTween {
  PortalTween({
    required this.startMs,
    required this.durationMs,
    required this.onUpdate,
    required this.easing,
    this.onComplete,
    this.ownerTag,
    this.isExit = false,
  });

  final double startMs;
  final double durationMs;
  final void Function(double t) onUpdate;
  final PortalEasingFn easing;
  final VoidCallback? onComplete;
  final Object? ownerTag;
  final bool isExit;
}

/// Deterministic `clockMs`-driven tween scheduler with zero `Timer` allocations.
class PortalTweenTimeline {
  double clockMs = 0.0;
  final List<PortalTween> _tweens = <PortalTween>[];

  void clear() => _tweens.clear();

  void add(
    double ms,
    void Function(double t) onUpdate, {
    PortalEasingFn easing = PortalEasing.easeOut,
    VoidCallback? onComplete,
    Object? ownerTag,
    bool isExit = false,
  }) {
    _tweens.add(
      PortalTween(
        startMs: clockMs,
        durationMs: math.max(1.0, ms),
        onUpdate: onUpdate,
        easing: easing,
        onComplete: onComplete,
        ownerTag: ownerTag,
        isExit: isExit,
      ),
    );
  }

  void wait(double ms, {required VoidCallback onDone, Object? ownerTag}) {
    if (ms <= 0.0) {
      onDone();
      return;
    }
    add(ms, (_) {}, onComplete: onDone, ownerTag: ownerTag);
  }

  void advance(double rawDtMs, {required bool Function() isStopped}) {
    final double dt = rawDtMs.clamp(0.0, 64.0);
    clockMs += dt;

    int guard = 0;
    while (guard++ < 32) {
      final List<PortalTween> snapshot = List<PortalTween>.from(_tweens);
      final List<PortalTween> doneList = <PortalTween>[];
      for (final PortalTween tw in snapshot) {
        if (!_tweens.contains(tw)) {
          continue;
        }
        final double k = ((clockMs - tw.startMs) / tw.durationMs).clamp(0.0, 1.0);
        tw.onUpdate(tw.easing(k));
        if (k >= 1.0) {
          _tweens.remove(tw);
          doneList.add(tw);
        }
      }
      if (doneList.isEmpty) {
        break;
      }
      for (final PortalTween tw in doneList) {
        tw.onComplete?.call();
        if (isStopped()) {
          return;
        }
      }
      final bool hasImmediate = _tweens.any(
        (PortalTween tw) => ((clockMs - tw.startMs) / tw.durationMs) >= 1.0,
      );
      if (!hasImmediate) {
        break;
      }
    }
  }
}

/// Shared vertical semi-ellipse blackhole slit renderer used by both the BF-090
/// launch splash stage and the dock blackhole portal switcher.
void paintPortalSlit(
  Canvas canvas, {
  required PortalSide side,
  required PortalSlit slit,
  required Color holeColor,
  required Color rimColor,
  double rimStrokeWidth = 1.5,
  Color? haloColor,
  double haloInflate = 2.2,
  double haloStrokeWidth = 3.0,
}) {
  final Rect rect = Rect.fromCenter(
    center: Offset(slit.x, slit.y),
    width: slit.rx * 2.0,
    height: slit.ry * 2.0,
  );
  final double startAngle =
      side == PortalSide.left ? -math.pi / 2.0 : math.pi / 2.0;

  if (haloColor != null) {
    canvas.drawArc(
      rect.inflate(haloInflate),
      startAngle,
      math.pi,
      false,
      Paint()
        ..color = haloColor
        ..style = PaintingStyle.stroke
        ..strokeWidth = haloStrokeWidth
        ..isAntiAlias = true,
    );
  }

  final Path holePath = Path()
    ..arcTo(rect, startAngle, math.pi, false)
    ..close();
  canvas.drawPath(
    holePath,
    Paint()
      ..color = holeColor
      ..style = PaintingStyle.fill
      ..isAntiAlias = true,
  );

  final Path rimPath = Path()..arcTo(rect, startAngle, math.pi, false);
  canvas.drawPath(
    rimPath,
    Paint()
      ..color = rimColor
      ..style = PaintingStyle.stroke
      ..strokeWidth = rimStrokeWidth
      ..isAntiAlias = true,
  );
}

/// Clips ONLY along the horizontal X axis so blackhole portal squeeze-in/out
/// animations clip cleanly at the left/right portal slits while top micro-props
/// and corner status badges are NEVER clipped (`BF-488`).
class PortalHorizontalOnlyClipper extends CustomClipper<Rect> {
  const PortalHorizontalOnlyClipper();

  @override
  Rect getClip(Size size) =>
      Rect.fromLTRB(0, -28, size.width, size.height + 28);

  @override
  bool shouldReclip(covariant PortalHorizontalOnlyClipper oldClipper) => false;
}

/// Clips an emerging/departing splash actor cleanly along a vertical portal edge.
class PortalEdgeClipper extends CustomClipper<Rect> {
  const PortalEdgeClipper({
    required this.side,
    required this.portalX,
  });

  final PortalSide side;
  final double portalX;

  @override
  Rect getClip(Size size) {
    final double x = portalX.clamp(0.0, size.width);
    if (side == PortalSide.left) {
      return Rect.fromLTWH(x, 0.0, math.max(0.0, size.width - x), size.height);
    }
    return Rect.fromLTWH(0.0, 0.0, x, size.height);
  }

  @override
  bool shouldReclip(covariant PortalEdgeClipper oldClipper) {
    return oldClipper.side != side || (oldClipper.portalX - portalX).abs() > 0.1;
  }
}

/// Paints left/right edge blackhole slits and tap ring pulse for [BlackholePortalWidget].
class BlackholeEdgeSlitsPainter extends CustomPainter {
  const BlackholeEdgeSlitsPainter({
    required this.leftSlit,
    required this.rightSlit,
    required this.ringPulse,
    required this.isDark,
  });

  final double leftSlit;
  final double rightSlit;
  final double ringPulse;
  final bool isDark;

  @override
  void paint(Canvas canvas, Size size) {
    if (ringPulse > 0.005 && ringPulse < 0.995) {
      final double ease = Curves.easeOutCubic.transform(ringPulse);
      final double radius = (size.width * 0.40) * (0.86 + 0.46 * ease);
      final double alpha = (1.0 - ease) * (isDark ? 0.46 : 0.34);
      canvas.drawCircle(
        Offset(size.width / 2.0, size.height / 2.0),
        radius,
        Paint()
          ..color = BfPalette.brandOrange.withValues(alpha: alpha.clamp(0.0, 1.0))
          ..style = PaintingStyle.stroke
          ..strokeWidth = 2.0 * (1.0 - ease * 0.5)
          ..isAntiAlias = true,
      );
    }

    if (leftSlit > 0.01) {
      _paintEdgeSlit(canvas, size, side: PortalSide.left, open: leftSlit);
    }
    if (rightSlit > 0.01) {
      _paintEdgeSlit(canvas, size, side: PortalSide.right, open: rightSlit);
    }
  }

  void _paintEdgeSlit(
    Canvas canvas,
    Size size, {
    required PortalSide side,
    required double open,
  }) {
    final double p = open.clamp(0.0, 1.3);
    final double rx = size.width * 0.13 * p;
    final double ry = size.height * 0.44 * p;
    if (rx <= 0.2 || ry <= 0.2) {
      return;
    }
    final double cx = side == PortalSide.left ? 1.0 : size.width - 1.0;
    final double cy = size.height * 0.5;
    paintPortalSlit(
      canvas,
      side: side,
      slit: PortalSlit(x: cx, y: cy, rx: rx, ry: ry),
      holeColor: isDark ? const Color(0xFF05060A) : const Color(0xFF1F2430),
      rimColor: isDark
          ? Colors.white.withValues(alpha: 0.28)
          : Colors.white.withValues(alpha: 0.78),
      rimStrokeWidth: 1.25,
      haloColor: BfPalette.brandOrange.withValues(
        alpha: (0.28 * p).clamp(0.0, 0.35),
      ),
    );
  }

  @override
  bool shouldRepaint(covariant BlackholeEdgeSlitsPainter oldDelegate) =>
      (oldDelegate.leftSlit - leftSlit).abs() > 0.003 ||
      (oldDelegate.rightSlit - rightSlit).abs() > 0.003 ||
      (oldDelegate.ringPulse - ringPulse).abs() > 0.003 ||
      oldDelegate.isDark != isDark;
}

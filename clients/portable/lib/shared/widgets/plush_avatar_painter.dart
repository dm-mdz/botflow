import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import 'plush_compositor.dart';

/// Pure vector eye expression painter (`smile` vs `sparkle`/default) shared by
/// composited `.webp` plush rigs and the vector silhouette fallback.
class PlushEyesPainter extends CustomPainter {
  const PlushEyesPainter({
    required this.rigSize,
    required this.eyes,
    required this.expression,
  });

  final int rigSize;
  final List<PlushEyeCoord> eyes;
  final String expression;

  static const Color _ink = Color(0xFF16161B);

  @override
  void paint(Canvas canvas, Size size) {
    final double eyeScale =
        size.width / (rigSize > 0 ? rigSize : PlushCompositor.viewBoxSize);
    final double vbScale = size.width / PlushCompositor.viewBoxSize;
    final Paint fill = Paint()
      ..color = _ink
      ..style = PaintingStyle.fill
      ..isAntiAlias = true;
    final Paint shine = Paint()
      ..color = Colors.white
      ..style = PaintingStyle.fill
      ..isAntiAlias = true;
    final Paint arc = Paint()
      ..color = _ink
      ..style = PaintingStyle.stroke
      ..strokeCap = StrokeCap.round
      ..isAntiAlias = true;

    for (final PlushEyeCoord eye in eyes) {
      final double cx = eye.cx * eyeScale;
      final double cy = eye.cy * eyeScale;
      final double rx = eye.rx * eyeScale;
      final double ry = eye.ry * eyeScale;

      canvas.save();
      canvas.translate(cx, cy);
      if (expression == 'smile') {
        arc.strokeWidth = math.max(5.5 * vbScale, rx * 0.72);
        final Path path = Path()
          ..moveTo(-rx * 1.15, ry * 0.25)
          ..quadraticBezierTo(0, -ry * 0.85, rx * 1.15, ry * 0.25);
        canvas.drawPath(path, arc);
      } else {
        // Default / 'sparkle' (and any non-smile fallback) always draws bright highlight.
        canvas.drawOval(
          Rect.fromCenter(center: Offset.zero, width: rx * 2.0, height: ry * 2.0),
          fill,
        );
        canvas.drawCircle(
          Offset(-rx * 0.28, -ry * 0.30),
          math.max(2.2 * vbScale, rx * 0.35),
          shine,
        );
      }
      canvas.restore();
    }
  }

  @override
  bool shouldRepaint(covariant PlushEyesPainter oldDelegate) =>
      oldDelegate.rigSize != rigSize ||
      oldDelegate.expression != expression ||
      oldDelegate.eyes != eyes;
}

/// Shape-aware vector plush fallback rendered immediately before async `.webp` bake
/// or in headless test environments without asset decoding.
class PlushFallbackPainter extends CustomPainter {
  const PlushFallbackPainter({
    required this.look,
    required this.eyesExpression,
    required this.isBusy,
  });

  final PlushLook look;
  final String eyesExpression;
  final bool isBusy;

  @override
  void paint(Canvas canvas, Size size) {
    final Offset c = Offset(size.width / 2, size.height / 2);
    final double r = (size.width / 2) * 0.90;
    final Color base = look.bodyColor;
    final Paint bodyPaint = Paint()
      ..shader = RadialGradient(
        center: const Alignment(-0.25, -0.35),
        radius: 0.95,
        colors: <Color>[Color.lerp(base, Colors.white, 0.28)!, base],
      ).createShader(Rect.fromCircle(center: c, radius: r))
      ..style = PaintingStyle.fill;

    switch (look.shape) {
      case 'squircle':
        canvas.drawRRect(
          RRect.fromRectAndRadius(
            Rect.fromCenter(center: c, width: r * 1.82, height: r * 1.82),
            Radius.circular(r * 0.56),
          ),
          bodyPaint,
        );
      case 'drop':
        final Path p = Path()
          ..moveTo(c.dx, c.dy - r)
          ..quadraticBezierTo(c.dx + r * 1.05, c.dy + r * 0.1, c.dx, c.dy + r)
          ..quadraticBezierTo(c.dx - r * 1.05, c.dy + r * 0.1, c.dx, c.dy - r)
          ..close();
        canvas.drawPath(p, bodyPaint);
      case 'diamond':
        final Path p = Path()
          ..moveTo(c.dx, c.dy - r)
          ..lineTo(c.dx + r * 0.92, c.dy)
          ..lineTo(c.dx, c.dy + r)
          ..lineTo(c.dx - r * 0.92, c.dy)
          ..close();
        canvas.drawPath(p, bodyPaint);
      case 'soft_triangle':
        final Path p = Path()
          ..moveTo(c.dx, c.dy - r * 0.95)
          ..quadraticBezierTo(c.dx + r, c.dy + r * 0.85, c.dx, c.dy + r * 0.88)
          ..quadraticBezierTo(c.dx - r, c.dy + r * 0.85, c.dx, c.dy - r * 0.95)
          ..close();
        canvas.drawPath(p, bodyPaint);
      case 'hexagon':
      case 'hexagon_pointy':
        final double rotOffset = look.shape == 'hexagon_pointy' ? -math.pi / 2 : 0.0;
        final Path p = Path();
        for (int i = 0; i < 6; i += 1) {
          final double angle = rotOffset + i * math.pi / 3;
          final double px = c.dx + r * 0.94 * math.cos(angle);
          final double py = c.dy + r * 0.94 * math.sin(angle);
          if (i == 0) {
            p.moveTo(px, py);
          } else {
            p.lineTo(px, py);
          }
        }
        p.close();
        canvas.drawPath(p, bodyPaint);
      case 'cloud':
      case 'flower6':
        canvas.drawCircle(
          Offset(c.dx - r * 0.36, c.dy - r * 0.28),
          r * 0.54,
          bodyPaint,
        );
        canvas.drawCircle(
          Offset(c.dx + r * 0.36, c.dy - r * 0.28),
          r * 0.54,
          bodyPaint,
        );
        canvas.drawCircle(Offset(c.dx, c.dy + r * 0.08), r * 0.78, bodyPaint);
      default:
        canvas.drawCircle(c, r * 0.90, bodyPaint);
    }

    // Draw plush eyes cleanly centered on silhouette.
    final PlushEyesPainter eyesPainter = PlushEyesPainter(
      rigSize: PlushCompositor.viewBoxSize,
      eyes: PlushCompositor.defaultEyes,
      expression: eyesExpression,
    );
    eyesPainter.paint(canvas, size);
  }

  @override
  bool shouldRepaint(covariant PlushFallbackPainter oldDelegate) =>
      oldDelegate.look.cacheKey != look.cacheKey ||
      oldDelegate.eyesExpression != eyesExpression ||
      oldDelegate.isBusy != isBusy;
}

/// Styled floating poke speech bubble surface for [PlushAvatar].
class PlushPokeBubbleSurface extends StatelessWidget {
  const PlushPokeBubbleSurface({
    super.key,
    required this.line,
  });

  final String line;

  @override
  Widget build(BuildContext context) {
    final bool isDark = Theme.of(context).brightness == Brightness.dark;
    return Container(
      key: const Key('plush_poke_bubble'),
      padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 5),
      decoration: BoxDecoration(
        color: isDark ? const Color(0xFF232730) : const Color(0xFF181B22),
        borderRadius: BorderRadius.circular(11),
        border: Border.all(
          color: Colors.white.withValues(alpha: isDark ? 0.14 : 0.08),
          width: 0.8,
        ),
        boxShadow: <BoxShadow>[
          BoxShadow(
            color: Colors.black.withValues(alpha: isDark ? 0.44 : 0.24),
            blurRadius: 12,
            offset: const Offset(0, 4),
          ),
        ],
      ),
      child: Text(
        line,
        maxLines: 1,
        overflow: TextOverflow.ellipsis,
        textAlign: TextAlign.center,
        style: const TextStyle(
          fontSize: 11,
          fontWeight: FontWeight.w500,
          height: 1.25,
          color: Color(0xFFF8FAFC),
          decoration: TextDecoration.none,
        ),
      ),
    );
  }
}

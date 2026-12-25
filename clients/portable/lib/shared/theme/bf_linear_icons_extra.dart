import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import 'bf_linear_icons.dart';

/// Paints additional Lucide-aligned 24x24 linear glyphs extracted from
/// `bf_linear_icons.dart` so every file stays well within the 800-line budget.
bool paintExtraBfLinearIcon(
  Canvas canvas,
  double s,
  Paint paint,
  BfIconKind kind,
) {
  switch (kind) {
    case BfIconKind.pin:
      // Lucide `Pin` (1:1 match with Desktop `sidebar-menu-builder.ts` toggle-pin).
      canvas.drawLine(
        Offset(12.0 * s, 17.0 * s),
        Offset(12.0 * s, 22.0 * s),
        paint,
      );
      final Path pinBody = Path()
        ..moveTo(9.0 * s, 10.76 * s)
        ..cubicTo(9.0 * s, 11.45 * s, 8.63 * s, 12.1 * s, 8.02 * s, 12.44 * s)
        ..lineTo(5.98 * s, 13.56 * s)
        ..cubicTo(5.37 * s, 13.9 * s, 5.0 * s, 14.55 * s, 5.0 * s, 15.24 * s)
        ..lineTo(5.0 * s, 16.0 * s)
        ..cubicTo(5.0 * s, 16.55 * s, 5.45 * s, 17.0 * s, 6.0 * s, 17.0 * s)
        ..lineTo(18.0 * s, 17.0 * s)
        ..cubicTo(18.55 * s, 17.0 * s, 19.0 * s, 16.55 * s, 19.0 * s, 16.0 * s)
        ..lineTo(19.0 * s, 15.24 * s)
        ..cubicTo(19.0 * s, 14.55 * s, 18.63 * s, 13.9 * s, 18.02 * s, 13.56 * s)
        ..lineTo(15.98 * s, 12.44 * s)
        ..cubicTo(15.37 * s, 12.1 * s, 15.0 * s, 11.45 * s, 15.0 * s, 10.76 * s)
        ..lineTo(15.0 * s, 7.0 * s)
        ..cubicTo(15.0 * s, 5.9 * s, 15.9 * s, 5.0 * s, 17.0 * s, 5.0 * s)
        ..lineTo(17.0 * s, 4.0 * s)
        ..cubicTo(17.0 * s, 3.45 * s, 16.55 * s, 3.0 * s, 16.0 * s, 3.0 * s)
        ..lineTo(8.0 * s, 3.0 * s)
        ..cubicTo(7.45 * s, 3.0 * s, 7.0 * s, 3.45 * s, 7.0 * s, 4.0 * s)
        ..lineTo(7.0 * s, 5.0 * s)
        ..cubicTo(8.1 * s, 5.0 * s, 9.0 * s, 5.9 * s, 9.0 * s, 7.0 * s)
        ..close();
      canvas.drawPath(pinBody, paint);
      return true;
    case BfIconKind.pause:
      // Lucide `Pause` (two vertical rounded bars).
      canvas.drawRRect(
        RRect.fromRectAndRadius(
          Rect.fromLTWH(6.0 * s, 4.0 * s, 4.0 * s, 16.0 * s),
          Radius.circular(1.2 * s),
        ),
        paint,
      );
      canvas.drawRRect(
        RRect.fromRectAndRadius(
          Rect.fromLTWH(14.0 * s, 4.0 * s, 4.0 * s, 16.0 * s),
          Radius.circular(1.2 * s),
        ),
        paint,
      );
      return true;
    case BfIconKind.archive:
      // Lucide `Archive` (box lid + container + center handle).
      canvas.drawRRect(
        RRect.fromRectAndRadius(
          Rect.fromLTWH(2.0 * s, 3.0 * s, 20.0 * s, 5.0 * s),
          Radius.circular(1.2 * s),
        ),
        paint,
      );
      final Path box = Path()
        ..moveTo(4.0 * s, 8.0 * s)
        ..lineTo(4.0 * s, 19.0 * s)
        ..quadraticBezierTo(4.0 * s, 21.0 * s, 6.0 * s, 21.0 * s)
        ..lineTo(18.0 * s, 21.0 * s)
        ..quadraticBezierTo(20.0 * s, 21.0 * s, 20.0 * s, 19.0 * s)
        ..lineTo(20.0 * s, 8.0 * s);
      canvas.drawPath(box, paint);
      canvas.drawLine(
        Offset(10.0 * s, 12.0 * s),
        Offset(14.0 * s, 12.0 * s),
        paint,
      );
      return true;
    case BfIconKind.eyeOff:
      // Lucide `EyeOff` (eye arc with diagonal strike-through).
      final Path upper = Path()
        ..moveTo(10.73 * s, 5.08 * s)
        ..cubicTo(11.15 * s, 5.03 * s, 11.57 * s, 5.0 * s, 12.0 * s, 5.0 * s)
        ..cubicTo(17.0 * s, 5.0 * s, 20.7 * s, 8.2 * s, 22.0 * s, 12.0 * s)
        ..cubicTo(21.48 * s, 13.52 * s, 20.55 * s, 14.92 * s, 19.3 * s, 16.0 * s);
      canvas.drawPath(upper, paint);
      final Path lower = Path()
        ..moveTo(6.61 * s, 6.61 * s)
        ..cubicTo(4.62 * s, 7.96 * s, 3.06 * s, 9.85 * s, 2.0 * s, 12.0 * s)
        ..cubicTo(3.3 * s, 15.8 * s, 7.0 * s, 19.0 * s, 12.0 * s, 19.0 * s)
        ..cubicTo(13.92 * s, 19.0 * s, 15.69 * s, 18.46 * s, 17.2 * s, 17.55 * s);
      canvas.drawPath(lower, paint);
      canvas.drawArc(
        Rect.fromCircle(center: Offset(12.0 * s, 12.0 * s), radius: 3.0 * s),
        0.55,
        math.pi * 0.85,
        false,
        paint,
      );
      canvas.drawLine(
        Offset(2.5 * s, 2.5 * s),
        Offset(21.5 * s, 21.5 * s),
        paint,
      );
      return true;
    case BfIconKind.image:
      // Lucide `Image` (rounded frame + sun circle + landscape polyline).
      canvas.drawRRect(
        RRect.fromRectAndRadius(
          Rect.fromLTWH(3.0 * s, 3.0 * s, 18.0 * s, 18.0 * s),
          Radius.circular(2.4 * s),
        ),
        paint,
      );
      canvas.drawCircle(Offset(9.0 * s, 9.0 * s), 1.8 * s, paint);
      canvas.drawPath(
        Path()
          ..moveTo(21.0 * s, 15.0 * s)
          ..lineTo(16.0 * s, 10.0 * s)
          ..lineTo(5.0 * s, 21.0 * s),
        paint,
      );
      return true;
    case BfIconKind.atSign:
      // Lucide `AtSign` (center circle + outer wrap arc).
      canvas.drawCircle(Offset(12.0 * s, 12.0 * s), 4.0 * s, paint);
      canvas.drawPath(
        Path()
          ..moveTo(16.0 * s, 8.0 * s)
          ..lineTo(16.0 * s, 13.0 * s)
          ..arcToPoint(
            Offset(22.0 * s, 13.0 * s),
            radius: Radius.circular(3.0 * s),
            clockwise: false,
          )
          ..lineTo(22.0 * s, 12.0 * s)
          ..arcToPoint(
            Offset(12.0 * s, 2.0 * s),
            radius: Radius.circular(10.0 * s),
            clockwise: false,
          )
          ..arcToPoint(
            Offset(2.0 * s, 12.0 * s),
            radius: Radius.circular(10.0 * s),
            clockwise: false,
          )
          ..arcToPoint(
            Offset(12.0 * s, 22.0 * s),
            radius: Radius.circular(10.0 * s),
            clockwise: false,
          )
          ..cubicTo(14.5 * s, 22.0 * s, 16.5 * s, 21.2 * s, 18.0 * s, 20.0 * s),
        paint,
      );
      return true;
    case BfIconKind.slashSquare:
      // Lucide `SquareSlash` (rounded square + diagonal slash).
      canvas.drawRRect(
        RRect.fromRectAndRadius(
          Rect.fromLTWH(3.0 * s, 3.0 * s, 18.0 * s, 18.0 * s),
          Radius.circular(2.6 * s),
        ),
        paint,
      );
      canvas.drawLine(
        Offset(9.0 * s, 15.0 * s),
        Offset(15.0 * s, 9.0 * s),
        paint,
      );
      return true;
    case BfIconKind.copy:
      // Lucide `Copy` (front 14x14 rounded rect + rear L-outline).
      canvas.drawRRect(
        RRect.fromRectAndRadius(
          Rect.fromLTWH(8.0 * s, 8.0 * s, 14.0 * s, 14.0 * s),
          Radius.circular(2.0 * s),
        ),
        paint,
      );
      canvas.drawPath(
        Path()
          ..moveTo(4.0 * s, 16.0 * s)
          ..cubicTo(2.9 * s, 16.0 * s, 2.0 * s, 15.1 * s, 2.0 * s, 14.0 * s)
          ..lineTo(2.0 * s, 4.0 * s)
          ..cubicTo(2.0 * s, 2.9 * s, 2.9 * s, 2.0 * s, 4.0 * s, 2.0 * s)
          ..lineTo(14.0 * s, 2.0 * s)
          ..cubicTo(15.1 * s, 2.0 * s, 16.0 * s, 2.9 * s, 16.0 * s, 4.0 * s),
        paint,
      );
      return true;
    case BfIconKind.quote:
      canvas.drawPath(
        Path()
          ..moveTo(9.0 * s, 17.5 * s)
          ..lineTo(9.0 * s, 11.5 * s)
          ..lineTo(4.5 * s, 11.5 * s)
          ..lineTo(4.5 * s, 15.5 * s)
          ..quadraticBezierTo(4.5 * s, 17.5 * s, 6.5 * s, 17.5 * s)
          ..close()
          ..moveTo(4.5 * s, 11.5 * s)
          ..quadraticBezierTo(4.5 * s, 7.0 * s, 8.5 * s, 6.0 * s),
        paint,
      );
      canvas.drawPath(
        Path()
          ..moveTo(19.5 * s, 17.5 * s)
          ..lineTo(19.5 * s, 11.5 * s)
          ..lineTo(15.0 * s, 11.5 * s)
          ..lineTo(15.0 * s, 15.5 * s)
          ..quadraticBezierTo(15.0 * s, 17.5 * s, 17.0 * s, 17.5 * s)
          ..close()
          ..moveTo(15.0 * s, 11.5 * s)
          ..quadraticBezierTo(15.0 * s, 7.0 * s, 19.0 * s, 6.0 * s),
        paint,
      );
      return true;
    case BfIconKind.settings:
      canvas.drawCircle(Offset(12.0 * s, 12.0 * s), 3.1 * s, paint);
      canvas.drawCircle(Offset(12.0 * s, 12.0 * s), 6.8 * s, paint);
      for (int i = 0; i < 8; i++) {
        final double a = i * math.pi / 4.0;
        canvas.drawLine(
          Offset((12.0 + 6.8 * math.cos(a)) * s, (12.0 + 6.8 * math.sin(a)) * s),
          Offset((12.0 + 9.4 * math.cos(a)) * s, (12.0 + 9.4 * math.sin(a)) * s),
          paint,
        );
      }
      return true;
    case BfIconKind.shield:
      // Lucide `ShieldCheck` (1:1 match with Desktop `icon-paths.ts`).
      final Path shield = Path()
        ..moveTo(20.0 * s, 13.0 * s)
        ..cubicTo(20.0 * s, 18.0 * s, 16.5 * s, 20.5 * s, 12.34 * s, 21.95 * s)
        ..cubicTo(12.12 * s, 22.02 * s, 11.88 * s, 22.02 * s, 11.67 * s, 21.94 * s)
        ..cubicTo(7.5 * s, 20.5 * s, 4.0 * s, 18.0 * s, 4.0 * s, 13.0 * s)
        ..lineTo(4.0 * s, 6.0 * s)
        ..cubicTo(4.0 * s, 5.45 * s, 4.45 * s, 5.0 * s, 5.0 * s, 5.0 * s)
        ..cubicTo(7.0 * s, 5.0 * s, 9.5 * s, 3.8 * s, 11.24 * s, 2.28 * s)
        ..cubicTo(11.67 * s, 1.91 * s, 12.33 * s, 1.91 * s, 12.76 * s, 2.28 * s)
        ..cubicTo(14.51 * s, 3.81 * s, 17.0 * s, 5.0 * s, 19.0 * s, 5.0 * s)
        ..cubicTo(19.55 * s, 5.0 * s, 20.0 * s, 5.45 * s, 20.0 * s, 6.0 * s)
        ..close();
      canvas.drawPath(shield, paint);
      final Path tick = Path()
        ..moveTo(9.0 * s, 12.0 * s)
        ..lineTo(11.0 * s, 14.0 * s)
        ..lineTo(15.0 * s, 10.0 * s);
      canvas.drawPath(tick, paint);
      return true;
    case BfIconKind.pencil:
      // Lucide `Pencil` (body + diagonal collar line `m15 5 4 4`).
      final Path pen = Path()
        ..moveTo(21.17 * s, 6.81 * s)
        ..cubicTo(22.27 * s, 5.71 * s, 22.27 * s, 3.93 * s, 21.17 * s, 2.83 * s)
        ..cubicTo(20.07 * s, 1.73 * s, 18.29 * s, 1.73 * s, 17.19 * s, 2.83 * s)
        ..lineTo(3.84 * s, 16.17 * s)
        ..lineTo(2.52 * s, 20.53 * s)
        ..cubicTo(2.42 * s, 20.86 * s, 2.74 * s, 21.18 * s, 3.07 * s, 21.08 * s)
        ..lineTo(7.43 * s, 19.76 * s)
        ..close();
      canvas.drawPath(pen, paint);
      canvas.drawLine(
        Offset(15.0 * s, 5.0 * s),
        Offset(19.0 * s, 9.0 * s),
        paint,
      );
      return true;
    case BfIconKind.refresh:
      // Lucide `RefreshCw` (dual opposing curved arrows matching Desktop).
      final Path topArc = Path()
        ..moveTo(3.0 * s, 12.0 * s)
        ..arcToPoint(
          Offset(12.0 * s, 3.0 * s),
          radius: Radius.circular(9.0 * s),
          clockwise: true,
        )
        ..cubicTo(15.1 * s, 3.0 * s, 17.9 * s, 4.4 * s, 19.8 * s, 6.7 * s)
        ..lineTo(21.0 * s, 8.0 * s);
      canvas.drawPath(topArc, paint);
      canvas.drawPath(
        Path()
          ..moveTo(21.0 * s, 3.0 * s)
          ..lineTo(21.0 * s, 8.0 * s)
          ..lineTo(16.0 * s, 8.0 * s),
        paint,
      );
      final Path botArc = Path()
        ..moveTo(21.0 * s, 12.0 * s)
        ..arcToPoint(
          Offset(12.0 * s, 21.0 * s),
          radius: Radius.circular(9.0 * s),
          clockwise: true,
        )
        ..cubicTo(8.9 * s, 21.0 * s, 6.1 * s, 19.6 * s, 4.2 * s, 17.3 * s)
        ..lineTo(3.0 * s, 16.0 * s);
      canvas.drawPath(botArc, paint);
      canvas.drawPath(
        Path()
          ..moveTo(8.0 * s, 16.0 * s)
          ..lineTo(3.0 * s, 16.0 * s)
          ..lineTo(3.0 * s, 21.0 * s),
        paint,
      );
      return true;
    case BfIconKind.trash:
      // Lucide `Trash2` (top bar + U-handle + bin + 2 interior vertical slats).
      canvas.drawLine(Offset(3.0 * s, 6.0 * s), Offset(21.0 * s, 6.0 * s), paint);
      canvas.drawPath(
        Path()
          ..moveTo(8.0 * s, 6.0 * s)
          ..lineTo(8.0 * s, 4.0 * s)
          ..quadraticBezierTo(8.0 * s, 2.0 * s, 10.0 * s, 2.0 * s)
          ..lineTo(14.0 * s, 2.0 * s)
          ..quadraticBezierTo(16.0 * s, 2.0 * s, 16.0 * s, 4.0 * s)
          ..lineTo(16.0 * s, 6.0 * s),
        paint,
      );
      canvas.drawPath(
        Path()
          ..moveTo(5.0 * s, 6.0 * s)
          ..lineTo(5.0 * s, 20.0 * s)
          ..quadraticBezierTo(5.0 * s, 22.0 * s, 7.0 * s, 22.0 * s)
          ..lineTo(17.0 * s, 22.0 * s)
          ..quadraticBezierTo(19.0 * s, 22.0 * s, 19.0 * s, 20.0 * s)
          ..lineTo(19.0 * s, 6.0 * s),
        paint,
      );
      canvas.drawLine(Offset(10.0 * s, 11.0 * s), Offset(10.0 * s, 17.0 * s), paint);
      canvas.drawLine(Offset(14.0 * s, 11.0 * s), Offset(14.0 * s, 17.0 * s), paint);
      return true;
    case BfIconKind.sparkles:
      // Lucide `Sparkles` (curved 4-point star + top-right plus + bottom-left spark).
      canvas.drawPath(
        Path()
          ..moveTo(11.5 * s, 2.5 * s)
          ..quadraticBezierTo(12.2 * s, 9.8 * s, 19.5 * s, 10.5 * s)
          ..quadraticBezierTo(12.2 * s, 11.2 * s, 11.5 * s, 18.5 * s)
          ..quadraticBezierTo(10.8 * s, 11.2 * s, 3.5 * s, 10.5 * s)
          ..quadraticBezierTo(10.8 * s, 9.8 * s, 11.5 * s, 2.5 * s)
          ..close(),
        paint,
      );
      canvas.drawLine(Offset(20.0 * s, 3.0 * s), Offset(20.0 * s, 7.0 * s), paint);
      canvas.drawLine(Offset(18.0 * s, 5.0 * s), Offset(22.0 * s, 5.0 * s), paint);
      canvas.drawLine(Offset(4.0 * s, 17.0 * s), Offset(4.0 * s, 19.5 * s), paint);
      canvas.drawLine(Offset(2.75 * s, 18.25 * s), Offset(5.25 * s, 18.25 * s), paint);
      return true;
    case BfIconKind.cornerDownLeft:
      // Lucide `CornerDownLeft` (`BF-674` pure-icon queue action).
      canvas.drawPath(
        Path()
          ..moveTo(9.0 * s, 10.0 * s)
          ..lineTo(4.0 * s, 15.0 * s)
          ..lineTo(9.0 * s, 20.0 * s),
        paint,
      );
      canvas.drawPath(
        Path()
          ..moveTo(20.0 * s, 4.0 * s)
          ..lineTo(20.0 * s, 11.0 * s)
          ..quadraticBezierTo(20.0 * s, 15.0 * s, 16.0 * s, 15.0 * s)
          ..lineTo(4.0 * s, 15.0 * s),
        paint,
      );
      return true;
    case BfIconKind.leaf:
      // Exact 2-path 24x24 linear `Leaf` vector (`BF-703`, 1:1 Desktop `icon-paths.ts`).
      canvas.drawPath(
        Path()
          ..moveTo(11.0 * s, 20.0 * s)
          ..arcToPoint(
            Offset(9.8 * s, 6.1 * s),
            radius: Radius.circular(7.0 * s),
            largeArc: false,
            clockwise: true,
          )
          ..cubicTo(15.5 * s, 5.0 * s, 17.0 * s, 4.48 * s, 19.0 * s, 2.0 * s)
          ..cubicTo(20.0 * s, 4.0 * s, 21.0 * s, 6.18 * s, 21.0 * s, 10.0 * s)
          ..cubicTo(21.0 * s, 15.5 * s, 16.22 * s, 20.0 * s, 11.0 * s, 20.0 * s)
          ..close(),
        paint,
      );
      canvas.drawPath(
        Path()
          ..moveTo(2.0 * s, 21.0 * s)
          ..cubicTo(2.0 * s, 18.0 * s, 3.85 * s, 15.64 * s, 7.08 * s, 15.0 * s)
          ..cubicTo(9.5 * s, 14.52 * s, 12.0 * s, 13.0 * s, 13.0 * s, 12.0 * s),
        paint,
      );
      return true;
    default:
      return false;
  }
}

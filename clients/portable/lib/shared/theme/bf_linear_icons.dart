import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import 'bf_linear_icons_extra.dart';

/// Semantic linear icon identifiers aligned with BotFlow Mobile v2.1 & Desktop `icon-paths.ts`.
/// Pure CustomPaint vector paths — zero Emoji, zero SVG `<text>`, zero extra packages.
enum BfIconKind {
  home,
  bot,
  folder,
  shield,
  menu,
  bell,
  plus,
  search,
  close,
  check,
  chevronLeft,
  chevronRight,
  chevronDown,
  arrowUp,
  arrowLeft,
  layers,
  pencil,
  qrCode,
  devices,
  remoteScreen,
  clock,
  lock,
  barChart,
  pieChart,
  refresh,
  users,
  list,
  more,
  trash,
  sparkles,
  paperclip,
  mic,
  sliders,
  stop,
  sun,
  moon,
  globe,
  zap,
  cpu,
  alertCircle,
  sidebarPanel,
  terminal,
  gitDiff,
  expand,
  eye,
  shieldAlert,
  brain,
  share,
  activity,
  messageCircle,
  copy,
  quote,
  settings,
  pin,
  pause,
  archive,
  eyeOff,
  image,
  atSign,
  slashSquare,
  cornerDownLeft,
  leaf,
}

/// Crisp 24x24 linear stroke icon painter (zero Emoji, zero third-party SVG deps).
class BfLinearIcon extends StatelessWidget {
  const BfLinearIcon(
    this.kind, {
    super.key,
    this.size = 18,
    this.color,
    this.strokeWidth = 1.65,
  });

  final BfIconKind kind;
  final double size;
  final Color? color;
  final double strokeWidth;

  @override
  Widget build(BuildContext context) {
    final Color resolved = color ??
        IconTheme.of(context).color ??
        Theme.of(context).colorScheme.onSurface;
    return SizedBox(
      width: size,
      height: size,
      child: CustomPaint(
        painter: _BfLinearIconPainter(
          kind: kind,
          color: resolved,
          strokeWidth: strokeWidth,
        ),
      ),
    );
  }
}

class _BfLinearIconPainter extends CustomPainter {
  const _BfLinearIconPainter({
    required this.kind,
    required this.color,
    required this.strokeWidth,
  });

  final BfIconKind kind;
  final Color color;
  final double strokeWidth;

  @override
  void paint(Canvas canvas, Size size) {
    final double s = size.width / 24.0;
    final Paint paint = Paint()
      ..color = color
      ..style = PaintingStyle.stroke
      ..strokeWidth = strokeWidth * s
      ..strokeCap = StrokeCap.round
      ..strokeJoin = StrokeJoin.round
      ..isAntiAlias = true;

    switch (kind) {
      case BfIconKind.home:
        final Path roof = Path()
          ..moveTo(3.0 * s, 10.5 * s)
          ..lineTo(12.0 * s, 3.0 * s)
          ..lineTo(21.0 * s, 10.5 * s);
        canvas.drawPath(roof, paint);
        final Path house = Path()
          ..moveTo(5.0 * s, 9.5 * s)
          ..lineTo(5.0 * s, 19.0 * s)
          ..quadraticBezierTo(5.0 * s, 20.5 * s, 6.5 * s, 20.5 * s)
          ..lineTo(17.5 * s, 20.5 * s)
          ..quadraticBezierTo(19.0 * s, 20.5 * s, 19.0 * s, 19.0 * s)
          ..lineTo(19.0 * s, 9.5 * s);
        canvas.drawPath(house, paint);
      case BfIconKind.bot:
        canvas.drawLine(Offset(12.0 * s, 8.0 * s), Offset(12.0 * s, 4.0 * s), paint);
        canvas.drawLine(Offset(8.0 * s, 4.0 * s), Offset(12.0 * s, 4.0 * s), paint);
        canvas.drawRRect(
          RRect.fromRectAndRadius(
            Rect.fromLTWH(4.0 * s, 8.0 * s, 16.0 * s, 12.0 * s),
            Radius.circular(2.4 * s),
          ),
          paint,
        );
        canvas.drawLine(Offset(2.0 * s, 14.0 * s), Offset(4.0 * s, 14.0 * s), paint);
        canvas.drawLine(Offset(20.0 * s, 14.0 * s), Offset(22.0 * s, 14.0 * s), paint);
        canvas.drawLine(Offset(9.0 * s, 13.0 * s), Offset(9.0 * s, 15.0 * s), paint);
        canvas.drawLine(Offset(15.0 * s, 13.0 * s), Offset(15.0 * s, 15.0 * s), paint);
      case BfIconKind.folder:
        final Path folder = Path()
          ..moveTo(3.5 * s, 7.2 * s)
          ..quadraticBezierTo(3.5 * s, 5.0 * s, 5.7 * s, 5.0 * s)
          ..lineTo(9.6 * s, 5.0 * s)
          ..lineTo(11.6 * s, 7.4 * s)
          ..lineTo(18.3 * s, 7.4 * s)
          ..quadraticBezierTo(20.5 * s, 7.4 * s, 20.5 * s, 9.6 * s)
          ..lineTo(20.5 * s, 17.0 * s)
          ..quadraticBezierTo(20.5 * s, 19.2 * s, 18.3 * s, 19.2 * s)
          ..lineTo(5.7 * s, 19.2 * s)
          ..quadraticBezierTo(3.5 * s, 19.2 * s, 3.5 * s, 17.0 * s)
          ..close();
        canvas.drawPath(folder, paint);
      case BfIconKind.menu:
        canvas.drawLine(Offset(4.0 * s, 9.0 * s), Offset(20.0 * s, 9.0 * s), paint);
        canvas.drawLine(Offset(4.0 * s, 15.0 * s), Offset(16.0 * s, 15.0 * s), paint);
      case BfIconKind.bell:
        final Path dome = Path()
          ..moveTo(18.0 * s, 8.5 * s)
          ..arcToPoint(
            Offset(6.0 * s, 8.5 * s),
            radius: Radius.circular(6.0 * s),
            clockwise: false,
          )
          ..cubicTo(6.0 * s, 15.0 * s, 3.0 * s, 17.0 * s, 3.0 * s, 17.0 * s)
          ..lineTo(21.0 * s, 17.0 * s)
          ..cubicTo(21.0 * s, 17.0 * s, 18.0 * s, 15.0 * s, 18.0 * s, 8.5 * s);
        canvas.drawPath(dome, paint);
        canvas.drawArc(
          Rect.fromLTWH(10.0 * s, 18.5 * s, 4.0 * s, 3.0 * s),
          0.2,
          2.7,
          false,
          paint,
        );
      case BfIconKind.plus:
        canvas.drawLine(Offset(12 * s, 5 * s), Offset(12 * s, 19 * s), paint);
        canvas.drawLine(Offset(5 * s, 12 * s), Offset(19 * s, 12 * s), paint);
      case BfIconKind.search:
        canvas.drawCircle(Offset(11 * s, 11 * s), 7.2 * s, paint);
        canvas.drawLine(Offset(16.3 * s, 16.3 * s), Offset(20.8 * s, 20.8 * s), paint);
      case BfIconKind.close:
        canvas.drawLine(Offset(18.0 * s, 6.0 * s), Offset(6.0 * s, 18.0 * s), paint);
        canvas.drawLine(Offset(6.0 * s, 6.0 * s), Offset(18.0 * s, 18.0 * s), paint);
      case BfIconKind.check:
        // Lucide `Check` (`M20 6 9 17l-5-5`).
        final Path tick = Path()
          ..moveTo(4.0 * s, 12.0 * s)
          ..lineTo(9.0 * s, 17.0 * s)
          ..lineTo(20.0 * s, 6.0 * s);
        canvas.drawPath(tick, paint);
      case BfIconKind.chevronLeft:
        final Path p = Path()
          ..moveTo(15 * s, 6 * s)
          ..lineTo(9 * s, 12 * s)
          ..lineTo(15 * s, 18 * s);
        canvas.drawPath(p, paint);
      case BfIconKind.chevronRight:
        final Path p = Path()
          ..moveTo(9 * s, 6 * s)
          ..lineTo(15 * s, 12 * s)
          ..lineTo(9 * s, 18 * s);
        canvas.drawPath(p, paint);
      case BfIconKind.chevronDown:
        final Path p = Path()
          ..moveTo(6 * s, 9 * s)
          ..lineTo(12 * s, 15 * s)
          ..lineTo(18 * s, 9 * s);
        canvas.drawPath(p, paint);
      case BfIconKind.arrowUp:
        canvas.drawLine(Offset(12.0 * s, 19.0 * s), Offset(12.0 * s, 5.5 * s), paint);
        final Path head = Path()
          ..moveTo(6.0 * s, 11.5 * s)
          ..lineTo(12.0 * s, 5.5 * s)
          ..lineTo(18.0 * s, 11.5 * s);
        canvas.drawPath(head, paint);
      case BfIconKind.arrowLeft:
        canvas.drawLine(Offset(19.0 * s, 12.0 * s), Offset(5.5 * s, 12.0 * s), paint);
        final Path head = Path()
          ..moveTo(11.5 * s, 18.0 * s)
          ..lineTo(5.5 * s, 12.0 * s)
          ..lineTo(11.5 * s, 6.0 * s);
        canvas.drawPath(head, paint);
      case BfIconKind.layers:
        // Lucide `Layers` (1:1 match with Desktop `icon-paths.ts`).
        final Path top = Path()
          ..moveTo(12.0 * s, 2.3 * s)
          ..lineTo(2.4 * s, 6.9 * s)
          ..lineTo(12.0 * s, 11.5 * s)
          ..lineTo(21.6 * s, 6.9 * s)
          ..close();
        canvas.drawPath(top, paint);
        canvas.drawPath(
          Path()
            ..moveTo(2.4 * s, 12.0 * s)
            ..lineTo(12.0 * s, 16.5 * s)
            ..lineTo(21.6 * s, 12.0 * s),
          paint,
        );
        canvas.drawPath(
          Path()
            ..moveTo(2.4 * s, 17.0 * s)
            ..lineTo(12.0 * s, 21.5 * s)
            ..lineTo(21.6 * s, 17.0 * s),
          paint,
        );
      case BfIconKind.qrCode:
        for (final Rect r in <Rect>[
          Rect.fromLTWH(3.5 * s, 3.5 * s, 6.5 * s, 6.5 * s),
          Rect.fromLTWH(14.0 * s, 3.5 * s, 6.5 * s, 6.5 * s),
          Rect.fromLTWH(3.5 * s, 14.0 * s, 6.5 * s, 6.5 * s),
        ]) {
          canvas.drawRRect(
            RRect.fromRectAndRadius(r, Radius.circular(1.2 * s)),
            paint,
          );
        }
        canvas.drawLine(Offset(14.0 * s, 14.0 * s), Offset(17.5 * s, 14.0 * s), paint);
        canvas.drawLine(Offset(20.5 * s, 14.0 * s), Offset(20.5 * s, 20.5 * s), paint);
        canvas.drawLine(Offset(14.0 * s, 20.5 * s), Offset(18.0 * s, 20.5 * s), paint);
      case BfIconKind.devices:
        canvas.drawRRect(
          RRect.fromRectAndRadius(
            Rect.fromLTWH(2.5 * s, 4.0 * s, 14.5 * s, 11.5 * s),
            Radius.circular(2.0 * s),
          ),
          paint,
        );
        canvas.drawLine(Offset(9.75 * s, 15.5 * s), Offset(9.75 * s, 19.5 * s), paint);
        canvas.drawLine(Offset(7.2 * s, 19.5 * s), Offset(12.2 * s, 19.5 * s), paint);
        canvas.drawRRect(
          RRect.fromRectAndRadius(
            Rect.fromLTWH(14.5 * s, 9.0 * s, 7.0 * s, 11.0 * s),
            Radius.circular(1.5 * s),
          ),
          paint,
        );
      case BfIconKind.remoteScreen:
        canvas.drawRRect(
          RRect.fromRectAndRadius(
            Rect.fromLTWH(3.0 * s, 3.5 * s, 18.0 * s, 13.0 * s),
            Radius.circular(2.0 * s),
          ),
          paint,
        );
        canvas.drawLine(Offset(12.0 * s, 16.5 * s), Offset(12.0 * s, 20.0 * s), paint);
        canvas.drawLine(Offset(8.5 * s, 20.0 * s), Offset(15.5 * s, 20.0 * s), paint);
      case BfIconKind.clock:
        canvas.drawCircle(Offset(12.0 * s, 12.0 * s), 9.2 * s, paint);
        canvas.drawLine(Offset(12.0 * s, 6.5 * s), Offset(12.0 * s, 12.0 * s), paint);
        canvas.drawLine(Offset(12.0 * s, 12.0 * s), Offset(16.0 * s, 14.0 * s), paint);
      case BfIconKind.lock:
        canvas.drawRRect(
          RRect.fromRectAndRadius(
            Rect.fromLTWH(5.0 * s, 11.0 * s, 14.0 * s, 9.5 * s),
            Radius.circular(2.0 * s),
          ),
          paint,
        );
        canvas.drawPath(
          Path()
            ..moveTo(8.0 * s, 11.0 * s)
            ..lineTo(8.0 * s, 7.5 * s)
            ..arcToPoint(
              Offset(16.0 * s, 7.5 * s),
              radius: Radius.circular(4.0 * s),
              clockwise: true,
            )
            ..lineTo(16.0 * s, 11.0 * s),
          paint,
        );
      case BfIconKind.barChart:
        canvas.drawLine(Offset(6.0 * s, 20.0 * s), Offset(6.0 * s, 14.0 * s), paint);
        canvas.drawLine(Offset(12.0 * s, 20.0 * s), Offset(12.0 * s, 4.5 * s), paint);
        canvas.drawLine(Offset(18.0 * s, 20.0 * s), Offset(18.0 * s, 10.0 * s), paint);
      case BfIconKind.pieChart:
        canvas.drawArc(
          Rect.fromCircle(center: Offset(12.0 * s, 12.0 * s), radius: 8.8 * s),
          0.35,
          4.5,
          false,
          paint,
        );
        canvas.drawPath(
          Path()
            ..moveTo(12.0 * s, 3.2 * s)
            ..lineTo(12.0 * s, 12.0 * s)
            ..lineTo(20.8 * s, 12.0 * s)
            ..arcToPoint(
              Offset(12.0 * s, 3.2 * s),
              radius: Radius.circular(8.8 * s),
              clockwise: false,
            ),
          paint,
        );
      case BfIconKind.users:
        // Lucide `Users` (1:1 match with Desktop `icon-paths.ts`).
        canvas.drawCircle(Offset(9.0 * s, 7.0 * s), 3.8 * s, paint);
        canvas.drawPath(
          Path()
            ..moveTo(2.0 * s, 21.0 * s)
            ..lineTo(2.0 * s, 19.0 * s)
            ..cubicTo(2.0 * s, 16.79 * s, 3.79 * s, 15.0 * s, 6.0 * s, 15.0 * s)
            ..lineTo(12.0 * s, 15.0 * s)
            ..cubicTo(14.21 * s, 15.0 * s, 16.0 * s, 16.79 * s, 16.0 * s, 19.0 * s)
            ..lineTo(16.0 * s, 21.0 * s),
          paint,
        );
        canvas.drawArc(
          Rect.fromCircle(center: Offset(15.2 * s, 7.0 * s), radius: 3.8 * s),
          -1.25,
          2.5,
          false,
          paint,
        );
        canvas.drawPath(
          Path()
            ..moveTo(19.0 * s, 15.13 * s)
            ..cubicTo(20.8 * s, 15.6 * s, 22.0 * s, 17.15 * s, 22.0 * s, 19.0 * s)
            ..lineTo(22.0 * s, 21.0 * s),
          paint,
        );
      case BfIconKind.list:
        canvas.drawLine(Offset(8.0 * s, 6.0 * s), Offset(20.5 * s, 6.0 * s), paint);
        canvas.drawLine(Offset(8.0 * s, 12.0 * s), Offset(20.5 * s, 12.0 * s), paint);
        canvas.drawLine(Offset(8.0 * s, 18.0 * s), Offset(20.5 * s, 18.0 * s), paint);
        canvas.drawCircle(Offset(4.0 * s, 6.0 * s), 0.9 * s, paint);
        canvas.drawCircle(Offset(4.0 * s, 12.0 * s), 0.9 * s, paint);
        canvas.drawCircle(Offset(4.0 * s, 18.0 * s), 0.9 * s, paint);
      case BfIconKind.more:
        final Paint dot = Paint()
          ..color = color
          ..style = PaintingStyle.fill;
        canvas.drawCircle(Offset(5.5 * s, 12.0 * s), 1.5 * s, dot);
        canvas.drawCircle(Offset(12.0 * s, 12.0 * s), 1.5 * s, dot);
        canvas.drawCircle(Offset(18.5 * s, 12.0 * s), 1.5 * s, dot);
      case BfIconKind.paperclip:
        canvas.drawPath(
          Path()
            ..moveTo(16.5 * s, 6.5 * s)
            ..lineTo(8.5 * s, 14.5 * s)
            ..arcToPoint(
              Offset(11.3 * s, 17.3 * s),
              radius: Radius.circular(2.0 * s),
              clockwise: false,
            )
            ..lineTo(19.0 * s, 9.6 * s)
            ..arcToPoint(
              Offset(13.4 * s, 4.0 * s),
              radius: Radius.circular(4.0 * s),
              clockwise: false,
            )
            ..lineTo(5.7 * s, 11.7 * s)
            ..arcToPoint(
              Offset(14.1 * s, 20.1 * s),
              radius: Radius.circular(6.0 * s),
              clockwise: false,
            )
            ..lineTo(20.0 * s, 14.2 * s),
          paint,
        );
      case BfIconKind.mic:
        canvas.drawRRect(
          RRect.fromRectAndRadius(
            Rect.fromLTWH(9.0 * s, 3.0 * s, 6.0 * s, 11.0 * s),
            Radius.circular(3.0 * s),
          ),
          paint,
        );
        canvas.drawArc(
          Rect.fromLTWH(5.5 * s, 8.0 * s, 13.0 * s, 9.5 * s),
          0.0,
          math.pi,
          false,
          paint,
        );
        canvas.drawLine(Offset(12.0 * s, 17.5 * s), Offset(12.0 * s, 21.0 * s), paint);
      case BfIconKind.sliders:
        canvas.drawLine(Offset(4.0 * s, 7.0 * s), Offset(20.0 * s, 7.0 * s), paint);
        canvas.drawLine(Offset(4.0 * s, 12.0 * s), Offset(20.0 * s, 12.0 * s), paint);
        canvas.drawLine(Offset(4.0 * s, 17.0 * s), Offset(20.0 * s, 17.0 * s), paint);
        canvas.drawCircle(Offset(9.0 * s, 7.0 * s), 2.0 * s, paint);
        canvas.drawCircle(Offset(15.0 * s, 12.0 * s), 2.0 * s, paint);
        canvas.drawCircle(Offset(10.0 * s, 17.0 * s), 2.0 * s, paint);
      case BfIconKind.stop:
        canvas.drawRRect(
          RRect.fromRectAndRadius(
            Rect.fromLTWH(6.5 * s, 6.5 * s, 11.0 * s, 11.0 * s),
            Radius.circular(2.2 * s),
          ),
          Paint()
            ..color = color
            ..style = PaintingStyle.fill,
        );
      case BfIconKind.sun:
        canvas.drawCircle(Offset(12 * s, 12 * s), 4.0 * s, paint);
        for (int i = 0; i < 8; i++) {
          final double a = i * math.pi / 4.0;
          canvas.drawLine(
            Offset((12 + 7.2 * math.cos(a)) * s, (12 + 7.2 * math.sin(a)) * s),
            Offset((12 + 9.4 * math.cos(a)) * s, (12 + 9.4 * math.sin(a)) * s),
            paint,
          );
        }
      case BfIconKind.moon:
        canvas.drawPath(
          Path()
            ..moveTo(20.0 * s, 13.2 * s)
            ..arcToPoint(
              Offset(10.8 * s, 4.0 * s),
              radius: Radius.circular(8.4 * s),
              clockwise: true,
              largeArc: true,
            )
            ..arcToPoint(
              Offset(20.0 * s, 13.2 * s),
              radius: Radius.circular(6.6 * s),
              clockwise: false,
            ),
          paint,
        );
      case BfIconKind.globe:
        canvas.drawCircle(Offset(12 * s, 12 * s), 9.0 * s, paint);
        canvas.drawLine(Offset(3.0 * s, 12 * s), Offset(21.0 * s, 12 * s), paint);
        canvas.drawOval(
          Rect.fromCenter(center: Offset(12 * s, 12 * s), width: 8.5 * s, height: 18.0 * s),
          paint,
        );
      case BfIconKind.zap:
        canvas.drawPath(
          Path()
            ..moveTo(13.0 * s, 2.5 * s)
            ..lineTo(4.0 * s, 13.5 * s)
            ..lineTo(12.0 * s, 13.5 * s)
            ..lineTo(11.0 * s, 21.5 * s)
            ..lineTo(20.0 * s, 10.5 * s)
            ..lineTo(12.0 * s, 10.5 * s)
            ..close(),
          paint,
        );
      case BfIconKind.cpu:
        canvas.drawRRect(
          RRect.fromRectAndRadius(
            Rect.fromLTWH(4.5 * s, 4.5 * s, 15.0 * s, 15.0 * s),
            Radius.circular(2.0 * s),
          ),
          paint,
        );
        canvas.drawRRect(
          RRect.fromRectAndRadius(
            Rect.fromLTWH(8.5 * s, 8.5 * s, 7.0 * s, 7.0 * s),
            Radius.circular(1.0 * s),
          ),
          paint,
        );
        canvas.drawLine(Offset(9.5 * s, 2.0 * s), Offset(9.5 * s, 4.5 * s), paint);
        canvas.drawLine(Offset(14.5 * s, 2.0 * s), Offset(14.5 * s, 4.5 * s), paint);
        canvas.drawLine(Offset(9.5 * s, 19.5 * s), Offset(9.5 * s, 22.0 * s), paint);
        canvas.drawLine(Offset(14.5 * s, 19.5 * s), Offset(14.5 * s, 22.0 * s), paint);
        canvas.drawLine(Offset(2.0 * s, 9.5 * s), Offset(4.5 * s, 9.5 * s), paint);
        canvas.drawLine(Offset(2.0 * s, 14.5 * s), Offset(4.5 * s, 14.5 * s), paint);
        canvas.drawLine(Offset(19.5 * s, 9.5 * s), Offset(22.0 * s, 9.5 * s), paint);
        canvas.drawLine(Offset(19.5 * s, 14.5 * s), Offset(22.0 * s, 14.5 * s), paint);
      case BfIconKind.alertCircle:
        canvas.drawCircle(Offset(12 * s, 12 * s), 9.5 * s, paint);
        canvas.drawLine(Offset(12 * s, 8 * s), Offset(12 * s, 12.5 * s), paint);
        canvas.drawCircle(
          Offset(12 * s, 16.0 * s),
          1.0 * s,
          Paint()
            ..color = color
            ..style = PaintingStyle.fill,
        );
      case BfIconKind.sidebarPanel:
        canvas.drawRRect(
          RRect.fromRectAndRadius(
            Rect.fromLTWH(3.5 * s, 4.5 * s, 17.0 * s, 15.0 * s),
            Radius.circular(2.5 * s),
          ),
          paint,
        );
        canvas.drawLine(Offset(9.5 * s, 4.5 * s), Offset(9.5 * s, 19.5 * s), paint);
      case BfIconKind.terminal:
        canvas.drawPath(
          Path()
            ..moveTo(4.5 * s, 17.0 * s)
            ..lineTo(10.0 * s, 11.5 * s)
            ..lineTo(4.5 * s, 6.0 * s),
          paint,
        );
        canvas.drawLine(Offset(12.0 * s, 18.0 * s), Offset(19.5 * s, 18.0 * s), paint);
      case BfIconKind.gitDiff:
        canvas.drawCircle(Offset(6.5 * s, 6.5 * s), 2.3 * s, paint);
        canvas.drawCircle(Offset(17.5 * s, 17.5 * s), 2.3 * s, paint);
        canvas.drawLine(Offset(6.5 * s, 8.8 * s), Offset(6.5 * s, 19.5 * s), paint);
        canvas.drawPath(
          Path()
            ..moveTo(13.0 * s, 6.5 * s)
            ..lineTo(16.0 * s, 6.5 * s)
            ..quadraticBezierTo(17.5 * s, 6.5 * s, 17.5 * s, 8.0 * s)
            ..lineTo(17.5 * s, 15.2 * s),
          paint,
        );
      case BfIconKind.expand:
        canvas.drawLine(Offset(14.5 * s, 9.5 * s), Offset(19.5 * s, 4.5 * s), paint);
        canvas.drawPath(
          Path()
            ..moveTo(15.0 * s, 4.5 * s)
            ..lineTo(19.5 * s, 4.5 * s)
            ..lineTo(19.5 * s, 9.0 * s),
          paint,
        );
        canvas.drawLine(Offset(9.5 * s, 14.5 * s), Offset(4.5 * s, 19.5 * s), paint);
        canvas.drawPath(
          Path()
            ..moveTo(9.0 * s, 19.5 * s)
            ..lineTo(4.5 * s, 19.5 * s)
            ..lineTo(4.5 * s, 15.0 * s),
          paint,
        );
      case BfIconKind.eye:
        final Path eyeOutline = Path()
          ..moveTo(2.2 * s, 12.0 * s)
          ..cubicTo(5.2 * s, 6.2 * s, 9.0 * s, 5.2 * s, 12.0 * s, 5.2 * s)
          ..cubicTo(15.0 * s, 5.2 * s, 18.8 * s, 6.2 * s, 21.8 * s, 12.0 * s)
          ..cubicTo(18.8 * s, 17.8 * s, 15.0 * s, 18.8 * s, 12.0 * s, 18.8 * s)
          ..cubicTo(9.0 * s, 18.8 * s, 5.2 * s, 17.8 * s, 2.2 * s, 12.0 * s)
          ..close();
        canvas.drawPath(eyeOutline, paint);
        canvas.drawCircle(Offset(12.0 * s, 12.0 * s), 3.0 * s, paint);
      case BfIconKind.shieldAlert:
        final Path alertShield = Path()
          ..moveTo(12 * s, 21.5 * s)
          ..cubicTo(12 * s, 21.5 * s, 20 * s, 17.5 * s, 20 * s, 11.5 * s)
          ..lineTo(20 * s, 5.2 * s)
          ..lineTo(12 * s, 2.5 * s)
          ..lineTo(4 * s, 5.2 * s)
          ..lineTo(4 * s, 11.5 * s)
          ..cubicTo(4 * s, 17.5 * s, 12 * s, 21.5 * s, 12 * s, 21.5 * s)
          ..close();
        canvas.drawPath(alertShield, paint);
        canvas.drawLine(Offset(12 * s, 8.2 * s), Offset(12 * s, 12.6 * s), paint);
        canvas.drawLine(Offset(12 * s, 15.8 * s), Offset(12.01 * s, 15.8 * s), paint);
      case BfIconKind.brain:
        // Left & right symmetric brain hemispheres with central fissure.
        final Path leftLobe = Path()
          ..moveTo(12 * s, 5.5 * s)
          ..cubicTo(11.8 * s, 3.6 * s, 9.2 * s, 3.2 * s, 8.2 * s, 4.8 * s)
          ..cubicTo(6.2 * s, 4.8 * s, 4.8 * s, 6.6 * s, 5.4 * s, 8.6 * s)
          ..cubicTo(3.6 * s, 9.4 * s, 3.4 * s, 12.2 * s, 5.0 * s, 13.6 * s)
          ..cubicTo(4.4 * s, 15.6 * s, 5.8 * s, 17.8 * s, 8.0 * s, 17.8 * s)
          ..cubicTo(8.8 * s, 19.6 * s, 11.8 * s, 19.6 * s, 12 * s, 17.6 * s);
        final Path rightLobe = Path()
          ..moveTo(12 * s, 5.5 * s)
          ..cubicTo(12.2 * s, 3.6 * s, 14.8 * s, 3.2 * s, 15.8 * s, 4.8 * s)
          ..cubicTo(17.8 * s, 4.8 * s, 19.2 * s, 6.6 * s, 18.6 * s, 8.6 * s)
          ..cubicTo(20.4 * s, 9.4 * s, 20.6 * s, 12.2 * s, 19.0 * s, 13.6 * s)
          ..cubicTo(19.6 * s, 15.6 * s, 18.2 * s, 17.8 * s, 16.0 * s, 17.8 * s)
          ..cubicTo(15.2 * s, 19.6 * s, 12.2 * s, 19.6 * s, 12 * s, 17.6 * s);
        canvas.drawPath(leftLobe, paint);
        canvas.drawPath(rightLobe, paint);
        canvas.drawLine(Offset(12 * s, 5.5 * s), Offset(12 * s, 17.6 * s), paint);
        canvas.drawArc(
          Rect.fromCenter(center: Offset(8.6 * s, 10.2 * s), width: 3.2 * s, height: 2.6 * s),
          0.3,
          2.5,
          false,
          paint,
        );
        canvas.drawArc(
          Rect.fromCenter(center: Offset(15.4 * s, 10.2 * s), width: 3.2 * s, height: 2.6 * s),
          0.3,
          2.5,
          false,
          paint,
        );
      case BfIconKind.share:
        canvas.drawLine(Offset(12.0 * s, 15.0 * s), Offset(12.0 * s, 3.5 * s), paint);
        canvas.drawPath(
          Path()
            ..moveTo(7.5 * s, 8.0 * s)
            ..lineTo(12.0 * s, 3.5 * s)
            ..lineTo(16.5 * s, 8.0 * s),
          paint,
        );
        canvas.drawPath(
          Path()
            ..moveTo(5.0 * s, 12.0 * s)
            ..lineTo(5.0 * s, 18.5 * s)
            ..quadraticBezierTo(5.0 * s, 20.5 * s, 7.0 * s, 20.5 * s)
            ..lineTo(17.0 * s, 20.5 * s)
            ..quadraticBezierTo(19.0 * s, 20.5 * s, 19.0 * s, 18.5 * s)
            ..lineTo(19.0 * s, 12.0 * s),
          paint,
        );
      case BfIconKind.activity:
        canvas.drawPath(
          Path()
            ..moveTo(2.5 * s, 12.0 * s)
            ..lineTo(6.5 * s, 12.0 * s)
            ..lineTo(9.5 * s, 4.5 * s)
            ..lineTo(14.5 * s, 19.5 * s)
            ..lineTo(17.5 * s, 12.0 * s)
            ..lineTo(21.5 * s, 12.0 * s),
          paint,
        );
      case BfIconKind.messageCircle:
        canvas.drawPath(
          Path()
            ..moveTo(20.5 * s, 11.5 * s)
            ..cubicTo(20.5 * s, 16.2 * s, 16.7 * s, 20.0 * s, 12.0 * s, 20.0 * s)
            ..cubicTo(10.5 * s, 20.0 * s, 9.1 * s, 19.6 * s, 7.9 * s, 18.9 * s)
            ..lineTo(3.5 * s, 20.5 * s)
            ..lineTo(5.0 * s, 16.2 * s)
            ..cubicTo(4.0 * s, 14.9 * s, 3.5 * s, 13.3 * s, 3.5 * s, 11.5 * s)
            ..cubicTo(3.5 * s, 6.8 * s, 7.3 * s, 3.0 * s, 12.0 * s, 3.0 * s)
            ..cubicTo(16.7 * s, 3.0 * s, 20.5 * s, 6.8 * s, 20.5 * s, 11.5 * s)
            ..close(),
          paint,
        );
      case BfIconKind.shield:
      case BfIconKind.pencil:
      case BfIconKind.refresh:
      case BfIconKind.trash:
      case BfIconKind.sparkles:
      case BfIconKind.copy:
      case BfIconKind.quote:
      case BfIconKind.settings:
      case BfIconKind.pin:
      case BfIconKind.pause:
      case BfIconKind.archive:
      case BfIconKind.eyeOff:
      case BfIconKind.image:
      case BfIconKind.atSign:
      case BfIconKind.slashSquare:
      case BfIconKind.cornerDownLeft:
      case BfIconKind.leaf:
        paintExtraBfLinearIcon(canvas, s, paint, kind);
    }
  }

  @override
  bool shouldRepaint(covariant _BfLinearIconPainter oldDelegate) =>
      oldDelegate.kind != kind ||
      oldDelegate.color != color ||
      oldDelegate.strokeWidth != strokeWidth;
}

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../theme/bf_linear_icons.dart';

/// Pure vector linear icons matching Desktop `icon-paths.ts` (24x24 viewBox,
/// zero Emoji, zero SVG `<text>`), unified over [BfLinearIcon]:
/// - [PortableCpuIcon]: rounded-corner compute chip.
/// - [PortableAlertCircleIcon]: circular alert warning icon.
/// - [PortableZapIcon]: lightning engine/harness badge icon.
class PortableCpuIcon extends StatelessWidget {
  const PortableCpuIcon({
    super.key,
    this.size = 18,
    this.color,
    this.strokeWidth = 1.8,
  });

  final double size;
  final Color? color;
  final double strokeWidth;

  @override
  Widget build(BuildContext context) {
    return BfLinearIcon(
      BfIconKind.cpu,
      size: size,
      color: color,
      strokeWidth: strokeWidth,
    );
  }
}

/// Linear circular alert warning icon aligned with Desktop `alert-circle`.
class PortableAlertCircleIcon extends StatelessWidget {
  const PortableAlertCircleIcon({
    super.key,
    this.size = 18,
    this.color,
    this.strokeWidth = 1.9,
  });

  final double size;
  final Color? color;
  final double strokeWidth;

  @override
  Widget build(BuildContext context) {
    final Color resolved =
        color ?? IconTheme.of(context).color ?? Theme.of(context).colorScheme.error;
    return BfLinearIcon(
      BfIconKind.alertCircle,
      size: size,
      color: resolved,
      strokeWidth: strokeWidth,
    );
  }
}

/// Linear lightning engine/harness icon aligned with Desktop `zap`.
class PortableZapIcon extends StatelessWidget {
  const PortableZapIcon({
    super.key,
    this.size = 14,
    this.color,
    this.strokeWidth = 1.9,
  });

  final double size;
  final Color? color;
  final double strokeWidth;

  @override
  Widget build(BuildContext context) {
    final Color resolved =
        color ?? IconTheme.of(context).color ?? Theme.of(context).colorScheme.primary;
    return BfLinearIcon(
      BfIconKind.zap,
      size: size,
      color: resolved,
      strokeWidth: strokeWidth,
    );
  }
}

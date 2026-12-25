import 'dart:math' as math;

import 'package:flutter/foundation.dart' show ValueListenable;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import 'voice_wave_painter.dart';

/// Immutable frame snapshot emitted by [VoiceRecordButton]'s existing single
/// `Ticker` to drive [VoiceCapsuleGlowPainter] with zero widget rebuilds (`BF-699`).
class VoiceGlowFrame {
  const VoiceGlowFrame({
    required this.phase,
    this.ringAngleRad = 0.0,
    this.envelope = 0.0,
    this.warnCountdown = false,
  });

  static const VoiceGlowFrame idle = VoiceGlowFrame(
    phase: VoiceVisualPhase.idle,
  );

  final VoiceVisualPhase phase;
  final double ringAngleRad;
  final double envelope;
  final bool warnCountdown;

  bool get isActive => phase != VoiceVisualPhase.idle;

  @override
  bool operator ==(Object other) =>
      identical(this, other) ||
      (other is VoiceGlowFrame &&
          other.phase == phase &&
          other.ringAngleRad == ringAngleRad &&
          other.envelope == envelope &&
          other.warnCountdown == warnCountdown);

  @override
  int get hashCode =>
      Object.hash(phase, ringAngleRad, envelope, warnCountdown);
}

/// Zero-rebuild, zero-backdrop-blur, 3-layer conic `SweepGradient` border
/// painter matching Desktop `BF-541` (`composer-bar.css`) 1:1 (`BF-699`).
///
/// Early-returns with 0 canvas draw calls whenever `frame.phase == idle`.
class VoiceCapsuleGlowPainter extends CustomPainter {
  VoiceCapsuleGlowPainter({
    required this.glowListenable,
    required this.borderRadius,
    required this.isDark,
  }) : super(repaint: glowListenable);

  final ValueListenable<VoiceGlowFrame> glowListenable;
  final double borderRadius;
  final bool isDark;

  static List<Color> paletteFor(VoiceGlowFrame frame) {
    if (frame.warnCountdown) {
      return const <Color>[
        Color(0xFFF59E0B),
        Color(0xFFFBBF24),
        Color(0xFFF97316),
        Color(0xFFF59E0B),
      ];
    }
    return switch (frame.phase) {
      VoiceVisualPhase.speaking => <Color>[
          const Color(0xFF6366F1).withValues(alpha: 0.28),
          const Color(0xFF38BDF8),
          const Color(0xFFF472B6),
          const Color(0xFFFB7185),
          const Color(0xFF818CF8),
          const Color(0xFF6366F1).withValues(alpha: 0.28),
        ],
      VoiceVisualPhase.transcribing => <Color>[
          const Color(0xFF3B82F6).withValues(alpha: 0.20),
          const Color(0xFF93C5FD),
          const Color(0xFF3B82F6),
          const Color(0xFFBFDBFE).withValues(alpha: 0.28),
          const Color(0xFF60A5FA),
          const Color(0xFF3B82F6).withValues(alpha: 0.20),
        ],
      VoiceVisualPhase.listening || VoiceVisualPhase.idle => <Color>[
          const Color(0xFF3B82F6).withValues(alpha: 0.18),
          const Color(0xFF38BDF8),
          const Color(0xFF6366F1),
          const Color(0xFF3B82F6).withValues(alpha: 0.14),
          const Color(0xFF38BDF8),
          const Color(0xFF3B82F6).withValues(alpha: 0.18),
        ],
    };
  }

  static List<Color> _scaleAlpha(List<Color> colors, double factor) => <Color>[
        for (final Color c in colors)
          c.withValues(alpha: (c.a * factor).clamp(0.0, 1.0)),
      ];

  @override
  void paint(Canvas canvas, Size size) {
    final VoiceGlowFrame frame = glowListenable.value;
    if (frame.phase == VoiceVisualPhase.idle || size.isEmpty) {
      return;
    }

    final Rect rect = Offset.zero & size;
    final double radius = math.min(borderRadius, size.height / 2.0);
    final RRect rrect = RRect.fromRectAndRadius(
      rect,
      Radius.circular(radius),
    ).deflate(0.85);
    final bool speaking = frame.phase == VoiceVisualPhase.speaking;
    final bool transcribing = frame.phase == VoiceVisualPhase.transcribing;
    final double env = frame.envelope.clamp(0.0, 1.0);
    final List<Color> baseColors = paletteFor(frame);

    // Layer 1: translucent outer aura stroke (0 offscreen blur pass -> instant 60fps).
    final double haloAlpha =
        isDark ? (0.28 + env * 0.14) : (0.18 + env * 0.10);
    final Paint haloPaint = Paint()
      ..style = PaintingStyle.stroke
      ..strokeWidth = speaking ? 4.2 : 3.2
      ..shader = SweepGradient(
        colors: _scaleAlpha(baseColors, haloAlpha),
        transform: GradientRotation(frame.ringAngleRad),
      ).createShader(rect);
    canvas.drawRRect(rrect, haloPaint);

    // Layer 2: crisp primary conic stroke.
    final Paint strokePaint = Paint()
      ..style = PaintingStyle.stroke
      ..strokeWidth = speaking ? 1.9 : 1.65
      ..shader = SweepGradient(
        colors: baseColors,
        transform: GradientRotation(frame.ringAngleRad),
      ).createShader(rect);
    canvas.drawRRect(rrect, strokePaint);

    // Layer 3: counter-rotating layered shimmer on speaking & transcribing.
    if (speaking || transcribing) {
      final double shimmerAlpha = isDark ? 0.42 : 0.32;
      final Paint shimmerPaint = Paint()
        ..style = PaintingStyle.stroke
        ..strokeWidth = 1.05
        ..shader = SweepGradient(
          colors: _scaleAlpha(baseColors, shimmerAlpha),
          transform: GradientRotation(-frame.ringAngleRad * 0.65),
        ).createShader(rect);
      canvas.drawRRect(rrect, shimmerPaint);
    }
  }

  @override
  bool shouldRepaint(covariant VoiceCapsuleGlowPainter oldDelegate) =>
      oldDelegate.glowListenable != glowListenable ||
      oldDelegate.borderRadius != borderRadius ||
      oldDelegate.isDark != isDark;
}

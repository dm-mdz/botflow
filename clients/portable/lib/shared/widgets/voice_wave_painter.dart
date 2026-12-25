import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

/// Visual phase of the circular voice composer button (1:1 Desktop `VoiceVisualPhase`).
enum VoiceVisualPhase { idle, listening, speaking, transcribing }

/// Pure-Dart 5-bar waveform envelope engine ported 1:1 from Desktop `voice-wave-meter.ts`.
class VoiceWaveMeterState {
  static const List<double> idleBars = <double>[0.16, 0.19, 0.22, 0.19, 0.16];
  static const List<double> barWeights = <double>[0.54, 0.84, 1.0, 0.84, 0.54];
  static const List<double> barOpacities = <double>[0.72, 0.88, 1.0, 0.88, 0.72];

  double _latestLevel = 0.0;
  double _env = 0.0;
  double _wavePhase = 0.0;
  double _ringAngleRad = 0.0;
  double _sparklePhase = 0.0;
  List<double> _bars = List<double>.of(idleBars);

  List<double> get bars => _bars;
  double get envelope => _env;
  double get ringAngleRad => _ringAngleRad;
  double get sparklePhase => _sparklePhase;

  void pushLevel(double normalizedLevel0to1) {
    _latestLevel = normalizedLevel0to1.isFinite
        ? normalizedLevel0to1.clamp(0.0, 1.0)
        : 0.0;
  }

  void reset() {
    _latestLevel = 0.0;
    _env = 0.0;
    _wavePhase = 0.0;
    _ringAngleRad = 0.0;
    _sparklePhase = 0.0;
    _bars = List<double>.of(idleBars);
  }

  /// Advances the 5-bar fluid envelope & ring rotation by [dtSeconds].
  void step(double dtSeconds, {required VoiceVisualPhase phase}) {
    final double dt = dtSeconds.clamp(0.004, 0.05);
    if (phase == VoiceVisualPhase.transcribing) {
      // 0.9s per revolution matching Desktop `bf-voice-ring-svg`.
      _ringAngleRad =
          (_ringAngleRad + (dt * 2.0 * math.pi / 0.9)) % (2.0 * math.pi);
      return;
    }
    if (phase == VoiceVisualPhase.idle) {
      reset();
      return;
    }

    final double target = math.pow(_latestLevel.clamp(0.0, 1.0), 0.85).toDouble();
    final double attack = 1.0 - math.exp(-dt * 22.0);
    final double release = 1.0 - math.exp(-dt * 9.5);
    _env += (target - _env) * (target > _env ? attack : release);
    if (_env < 0.002) {
      _env = 0.0;
    }

    _wavePhase += dt * (3.2 + _env * 6.8);

    // 4.2s/rev listening, 1.9s/rev speaking (1:1 Desktop `composer-voice-btn.css`).
    final double ringPeriodSec =
        phase == VoiceVisualPhase.speaking ? 1.9 : 4.2;
    _ringAngleRad =
        (_ringAngleRad + (dt * 2.0 * math.pi / ringPeriodSec)) % (2.0 * math.pi);
    _sparklePhase =
        (_sparklePhase + (dt * 2.0 * math.pi / 1.5)) % (2.0 * math.pi);

    final List<double> next = List<double>.filled(5, 0.16);
    for (int idx = 0; idx < 5; idx += 1) {
      final double w = barWeights[idx];
      final double wave = 0.5 + 0.5 * math.sin(_wavePhase - idx * 0.82);
      final double harmonic =
          0.5 + 0.5 * math.sin(_wavePhase * 1.65 - idx * 1.35 + 0.7);
      final double activeAmp = _env * w * (0.48 + 0.38 * wave + 0.14 * harmonic);
      final double idleRipple = (0.14 + 0.11 * wave) * (0.72 + 0.28 * w);
      next[idx] = (idleRipple + activeAmp * 0.92).clamp(0.1, 1.0);
    }
    _bars = next;
  }
}

/// Paints the circular Desktop-parity rotating gradient ring, subtle radial halo,
/// and speaking sparkle dots (`composer-voice-btn.css` listening / speaking states).
class VoiceRingOverlayPainter extends CustomPainter {
  const VoiceRingOverlayPainter({
    required this.speaking,
    required this.warnCountdown,
    this.ringAngleRad = 0.0,
    this.sparklePhase = 0.0,
    this.meter,
    super.repaint,
  });

  final bool speaking;
  final bool warnCountdown;
  final double ringAngleRad;
  final double sparklePhase;
  final VoiceWaveMeterState? meter;

  static const List<Color> _listeningRingColors = <Color>[
    Color(0x2E3B82F6),
    Color(0xFF38BDF8),
    Color(0xFF6366F1),
    Color(0x293B82F6),
    Color(0xFF3B82F6),
    Color(0x2E3B82F6),
  ];

  static const List<Color> _speakingRingColors = <Color>[
    Color(0x426366F1),
    Color(0xFF38BDF8),
    Color(0xFFF472B6),
    Color(0xFFFB7185),
    Color(0xFF818CF8),
    Color(0x426366F1),
  ];

  static const List<Color> _warnRingColors = <Color>[
    Color(0x44F59E0B),
    Color(0xFFFBBF24),
    Color(0xFFF97316),
    Color(0x44F59E0B),
    Color(0xFFF59E0B),
    Color(0x44F59E0B),
  ];

  @override
  void paint(Canvas canvas, Size size) {
    final Offset center = Offset(size.width / 2, size.height / 2);
    final double radius = (math.min(size.width, size.height) / 2) - 0.8;
    final Rect rect = Rect.fromCircle(center: center, radius: radius);

    final List<Color> colors = warnCountdown
        ? _warnRingColors
        : (speaking ? _speakingRingColors : _listeningRingColors);
    final List<double> stops = speaking
        ? const <double>[0.0, 0.18, 0.40, 0.60, 0.81, 1.0]
        : const <double>[0.0, 0.22, 0.44, 0.67, 0.86, 1.0];

    final double activeAngle = meter?.ringAngleRad ?? ringAngleRad;
    final double activeSparkle = meter?.sparklePhase ?? sparklePhase;
    final Paint ringPaint = Paint()
      ..style = PaintingStyle.stroke
      ..strokeWidth = speaking ? 1.75 : 1.55
      ..shader = SweepGradient(
        colors: colors,
        stops: stops,
        transform: GradientRotation(activeAngle),
      ).createShader(rect);

    canvas.drawCircle(center, radius, ringPaint);

    if (speaking && !warnCountdown) {
      final double pulse = 0.28 + 0.67 * (0.5 - 0.5 * math.cos(activeSparkle));
      final List<({double dx, double dy, double r, Color glow})> dots =
          <({double dx, double dy, double r, Color glow})>[
        (dx: 0.20, dy: 0.16, r: 1.7, glow: const Color(0xFF38BDF8)),
        (dx: 0.84, dy: 0.28, r: 1.9, glow: const Color(0xFFF472B6)),
        (dx: 0.74, dy: 0.84, r: 1.6, glow: const Color(0xFF818CF8)),
      ];
      for (final ({double dx, double dy, double r, Color glow}) dot in dots) {
        final Offset pos = Offset(size.width * dot.dx, size.height * dot.dy);
        final Paint glowPaint = Paint()
          ..color = dot.glow.withValues(alpha: (0.72 * pulse).clamp(0.0, 1.0));
        final Paint corePaint = Paint()
          ..color = Colors.white.withValues(alpha: (0.94 * pulse).clamp(0.0, 1.0));
        canvas.drawCircle(pos, dot.r, glowPaint);
        canvas.drawCircle(pos, dot.r * 0.55, corePaint);
      }
    }
  }

  @override
  bool shouldRepaint(covariant VoiceRingOverlayPainter oldDelegate) =>
      oldDelegate.speaking != speaking ||
      oldDelegate.warnCountdown != warnCountdown ||
      oldDelegate.meter != meter ||
      (meter == null &&
          (oldDelegate.ringAngleRad != ringAngleRad ||
              oldDelegate.sparklePhase != sparklePhase));
}

/// Paints the 5-bar fluid waveform (1:1 Desktop `VoiceWaveBars.svelte` mode="wave").
class VoiceWaveBarsPainter extends CustomPainter {
  const VoiceWaveBarsPainter({
    this.bars = VoiceWaveMeterState.idleBars,
    required this.speaking,
    this.meter,
    super.repaint,
  });

  final List<double> bars;
  final bool speaking;
  final VoiceWaveMeterState? meter;

  static const List<double> _barXNorm = <double>[
    2.2 / 18.0,
    5.6 / 18.0,
    9.0 / 18.0,
    12.4 / 18.0,
    15.8 / 18.0,
  ];

  static const List<Color> _listeningBarColors = <Color>[
    Color(0xFF38BDF8),
    Color(0xFF3B82F6),
    Color(0xFF6366F1),
    Color(0xFF3B82F6),
    Color(0xFF38BDF8),
  ];

  static const List<Color> _speakingBarColors = <Color>[
    Color(0xFF38BDF8),
    Color(0xFF818CF8),
    Color(0xFFF472B6),
    Color(0xFFFB7185),
    Color(0xFF818CF8),
  ];

  @override
  void paint(Canvas canvas, Size size) {
    final double midY = size.height / 2.0;
    final double scaleY = size.height / 18.0;
    final double strokeW = (1.85 * (size.width / 18.0)).clamp(1.5, 2.4);
    final List<Color> colors =
        speaking ? _speakingBarColors : _listeningBarColors;

    final List<double> liveBars = meter?.bars ?? bars;
    for (int idx = 0; idx < 5; idx += 1) {
      final double val = idx < liveBars.length
          ? liveBars[idx]
          : VoiceWaveMeterState.idleBars[idx];
      final double half = math.max(0.55, val * 6.0) * scaleY;
      final double x = size.width * _barXNorm[idx];
      final Paint paint = Paint()
        ..color = colors[idx].withValues(
          alpha: VoiceWaveMeterState.barOpacities[idx],
        )
        ..strokeWidth = strokeW
        ..strokeCap = StrokeCap.round;
      canvas.drawLine(
        Offset(x, midY - half),
        Offset(x, midY + half),
        paint,
      );
    }
  }

  @override
  bool shouldRepaint(covariant VoiceWaveBarsPainter oldDelegate) =>
      oldDelegate.speaking != speaking ||
      oldDelegate.meter != meter ||
      (meter == null && oldDelegate.bars != bars);
}

/// Paints the crisp rotating arc ring while ASR transcription is in flight
/// (1:1 Desktop `VoiceWaveBars.svelte` mode="ring").
class VoiceTranscribingRingPainter extends CustomPainter {
  const VoiceTranscribingRingPainter({
    required this.color,
    this.angleRad = 0.0,
    this.meter,
    super.repaint,
  });

  final Color color;
  final double angleRad;
  final VoiceWaveMeterState? meter;

  @override
  void paint(Canvas canvas, Size size) {
    final Offset center = Offset(size.width / 2, size.height / 2);
    final double radius = math.min(size.width, size.height) * (6.0 / 18.0);
    final double strokeW = 1.8 * (size.width / 16.0);

    final Paint trackPaint = Paint()
      ..color = color.withValues(alpha: 0.22)
      ..style = PaintingStyle.stroke
      ..strokeWidth = strokeW;
    canvas.drawCircle(center, radius, trackPaint);

    final Paint arcPaint = Paint()
      ..color = color
      ..style = PaintingStyle.stroke
      ..strokeWidth = strokeW
      ..strokeCap = StrokeCap.round;
    canvas.drawArc(
      Rect.fromCircle(center: center, radius: radius),
      meter?.ringAngleRad ?? angleRad,
      math.pi * 1.15,
      false,
      arcPaint,
    );
  }

  @override
  bool shouldRepaint(covariant VoiceTranscribingRingPainter oldDelegate) =>
      oldDelegate.color != color ||
      oldDelegate.meter != meter ||
      (meter == null && oldDelegate.angleRad != angleRad);
}

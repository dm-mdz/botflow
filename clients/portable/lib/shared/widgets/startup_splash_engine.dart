import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/workspace_models.dart';
import 'portal_slit_primitives.dart';

export 'portal_slit_primitives.dart';

/// Dressed plush visual descriptor for a BF-090 splash actor (`b0..b6.webp` or live team Bot).
class SplashSpriteSpec {
  const SplashSpriteSpec({
    required this.label,
    required this.fallbackColor,
    this.assetPath,
    this.avatarJson = '',
    this.isManager = false,
  });

  final String label;
  final Color fallbackColor;
  final String? assetPath;
  final String avatarJson;
  final bool isManager;

  /// Original 7-character dressed plush cast (`b0.webp..b6.webp`).
  static const List<SplashSpriteSpec> defaultSpecs = <SplashSpriteSpec>[
    SplashSpriteSpec(
      label: 'splash_b0',
      fallbackColor: Color(0xFF3A82F6),
      assetPath: 'assets/splash/b0.webp',
    ),
    SplashSpriteSpec(
      label: 'splash_b1',
      fallbackColor: Color(0xFFF2762B),
      assetPath: 'assets/splash/b1.webp',
    ),
    SplashSpriteSpec(
      label: 'splash_b2',
      fallbackColor: Color(0xFFB648F0),
      assetPath: 'assets/splash/b2.webp',
    ),
    SplashSpriteSpec(
      label: 'splash_b3',
      fallbackColor: Color(0xFF74C13C),
      assetPath: 'assets/splash/b3.webp',
    ),
    SplashSpriteSpec(
      label: 'splash_b4',
      fallbackColor: Color(0xFF18B8A4),
      assetPath: 'assets/splash/b4.webp',
    ),
    SplashSpriteSpec(
      label: 'splash_b5',
      fallbackColor: Color(0xFF36A8F0),
      assetPath: 'assets/splash/b5.webp',
    ),
    SplashSpriteSpec(
      label: 'splash_b6',
      fallbackColor: Color(0xFFF5BE24),
      assetPath: 'assets/splash/b6.webp',
    ),
  ];

  static List<SplashSpriteSpec> resolveCast(List<BotItem> teamBots) {
    if (teamBots.isEmpty) {
      return defaultSpecs;
    }
    final List<SplashSpriteSpec> out = <SplashSpriteSpec>[];
    int idx = 0;
    for (final BotItem bot in teamBots.take(7)) {
      out.add(
        SplashSpriteSpec(
          label: bot.name.isNotEmpty ? bot.name : 'team_$idx',
          fallbackColor: Color(bot.accentColorValue),
          assetPath: defaultSpecs[idx % defaultSpecs.length].assetPath,
          avatarJson: bot.avatarJson.trim(),
          isManager: bot.isManager,
        ),
      );
      idx++;
    }
    return out;
  }
}

/// Mutable state of one animated plushie on the BF-090 splash stage.
class SplashBotActor {
  SplashBotActor({
    required this.id,
    required this.sprite,
    required this.phase,
  });

  final int id;
  final SplashSpriteSpec sprite;
  final double phase;

  double x = 0.0;
  double up = 0.0;
  double sx = 1.0;
  double sy = 1.0;
  double rot = 0.0;
  PortalSide? clip;

  bool get isStill => up == 0.0 && sx == 1.0 && clip == null;
}

/// Pure-Dart 1:1 port of the original BF-090 `boot.js` portal-queue splash engine.
/// Driven deterministically by `advance(dtMs)` with zero `Timer` allocations.
class PortalSplashEngine {
  PortalSplashEngine({
    required this.reduceMotion,
    List<SplashSpriteSpec>? sprites,
  }) : _sprites = (sprites != null && sprites.isNotEmpty)
            ? List<SplashSpriteSpec>.unmodifiable(sprites)
            : SplashSpriteSpec.defaultSpecs;

  static const int maxQueue = 3;
  static const Duration exitDuration = Duration(milliseconds: 240);

  final bool reduceMotion;
  List<SplashSpriteSpec> _sprites;
  PortalSplashGeometry _geometry =
      const PortalSplashGeometry(width: 390.0, height: 844.0);
  bool _started = false;

  final PortalTweenTimeline _timeline = PortalTweenTimeline();
  double leftPortal = 0.0;
  double rightPortal = 0.0;
  double fade = 1.0;
  bool alive = true;
  bool exiting = false;
  bool completed = false;

  int _order = 0;
  final List<SplashBotActor> bots = <SplashBotActor>[];
  final List<SplashBotActor> queue = <SplashBotActor>[];

  // Telemetry for deterministic unit/widget verification.
  int emergedCount = 0;
  int departedCount = 0;
  bool leftPortalEverOpened = false;
  bool rightPortalEverOpened = false;

  double get clockMs => _timeline.clockMs;
  PortalSplashGeometry get geometry => _geometry;
  bool get hasStarted => _started;
  bool get hasActiveAnimation =>
      _started && !completed && (!reduceMotion || exiting);
  List<SplashSpriteSpec> get sprites => _sprites;

  static double easeOut(double t) => PortalEasing.easeOut(t);
  static double easeInOut(double t) => PortalEasing.easeInOut(t);
  static double easeBack(double t) => PortalEasing.easeBack(t);
  static double easeLinear(double t) => PortalEasing.easeLinear(t);
  static double easeIn(double t) => PortalEasing.easeIn(t);
  static double lerp(double a, double b, double t) => PortalEasing.lerp(a, b, t);

  void updateSprites(List<SplashSpriteSpec> next) {
    if (next.isEmpty) {
      return;
    }
    _sprites = List<SplashSpriteSpec>.unmodifiable(next);
  }

  void updateViewport(Size size) {
    if (size.width <= 0 || size.height <= 0) {
      return;
    }
    final bool changed = (size.width - _geometry.width).abs() > 0.5 ||
        (size.height - _geometry.height).abs() > 0.5;
    _geometry = PortalSplashGeometry(width: size.width, height: size.height);
    if (!_started) {
      start();
      return;
    }
    if (changed) {
      for (int i = 0; i < queue.length; i++) {
        if (queue[i].isStill) {
          queue[i].x = _geometry.slotX(i);
        }
      }
    }
  }

  void start() {
    if (_started || exiting) {
      return;
    }
    _started = true;
    if (reduceMotion) {
      for (int i = 0; i < maxQueue; i++) {
        final SplashBotActor b = _newBot();
        b.x = _geometry.slotX(i);
        queue.add(b);
      }
    } else {
      _runLoop();
    }
  }

  /// Crisp <=240ms exit collapse when `StartupSplashOverlay.visible` turns `false`.
  void triggerExit() {
    if (exiting || completed) {
      return;
    }
    if (!_started) {
      exiting = true;
      alive = false;
      fade = 0.0;
      leftPortal = 0.0;
      rightPortal = 0.0;
      completed = true;
      _timeline.clear();
      return;
    }
    exiting = true;
    alive = false;
    _timeline.clear();

    final double exitMs = exitDuration.inMilliseconds.toDouble();
    final double startLeft = leftPortal;
    final double startRight = rightPortal;
    final double s = _geometry.botSize;
    final List<SplashBotActor> snapshot = List<SplashBotActor>.from(bots);
    final List<double> startUp = snapshot.map((SplashBotActor b) => b.up).toList();

    _addTween(
      exitMs,
      (double t) {
        final double closeK = easeIn(t);
        leftPortal = (startLeft * (1.0 - closeK)).clamp(0.0, 2.0);
        rightPortal = (startRight * (1.0 - closeK)).clamp(0.0, 2.0);
        fade = (1.0 - easeIn(t)).clamp(0.0, 1.0);
        if (!reduceMotion) {
          final double hopK = math.sin(math.pi * t);
          for (int i = 0; i < snapshot.length; i++) {
            final SplashBotActor b = snapshot[i];
            b.up = startUp[i] + hopK * s * 0.24;
            b.sx = (1.0 - hopK * 0.16) * (1.0 - closeK * 0.25);
            b.sy = (1.0 + hopK * 0.18) * (1.0 - closeK * 0.25);
          }
        }
      },
      easing: easeLinear,
      isExit: true,
      onComplete: () {
        leftPortal = 0.0;
        rightPortal = 0.0;
        fade = 0.0;
        completed = true;
        _timeline.clear();
      },
    );
  }

  void advance(double rawDtMs) {
    if (completed || !_started) {
      return;
    }
    _timeline.advance(rawDtMs, isStopped: () => completed);
  }

  double breathFor(SplashBotActor bot) {
    if (!bot.isStill || reduceMotion || exiting) {
      return 0.0;
    }
    return math.sin(clockMs / 520.0 + bot.phase) * 0.018;
  }

  SplashBotActor _newBot() {
    final SplashSpriteSpec sprite = _sprites[_order % _sprites.length];
    final double phase = (_order * 1.6180339887) % 6.0;
    final SplashBotActor actor =
        SplashBotActor(id: _order, sprite: sprite, phase: phase);
    _order++;
    bots.add(actor);
    return actor;
  }

  void _addTween(
    double ms,
    void Function(double t) onUpdate, {
    PortalEasingFn easing = PortalEasing.easeOut,
    VoidCallback? onComplete,
    SplashBotActor? ownerBot,
    bool isExit = false,
  }) =>
      _timeline.add(
        ms,
        onUpdate,
        easing: easing,
        onComplete: onComplete,
        ownerTag: ownerBot,
        isExit: isExit,
      );

  void _wait(double ms, {required VoidCallback onDone, SplashBotActor? ownerBot}) =>
      _timeline.wait(ms, onDone: onDone, ownerTag: ownerBot);

  void _openPortal(PortalSide side, {VoidCallback? onDone}) {
    if (side == PortalSide.left) {
      leftPortalEverOpened = true;
    } else {
      rightPortalEverOpened = true;
    }
    _addTween(
      260.0,
      (double t) {
        final double v = easeBack(t);
        if (side == PortalSide.left) {
          leftPortal = v;
        } else {
          rightPortal = v;
        }
      },
      onComplete: onDone,
    );
  }

  void _closePortal(PortalSide side, {VoidCallback? onDone}) {
    _addTween(
      220.0,
      (double t) {
        final double v = (1.0 - easeIn(t)).clamp(0.0, 1.0);
        if (side == PortalSide.left) {
          leftPortal = v;
        } else {
          rightPortal = v;
        }
      },
      onComplete: onDone,
    );
  }

  void _hop(
    SplashBotActor b,
    double toX,
    double h,
    double ms, {
    VoidCallback? onDone,
  }) {
    final double from = b.x;
    final double s = _geometry.botSize;
    _addTween(
      90.0,
      (double t) {
        b.sx = lerp(1.0, 1.14, t);
        b.sy = lerp(1.0, 0.86, t);
      },
      ownerBot: b,
      onComplete: () {
        _addTween(
          ms,
          (double t) {
            final double st = math.sin(math.pi * t);
            b.x = lerp(from, toX, easeInOut(t));
            b.up = st * h * s / 100.0;
            final double settleT = math.min(1.0, t * 3.0);
            b.sx = lerp(1.14, 1.0, settleT) - st * 0.08;
            b.sy = lerp(0.86, 1.0, settleT) + st * 0.10;
            b.rot = (toX > from ? 1.0 : -1.0) * st * 0.08;
          },
          easing: easeLinear,
          ownerBot: b,
          onComplete: () {
            b.up = 0.0;
            b.rot = 0.0;
            _addTween(
              150.0,
              (double t) {
                final double k = math.sin(math.pi * t);
                b.sx = 1.0 + k * 0.16;
                b.sy = 1.0 - k * 0.14;
              },
              ownerBot: b,
              onComplete: () {
                b.sx = 1.0;
                b.sy = 1.0;
                onDone?.call();
              },
            );
          },
        );
      },
    );
  }

  void _jostle(SplashBotActor b, {VoidCallback? onDone}) {
    _addTween(
      320.0,
      (double t) {
        final double k = math.sin(math.pi * t) * (1.0 - t * 0.4);
        b.rot = k * 0.12;
        b.sx = 1.0 - k * 0.10;
        b.sy = 1.0 + k * 0.08;
      },
      ownerBot: b,
      onComplete: () {
        b.rot = 0.0;
        b.sx = 1.0;
        b.sy = 1.0;
        onDone?.call();
      },
    );
  }

  void _emerge(SplashBotActor b, {required VoidCallback onDone}) {
    final double s = _geometry.botSize;
    final double x0 = _geometry.portalX(PortalSide.left) - s * 0.62;
    final double x1 = _geometry.portalX(PortalSide.left) + s * 0.58;
    b.clip = PortalSide.left;
    b.x = x0;

    _openPortal(
      PortalSide.left,
      onDone: () {
        _addTween(
          460.0,
          (double t) {
            b.x = lerp(x0, x1, easeInOut(t));
            final double k = math.sin(math.pi * math.min(1.0, t * 1.15));
            b.sx = 1.0 - k * 0.32;
            b.sy = 1.0 + k * 0.16;
          },
          easing: easeLinear,
          ownerBot: b,
          onComplete: () {
            b.clip = null;
            _closePortal(PortalSide.left);
            _addTween(
              260.0,
              (double t) {
                final double k = math.sin(math.pi * t) * (1.0 - t);
                b.sx = 1.0 + k * 0.22;
                b.sy = 1.0 - k * 0.18;
                b.up = math.sin(math.pi * t) * s * 0.12;
              },
              ownerBot: b,
              onComplete: () {
                b.sx = 1.0;
                b.sy = 1.0;
                b.up = 0.0;
                emergedCount++;
                onDone();
              },
            );
          },
        );
      },
    );
  }

  void _leave(SplashBotActor b, {required VoidCallback onDone}) {
    final double s = _geometry.botSize;
    int pending = 2;

    void onApproachReady() {
      pending--;
      if (pending != 0) {
        return;
      }
      b.clip = PortalSide.right;
      final double x0 = b.x;
      final double x1 = _geometry.portalX(PortalSide.right) + s * 0.66;
      _addTween(
        420.0,
        (double t) {
          b.x = lerp(x0, x1, easeIn(t) * 0.4 + t * 0.6);
          final double k = math.sin(math.pi * math.min(1.0, t * 1.2));
          b.sx = 1.0 - k * 0.34;
          b.sy = 1.0 + k * 0.16;
        },
        easing: easeLinear,
        ownerBot: b,
        onComplete: () {
          _closePortal(
            PortalSide.right,
            onDone: () {
              bots.remove(b);
              departedCount++;
              onDone();
            },
          );
        },
      );
    }

    _openPortal(PortalSide.right, onDone: onApproachReady);
    _hop(
      b,
      _geometry.portalX(PortalSide.right) - s * 0.6,
      26.0,
      360.0,
      onDone: onApproachReady,
    );
  }

  void _runLoop() {
    if (!alive) {
      return;
    }
    final SplashBotActor b = _newBot();
    _emerge(
      b,
      onDone: () {
        if (!alive) {
          return;
        }
        int pendingMoves = 0;
        void markMoveDone() {
          pendingMoves--;
          if (pendingMoves == 0 && alive) {
            _wait(350.0, onDone: _runLoop);
          }
        }

        SplashBotActor? departing;
        if (queue.length >= maxQueue) {
          departing = queue.removeLast();
        }
        final List<SplashBotActor> existing = List<SplashBotActor>.from(queue);
        queue.insert(0, b);
        final SplashBotActor? neighbor = queue.length > 1 ? queue[1] : null;

        pendingMoves = (departing != null ? 1 : 0) + existing.length + 1;
        if (departing != null) {
          _leave(departing, onDone: markMoveDone);
        }
        for (int i = 0; i < existing.length; i++) {
          final SplashBotActor q = existing[i];
          final double targetX = _geometry.slotX(i + 1);
          _wait(
            70.0 * i,
            ownerBot: q,
            onDone: () => _hop(q, targetX, 16.0, 330.0, onDone: markMoveDone),
          );
        }
        _hop(
          b,
          _geometry.slotX(0),
          30.0,
          400.0,
          onDone: () {
            if (neighbor != null) {
              _jostle(neighbor, onDone: markMoveDone);
            } else {
              markMoveDone();
            }
          },
        );
      },
    );
  }
}

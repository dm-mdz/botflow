import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/scheduler.dart';

import '../state/workspace_models.dart';
import '../theme/bf_theme_tokens.dart';
import 'plush_avatar.dart';
import 'startup_splash_engine.dart';

export 'startup_splash_engine.dart';

/// Restored signature BF-090 portal-queue blackhole launch splash overlay:
/// - Dressed plush Bots (`b0.webp..b6.webp` or live team Bots) queue horizontally
///   through left/right vertical semi-ellipse blackhole portals with squash-and-stretch
///   elastic physics, arc hops, and neighbor jostle.
/// - Zero-delay dismissal & zero idle burn: the instant [visible] flips to `false`,
///   pointer events pass through immediately, a crisp `<=240ms` exit collapse runs,
///   the Ticker stops, and the widget unmounts completely to `SizedBox.shrink()`.
class StartupSplashOverlay extends StatefulWidget {
  const StartupSplashOverlay({
    super.key,
    required this.visible,
    this.teamBots = const <BotItem>[],
  });

  static const Duration exitDuration = PortalSplashEngine.exitDuration;

  final bool visible;
  final List<BotItem> teamBots;

  @override
  State<StartupSplashOverlay> createState() => _StartupSplashOverlayState();
}

class _StartupSplashOverlayState extends State<StartupSplashOverlay>
    with SingleTickerProviderStateMixin {
  Ticker? _ticker;
  PortalSplashEngine? _engine;
  final ValueNotifier<int> _frameTick = ValueNotifier<int>(0);
  Duration? _lastElapsed;
  bool _mountedInTree = false;
  bool _precached = false;

  @override
  void initState() {
    super.initState();
    _mountedInTree = widget.visible;
    _ticker = createTicker(_onTick);
  }

  void _syncTicker(PortalSplashEngine? engine) {
    final bool shouldTick =
        _mountedInTree && engine != null && engine.hasActiveAnimation;
    if (shouldTick) {
      if (!(_ticker?.isActive ?? false)) {
        _lastElapsed = null;
        _ticker?.start();
      }
    } else if (_ticker?.isActive ?? false) {
      _ticker?.stop();
    }
  }

  void _ensureEngine(BuildContext context) {
    if (_engine != null) {
      return;
    }
    final bool reduceMotion =
        MediaQuery.maybeDisableAnimationsOf(context) ?? false;
    _engine = PortalSplashEngine(
      reduceMotion: reduceMotion,
      sprites: SplashSpriteSpec.resolveCast(widget.teamBots),
    );
    _lastElapsed = null;
  }

  @override
  void didChangeDependencies() {
    super.didChangeDependencies();
    if (!_mountedInTree) {
      return;
    }
    if (!_precached) {
      _precached = true;
      for (final SplashSpriteSpec spec in SplashSpriteSpec.defaultSpecs) {
        final String? path = spec.assetPath;
        if (path != null) {
          precacheImage(AssetImage(path), context).ignore();
        }
      }
    }
    _ensureEngine(context);
  }

  @override
  void didUpdateWidget(covariant StartupSplashOverlay oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (widget.visible && !oldWidget.visible) {
      _mountedInTree = true;
      final bool reduceMotion =
          MediaQuery.maybeDisableAnimationsOf(context) ?? false;
      _engine = PortalSplashEngine(
        reduceMotion: reduceMotion,
        sprites: SplashSpriteSpec.resolveCast(widget.teamBots),
      );
      _lastElapsed = null;
      _syncTicker(_engine);
    } else if (!widget.visible && oldWidget.visible) {
      final PortalSplashEngine? engine = _engine;
      if (engine == null || !engine.hasStarted || !_mountedInTree) {
        _ticker?.stop();
        engine?.triggerExit();
        _engine = null;
        _mountedInTree = false;
      } else {
        engine.triggerExit();
        if (engine.completed) {
          _ticker?.stop();
          _engine = null;
          _mountedInTree = false;
        } else {
          _syncTicker(engine);
        }
      }
    } else if (widget.visible &&
        !identical(widget.teamBots, oldWidget.teamBots) &&
        widget.teamBots.isNotEmpty) {
      _engine?.updateSprites(SplashSpriteSpec.resolveCast(widget.teamBots));
    }
  }

  void _onTick(Duration elapsed) {
    final PortalSplashEngine? engine = _engine;
    if (engine == null || !_mountedInTree || !mounted) {
      _ticker?.stop();
      return;
    }
    if (!engine.hasActiveAnimation) {
      _ticker?.stop();
      return;
    }
    final Duration? prev = _lastElapsed;
    _lastElapsed = elapsed;
    final double dtMs = prev == null
        ? 0.0
        : (elapsed - prev).inMicroseconds / 1000.0;

    engine.advance(dtMs);
    if (engine.completed) {
      _ticker?.stop();
      _engine = null;
      setState(() => _mountedInTree = false);
      return;
    }
    _frameTick.value++;
  }

  @override
  void dispose() {
    _ticker?.stop();
    _ticker?.dispose();
    _frameTick.dispose();
    super.dispose();
  }

  Matrix4 _buildActorMatrix({
    required SplashBotActor bot,
    required double groundY,
    required double botSize,
    required double breath,
  }) {
    final double sx = bot.sx * (1.0 - breath * 0.5);
    final double sy = bot.sy * (1.0 + breath);
    final double c = math.cos(bot.rot);
    final double sn = math.sin(bot.rot);
    final double a = c * sx;
    final double b = sn * sx;
    final double d = -sn * sy;
    final double e = c * sy;
    final double ox = -botSize * 0.5;
    final double oy = -botSize * 0.94;
    final double tx = bot.x + a * ox + d * oy;
    final double ty = (groundY - bot.up) + b * ox + e * oy;
    return Matrix4(
      a, b, 0.0, 0.0,
      d, e, 0.0, 0.0,
      0.0, 0.0, 1.0, 0.0,
      tx, ty, 0.0, 1.0,
    );
  }

  Widget _buildSpriteWidget(SplashSpriteSpec spec, double botSize) {
    if (spec.avatarJson.isNotEmpty && spec.avatarJson != '{}') {
      return PlushAvatar(
        accentColor: spec.fallbackColor,
        label: spec.label,
        avatarJson: spec.avatarJson,
        isManager: spec.isManager,
        size: botSize,
        showStatus: false,
        showProps: false,
      );
    }
    final String? path = spec.assetPath;
    if (path != null) {
      return Image.asset(
        path,
        width: botSize,
        height: botSize,
        fit: BoxFit.contain,
        filterQuality: FilterQuality.high,
        errorBuilder: (_, __, ___) => PlushAvatar(
          accentColor: spec.fallbackColor,
          label: spec.label,
          size: botSize,
          showStatus: false,
          showProps: false,
        ),
      );
    }
    return PlushAvatar(
      accentColor: spec.fallbackColor,
      label: spec.label,
      size: botSize,
      showStatus: false,
      showProps: false,
    );
  }

  Widget _maybeClipPortal({
    required PortalSide? clipSide,
    required PortalSplashGeometry geometry,
    required Widget child,
  }) {
    if (clipSide == null) {
      return child;
    }
    return ClipRect(
      clipper: PortalEdgeClipper(
        side: clipSide,
        portalX: geometry.portalX(clipSide),
      ),
      child: child,
    );
  }

  @override
  Widget build(BuildContext context) {
    if (!_mountedInTree) {
      return const SizedBox.shrink();
    }
    _ensureEngine(context);
    final PortalSplashEngine? engine = _engine;
    if (engine == null) {
      return const SizedBox.shrink();
    }

    final bool isDark = BfPalette.isDark(context);
    final PortalSplashPalette palette = PortalSplashPalette.of(isDark);

    return Positioned.fill(
      child: LayoutBuilder(
        builder: (BuildContext context, BoxConstraints constraints) {
          engine.updateViewport(
            Size(constraints.maxWidth, constraints.maxHeight),
          );
          _syncTicker(engine);
          return AnimatedBuilder(
            animation: _frameTick,
            builder: (BuildContext context, Widget? _) {
              final PortalSplashGeometry geom = engine.geometry;
              final double botSize = geom.botSize;
              final double groundY = geom.groundY;
              final double fontSize = geom.wordmarkFontSize;

              return IgnorePointer(
                ignoring: !widget.visible || engine.exiting,
                child: Opacity(
                  key: const Key('startup_splash_overlay'),
                  opacity: engine.fade.clamp(0.0, 1.0),
                  child: Material(
                    type: MaterialType.canvas,
                    color: palette.bg,
                    child: Stack(
                      clipBehavior: Clip.hardEdge,
                      children: <Widget>[
                        Positioned.fill(
                          child: CustomPaint(
                            key: const Key('startup_splash_stage_canvas'),
                            painter: _PortalSplashStagePainter(
                              geometry: geom,
                              palette: palette,
                              leftPortal: engine.leftPortal,
                              rightPortal: engine.rightPortal,
                              bots: engine.bots,
                            ),
                          ),
                        ),
                        for (final SplashBotActor bot in engine.bots)
                          Positioned.fill(
                            key: ValueKey<String>('startup_splash_bot_${bot.id}'),
                            child: _maybeClipPortal(
                              clipSide: bot.clip,
                              geometry: geom,
                              child: Align(
                                alignment: Alignment.topLeft,
                                child: Transform(
                                  alignment: Alignment.topLeft,
                                  transform: _buildActorMatrix(
                                    bot: bot,
                                    groundY: groundY,
                                    botSize: botSize,
                                    breath: engine.breathFor(bot),
                                  ),
                                  child: SizedBox(
                                    width: botSize,
                                    height: botSize,
                                    child: _buildSpriteWidget(
                                      bot.sprite,
                                      botSize,
                                    ),
                                  ),
                                ),
                              ),
                            ),
                          ),
                        Positioned(
                          left: 0,
                          right: 0,
                          top: geom.wordmarkBaselineY - fontSize,
                          child: IgnorePointer(
                            child: Center(
                              child: Opacity(
                                opacity: 0.5,
                                child: Text(
                                  'BotFlow',
                                  key: const Key('startup_splash_wordmark'),
                                  style: TextStyle(
                                    fontSize: fontSize,
                                    fontWeight: FontWeight.w600,
                                    color: palette.ink,
                                    height: 1.0,
                                    decoration: TextDecoration.none,
                                  ),
                                ),
                              ),
                            ),
                          ),
                        ),
                      ],
                    ),
                  ),
                ),
              );
            },
          );
        },
      ),
    );
  }
}

class _PortalSplashStagePainter extends CustomPainter {
  const _PortalSplashStagePainter({
    required this.geometry,
    required this.palette,
    required this.leftPortal,
    required this.rightPortal,
    required this.bots,
  });

  final PortalSplashGeometry geometry;
  final PortalSplashPalette palette;
  final double leftPortal;
  final double rightPortal;
  final List<SplashBotActor> bots;

  @override
  void paint(Canvas canvas, Size size) {
    _paintPortal(canvas, PortalSide.left, leftPortal);
    _paintPortal(canvas, PortalSide.right, rightPortal);

    final double s = geometry.botSize;
    final double groundY = geometry.groundY;
    for (final SplashBotActor b in bots) {
      if (b.clip != null) {
        continue;
      }
      final double alpha = 0.16 * math.max(0.0, 1.0 - b.up / (s * 0.8));
      if (alpha <= 0.002) {
        continue;
      }
      final double rx = s * 0.36 * (1.0 - math.min(0.5, b.up / s));
      final double ry = s * 0.06;
      final Paint shadowPaint = Paint()
        ..color = Colors.black.withValues(alpha: alpha.clamp(0.0, 1.0))
        ..style = PaintingStyle.fill;
      canvas.drawOval(
        Rect.fromCenter(
          center: Offset(b.x, groundY + 1.5),
          width: rx * 2.0,
          height: ry * 2.0,
        ),
        shadowPaint,
      );
    }
  }

  void _paintPortal(Canvas canvas, PortalSide side, double progress) {
    if (progress <= 0.01) {
      return;
    }
    final PortalSlit q = geometry.slit(side, progress);
    if (q.rx <= 0.1 || q.ry <= 0.1) {
      return;
    }
    paintPortalSlit(
      canvas,
      side: side,
      slit: q,
      holeColor: palette.hole,
      rimColor: palette.rim,
      rimStrokeWidth: 1.5,
    );
  }

  @override
  bool shouldRepaint(covariant _PortalSplashStagePainter oldDelegate) => true;
}

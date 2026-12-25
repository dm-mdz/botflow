import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/presence_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'plush_avatar.dart';
import 'portal_slit_primitives.dart';

class _PortalLeadSlide {
  const _PortalLeadSlide({
    required this.projId,
    required this.projName,
    required this.bot,
  });

  final int projId;
  final String projName;
  final BotItem bot;
}

/// Center Blackhole Portal master Bot switcher (`BF-619` + BF-090 portal physics):
/// - **0 idle burn**: all animations are strictly one-shot event-driven controllers
///   (zero periodic timers, zero continuous loops when untouched).
/// - **Blackhole Portal Squeeze-In / Squeeze-Out**: switching projects (via swipe or
///   top project selector) opens vertical blackhole edge slits and elastically squeezes
///   the outgoing Bot INTO the portal while the incoming Bot squeezes OUT of the opposite
///   portal with a Q-bouncy jelly settle.
/// - **Interactive Drag Feedback**: dragging horizontally applies live tidal stretch/tilt
///   and progressively opens the edge blackhole slit following finger movement.
/// - **Lively Tap & Long-Press**: tapping fires a damped jelly bounce + portal ring pulse.
class BlackholePortalWidget extends ConsumerStatefulWidget {
  const BlackholePortalWidget({
    super.key,
    required this.onTap,
    this.onLongPress,
    this.onSwipeProjectDelta,
    this.size = 46,
    this.active = false,
    this.showBorderRing = false,
  });

  final VoidCallback onTap;
  final VoidCallback? onLongPress;
  final ValueChanged<int>? onSwipeProjectDelta;
  final double size;
  final bool active;
  final bool showBorderRing;

  @override
  ConsumerState<BlackholePortalWidget> createState() =>
      _BlackholePortalWidgetState();
}

class _BlackholePortalWidgetState extends ConsumerState<BlackholePortalWidget>
    with TickerProviderStateMixin {
  late final AnimationController _portalCtrl;
  late final AnimationController _tapBounceCtrl;
  late final AnimationController _dragSnapCtrl;

  _PortalLeadSlide? _outgoingSlide;
  int _portalDirection = -1; // -1 = swipe left (exit left, enter right)
  int? _pendingSwipeDirection;
  double _dragDx = 0.0;
  double _dragProgress = 0.0;
  double _dragReleaseStart = 0.0;

  @override
  void initState() {
    super.initState();
    _portalCtrl = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 420),
    )..addStatusListener((AnimationStatus status) {
        if (status == AnimationStatus.completed && mounted) {
          setState(() => _outgoingSlide = null);
        }
      });
    _tapBounceCtrl = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 380),
    );
    _dragSnapCtrl = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 190),
    )..addListener(() {
        final double eased = Curves.easeOutBack.transform(_dragSnapCtrl.value);
        _dragProgress = _dragReleaseStart * (1.0 - eased);
      });
  }

  @override
  void dispose() {
    _portalCtrl.dispose();
    _tapBounceCtrl.dispose();
    _dragSnapCtrl.dispose();
    super.dispose();
  }

  static List<_PortalLeadSlide> _resolveLeadSlides(WorkspaceState ws) {
    final List<_PortalLeadSlide> slides = <_PortalLeadSlide>[];
    for (final ProjectItem proj in ws.projects) {
      if (proj.archived) {
        continue;
      }
      final List<BotItem> projBots = ws.bots
          .where((BotItem b) => b.projId == proj.id && !b.hidden)
          .toList();
      if (projBots.isEmpty) {
        continue;
      }
      BotItem? lead;
      for (final BotItem b in projBots) {
        if (b.id == proj.managerBotId) {
          lead = b;
          break;
        }
      }
      lead ??= projBots.firstWhere(
        (BotItem b) => b.isManager,
        orElse: () => projBots.first,
      );
      slides.add(
        _PortalLeadSlide(projId: proj.id, projName: proj.name, bot: lead),
      );
    }
    return slides;
  }

  static _PortalLeadSlide? _activeSlideFor(
    List<_PortalLeadSlide> slides,
    int selectedProjectId,
  ) {
    if (slides.isEmpty) {
      return null;
    }
    final int idx =
        slides.indexWhere((_PortalLeadSlide s) => s.projId == selectedProjectId);
    return slides[idx >= 0 ? idx : 0];
  }

  void _triggerPortalTransition({
    required _PortalLeadSlide outgoing,
    required int direction,
  }) {
    _dragSnapCtrl.stop();
    _dragDx = 0.0;
    _dragProgress = 0.0;
    _outgoingSlide = outgoing;
    _portalDirection = direction;
    _portalCtrl.forward(from: 0.0);
  }

  void _handleTap() {
    _tapBounceCtrl.forward(from: 0.0);
    widget.onTap();
  }

  void _handleLongPress() {
    _tapBounceCtrl.forward(from: 0.0);
    widget.onLongPress?.call();
  }

  void _snapDragBack() {
    _dragDx = 0.0;
    if (_dragProgress.abs() < 0.005) {
      _dragProgress = 0.0;
      return;
    }
    _dragReleaseStart = _dragProgress;
    _dragSnapCtrl.forward(from: 0.0);
  }

  void _handleSwipeEnd(DragEndDetails details, List<_PortalLeadSlide> slides) {
    final double velocity = details.primaryVelocity ?? 0.0;
    final double dx = _dragDx;
    _dragDx = 0.0;
    if (slides.length <= 1 || (dx.abs() < 24.0 && velocity.abs() < 260.0)) {
      _snapDragBack();
      return;
    }
    final bool swipeLeft = dx.abs() >= 24.0 ? dx < 0 : velocity < 0;
    final int delta = swipeLeft ? 1 : -1;
    final WorkspaceState ws = ref.read(workspaceProvider);
    final int curIdx = slides.indexWhere(
      (_PortalLeadSlide s) => s.projId == ws.selectedProjectId,
    );
    final int safeCur = curIdx >= 0 ? curIdx : 0;
    final int nextIdx = (safeCur + delta) % slides.length;
    _pendingSwipeDirection = swipeLeft ? -1 : 1;
    _dragProgress = 0.0;
    HapticFeedback.mediumImpact();
    ref.read(workspaceProvider.notifier).selectProject(slides[nextIdx].projId);
    widget.onSwipeProjectDelta?.call(delta);
  }

  Widget _buildSlideAvatar(_PortalLeadSlide? slide) {
    if (slide == null) {
      return PlushAvatar(
        key: const ValueKey<String>('portal_default'),
        accentColor: BfPalette.brandOrange,
        label: 'BotFlow',
        isManager: true,
        size: widget.size - 2,
      );
    }
    return Center(
      key: ValueKey<String>('portal_${slide.projId}_${slide.bot.id}'),
      child: PlushAvatar(
        accentColor: Color(slide.bot.accentColorValue),
        label: slide.bot.name,
        avatarJson: slide.bot.avatarJson,
        bot: slide.bot,
        isManager: slide.bot.isManager,
        size: widget.size - 2,
      ),
    );
  }

  Widget _buildAnimatedPortalLayer({
    required _PortalLeadSlide? activeSlide,
    required double boxSize,
    required bool isDark,
  }) {
    final bool portalActive = _portalCtrl.isAnimating && _outgoingSlide != null;
    final double pt = _portalCtrl.value;
    final double drag = _dragProgress;

    // 1. Compute left/right blackhole slit openings (0 when idle).
    double leftSlit = 0.0;
    double rightSlit = 0.0;
    if (portalActive) {
      final double exitOpen = PortalEasing.slitOpenEnvelope(
        (pt / 0.62).clamp(0.0, 1.0),
        0.30,
        0.72,
      );
      final double enterOpen = PortalEasing.slitOpenEnvelope(
        ((pt - 0.16) / 0.78).clamp(0.0, 1.0),
        0.28,
        0.72,
      );
      if (_portalDirection < 0) {
        leftSlit = exitOpen;
        rightSlit = enterOpen;
      } else {
        rightSlit = exitOpen;
        leftSlit = enterOpen;
      }
    } else if (drag.abs() > 0.01) {
      if (drag < 0) {
        leftSlit = (-drag).clamp(0.0, 1.0);
      } else {
        rightSlit = drag.clamp(0.0, 1.0);
      }
    }

    // 2. Tap jelly bounce & portal ring pulse.
    double tapSx = 1.0;
    double tapSy = 1.0;
    double tapDy = 0.0;
    double ringPulse = 0.0;
    if (_tapBounceCtrl.isAnimating) {
      final double tt = _tapBounceCtrl.value;
      final double damp = (1.0 - tt) * math.sin(tt * math.pi * 2.5);
      tapSx = 1.0 + 0.18 * damp;
      tapSy = 1.0 - 0.16 * damp;
      tapDy = -4.2 * (1.0 - tt) * math.sin(tt * math.pi).abs();
      ringPulse = tt;
    }

    // 3. Outgoing Bot squeezing INTO exit blackhole slit.
    Widget? outgoingWidget;
    if (portalActive && pt < 0.52) {
      final double u = (pt / 0.52).clamp(0.0, 1.0);
      final double exitSign = _portalDirection < 0 ? -1.0 : 1.0;
      final double tx = exitSign * boxSize * 0.86 * (u * u * 0.55 + u * 0.45);
      final double pinch = math.sin(math.pi * math.min(1.0, u * 1.15));
      final double sx = (1.0 - 0.38 * pinch).clamp(0.42, 1.2);
      final double sy = 1.0 + 0.22 * pinch;
      final double rot = exitSign * 0.14 * pinch;
      final double opacity =
          (1.0 - ((u - 0.62) / 0.38).clamp(0.0, 1.0)).clamp(0.0, 1.0);
      outgoingWidget = Opacity(
        opacity: opacity,
        child: Transform(
          alignment: Alignment.center,
          transform: Matrix4.identity()
            ..translateByDouble(tx, 0.0, 0.0, 1.0)
            ..rotateZ(rot)
            ..scaleByDouble(sx, sy, 1.0, 1.0),
          child: _buildSlideAvatar(_outgoingSlide),
        ),
      );
    }

    // 4. Incoming / resting Bot squeezing OUT of entry blackhole slit OR reacting to drag/tap.
    double tx = 0.0;
    double ty = tapDy;
    double sx = tapSx;
    double sy = tapSy;
    double rot = 0.0;
    double opacity = 1.0;

    if (portalActive) {
      final double u = ((pt - 0.24) / 0.76).clamp(0.0, 1.0);
      final double enterSign = _portalDirection < 0 ? 1.0 : -1.0;
      if (u <= 0.0) {
        opacity = 0.0;
        tx = enterSign * boxSize * 0.86;
      } else if (u < 0.56) {
        final double em = (u / 0.56).clamp(0.0, 1.0);
        tx = enterSign * boxSize * 0.86 * (1.0 - Curves.easeOutCubic.transform(em));
        final double sq = math.sin(math.pi * em);
        sx *= 1.0 - 0.34 * sq;
        sy *= 1.0 + 0.20 * sq;
        rot = -enterSign * 0.11 * sq;
        opacity = (em / 0.22).clamp(0.0, 1.0);
      } else {
        final double st = ((u - 0.56) / 0.44).clamp(0.0, 1.0);
        final double reb = math.sin(math.pi * st) * (1.0 - st * 0.35);
        sx *= 1.0 + 0.20 * reb;
        sy *= 1.0 - 0.16 * reb;
        ty += -3.2 * math.sin(math.pi * st);
      }
    } else if (drag.abs() > 0.005) {
      tx = drag * 12.0;
      sx *= 1.0 - drag.abs() * 0.18;
      sy *= 1.0 + drag.abs() * 0.12;
      rot = drag * 0.14;
    }

    final Widget incomingWidget = Opacity(
      opacity: opacity,
      child: Transform(
        key: const Key('blackhole_portal_motion_transform'),
        alignment: Alignment.center,
        transform: Matrix4.identity()
          ..translateByDouble(tx, ty, 0.0, 1.0)
          ..rotateZ(rot)
          ..scaleByDouble(sx, sy, 1.0, 1.0),
        child: _buildSlideAvatar(activeSlide),
      ),
    );

    return Stack(
      clipBehavior: Clip.none,
      alignment: Alignment.center,
      children: <Widget>[
        Positioned.fill(
          child: CustomPaint(
            key: const Key('blackhole_portal_slits'),
            painter: BlackholeEdgeSlitsPainter(
              leftSlit: leftSlit,
              rightSlit: rightSlit,
              ringPulse: ringPulse,
              isDark: isDark,
            ),
          ),
        ),
        ClipRect(
          key: const Key('blackhole_portal_hclip'),
          clipBehavior:
              (portalActive || drag.abs() > 0.005) ? Clip.hardEdge : Clip.none,
          clipper: const PortalHorizontalOnlyClipper(),
          child: SizedBox(
            width: boxSize,
            height: boxSize,
            child: Stack(
              clipBehavior: Clip.none,
              alignment: Alignment.center,
              children: <Widget>[
                if (outgoingWidget != null) outgoingWidget,
                incomingWidget,
              ],
            ),
          ),
        ),
      ],
    );
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);

    // Detect project switches from BOTH swipe and external top dropdown selector.
    ref.listen<WorkspaceState>(
      workspaceProvider,
      (WorkspaceState? prev, WorkspaceState next) {
        if (prev == null || prev.selectedProjectId == next.selectedProjectId) {
          return;
        }
        final List<_PortalLeadSlide> prevSlides = _resolveLeadSlides(prev);
        final List<_PortalLeadSlide> nextSlides = _resolveLeadSlides(next);
        final _PortalLeadSlide? prevSlide =
            _activeSlideFor(prevSlides, prev.selectedProjectId);
        final _PortalLeadSlide? nextSlide =
            _activeSlideFor(nextSlides, next.selectedProjectId);
        if (prevSlide == null ||
            nextSlide == null ||
            (prevSlide.projId == nextSlide.projId &&
                prevSlide.bot.id == nextSlide.bot.id)) {
          _pendingSwipeDirection = null;
          return;
        }
        final int prevIdx = prevSlides
            .indexWhere((_PortalLeadSlide s) => s.projId == prevSlide.projId);
        final int nextIdx = nextSlides
            .indexWhere((_PortalLeadSlide s) => s.projId == nextSlide.projId);
        final int dir = _pendingSwipeDirection ?? (nextIdx >= prevIdx ? -1 : 1);
        _pendingSwipeDirection = null;
        _triggerPortalTransition(outgoing: prevSlide, direction: dir);
      },
    );

    final WorkspaceState ws = ref.watch(workspaceProvider);
    final List<_PortalLeadSlide> slides = _resolveLeadSlides(ws);
    final int selectedIdx = slides.indexWhere(
      (_PortalLeadSlide s) => s.projId == ws.selectedProjectId,
    );
    final int activeIdx = selectedIdx >= 0 ? selectedIdx : 0;
    final _PortalLeadSlide? activeSlide =
        slides.isEmpty ? null : slides[activeIdx];
    final BotStatusDisplay? statusDisplay = activeSlide != null
        ? ref.watch(botStatusDisplayProvider(activeSlide.bot.id))
        : null;
    final String tooltipMsg = activeSlide == null
        ? 'BotFlow · 主控总览舞台'
        : '主控总览 · ${activeSlide.projName} · ${activeSlide.bot.name}（${statusDisplay?.status.label ?? '空闲'}）';

    final Color ringBorder = widget.active
        ? BfPalette.brandOrange
        : BfPalette.border(isDark);
    final double boxSize = widget.size + 2;

    return Tooltip(
      message: tooltipMsg,
      child: GestureDetector(
        key: const Key('blackhole_portal_carousel'),
        behavior: HitTestBehavior.opaque,
        onTap: _handleTap,
        onLongPress: _handleLongPress,
        onHorizontalDragStart: (_) {
          _dragSnapCtrl.stop();
          _dragDx = 0.0;
        },
        onHorizontalDragUpdate: (DragUpdateDetails d) {
          _dragDx += d.delta.dx;
          final double dampFactor = slides.length > 1 ? 42.0 : 72.0;
          final double nextP = (_dragDx / dampFactor).clamp(-1.0, 1.0);
          if ((nextP - _dragProgress).abs() > 0.004) {
            setState(() => _dragProgress = nextP);
          }
        },
        onHorizontalDragEnd: (DragEndDetails d) => _handleSwipeEnd(d, slides),
        onHorizontalDragCancel: _snapDragBack,
        child: SizedBox(
          width: widget.size + 4,
          height: widget.size + 4,
          child: Stack(
            clipBehavior: Clip.none,
            alignment: Alignment.center,
            children: <Widget>[
              if (widget.showBorderRing)
                Container(
                  width: boxSize,
                  height: boxSize,
                  decoration: BoxDecoration(
                    shape: BoxShape.circle,
                    color: widget.active
                        ? (isDark
                            ? const Color(0xFF231D18)
                            : const Color(0xFFFFF7ED))
                        : BfPalette.cardSubtle(isDark),
                    border: Border.all(
                      color: ringBorder,
                      width: widget.active ? 1.5 : 1.0,
                    ),
                  ),
                ),
              AnimatedBuilder(
                animation: Listenable.merge(
                  <Listenable>[_portalCtrl, _tapBounceCtrl, _dragSnapCtrl],
                ),
                builder: (BuildContext context, Widget? _) {
                  return _buildAnimatedPortalLayer(
                    activeSlide: activeSlide,
                    boxSize: boxSize,
                    isDark: isDark,
                  );
                },
              ),
              if (slides.length > 1)
                Positioned(
                  bottom: -4,
                  child: Row(
                    mainAxisSize: MainAxisSize.min,
                    children: <Widget>[
                      for (int i = 0; i < slides.length.clamp(0, 5); i++)
                        Container(
                          width: i == activeIdx ? 6 : 3.5,
                          height: 3.5,
                          margin: const EdgeInsets.symmetric(horizontal: 1),
                          decoration: BoxDecoration(
                            color: i == activeIdx
                                ? BfPalette.brandOrange
                                : BfPalette.textMuted(isDark)
                                    .withValues(alpha: 0.45),
                            borderRadius: BorderRadius.circular(999),
                          ),
                        ),
                    ],
                  ),
                ),
            ],
          ),
        ),
      ),
    );
  }
}

import 'dart:async';
import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/presence_state.dart';
import '../state/workspace_models.dart';
import 'plush_avatar_painter.dart';
import 'plush_compositor.dart';
import 'plush_status_badge.dart';

export 'context_usage_popover.dart' show ContextRingIndicator;

/// Layered `.webp` plush Bot avatar with vector eyes, graceful test fallback,
/// optional tap-to-poke transient bubble, and **0 idle animation frames (BF-237/264)**.
class PlushAvatar extends StatefulWidget {
  const PlushAvatar({
    super.key,
    required this.accentColor,
    required this.label,
    this.avatarJson = '',
    this.size = 40,
    this.isBusy = false,
    this.isManager = false,
    this.showManagerStar = false,
    this.interactive = false,
    this.onPoke,
    this.bot,
    this.displayStatus,
    this.showStatus = true,
    this.showProps,
  });

  final Color accentColor;
  final String label;
  final String avatarJson;
  final double size;
  final bool isBusy;
  final bool isManager;
  final bool showManagerStar;
  final bool interactive;
  final ValueChanged<String>? onPoke;

  /// Optional [BotItem] wired to C1 `botStatusDisplayProvider` for live
  /// site-wide status dot & corner micro-props (`BF-496`).
  final BotItem? bot;

  /// Explicit status override when rendering without a [BotItem] provider lookup.
  final BotDisplayStatus? displayStatus;
  final bool showStatus;
  final bool? showProps;

  static const Duration pokeBubbleDuration = Duration(milliseconds: 1800);

  static const List<String> pokeLines = <String>[
    '在呢，随时听候调遣',
    '刚在梳理任务上下文',
    '别戳啦，快给我派活吧',
    '状态满格，马上开工',
    '收到信号，保持在线',
  ];

  @override
  State<PlushAvatar> createState() => _PlushAvatarState();
}

class _PlushAvatarState extends State<PlushAvatar>
    with TickerProviderStateMixin {
  PlushRigLayers? _rig;
  int _bakeGeneration = 0;
  int _lastTargetPx = 0;
  int _pokeCount = 0;
  String? _pokeBubble;
  bool _useInlinePokeFallback = false;
  OverlayEntry? _pokeEntry;
  Timer? _pokeTimer;
  late final AnimationController _pokeBounceCtrl;
  late final AnimationController _pokeBubbleCtrl;

  @override
  void initState() {
    super.initState();
    _pokeBounceCtrl = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 380),
    );
    _pokeBubbleCtrl = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 160),
    );
  }

  PlushLook get _look => PlushLook.resolve(
        seed: widget.label,
        avatarJson: widget.avatarJson,
        accentColor: widget.accentColor,
        isManager: widget.isManager,
      );

  int _computeTargetPx() {
    final double rawDpr = MediaQuery.maybeDevicePixelRatioOf(context) ?? 2.0;
    final double dpr = rawDpr.clamp(1.0, 3.0);
    return (widget.size * dpr).ceil().clamp(64, PlushCompositor.viewBoxSize);
  }

  @override
  void didChangeDependencies() {
    super.didChangeDependencies();
    final int nextTargetPx = _computeTargetPx();
    if (_rig == null || _lastTargetPx != nextTargetPx) {
      _loadRig(targetPx: nextTargetPx);
    }
  }

  @override
  void didUpdateWidget(covariant PlushAvatar oldWidget) {
    super.didUpdateWidget(oldWidget);
    final int nextTargetPx = _computeTargetPx();
    if (oldWidget.avatarJson != widget.avatarJson ||
        oldWidget.accentColor != widget.accentColor ||
        oldWidget.label != widget.label ||
        oldWidget.isManager != widget.isManager ||
        oldWidget.size != widget.size ||
        _lastTargetPx != nextTargetPx) {
      _loadRig(targetPx: nextTargetPx);
    }
  }

  void _releaseRig() {
    _rig?.release();
    _rig = null;
  }

  void _loadRig({int? targetPx}) {
    final PlushLook look = _look;
    final int resolvedTargetPx = targetPx ?? _computeTargetPx();
    _lastTargetPx = resolvedTargetPx;
    // BF-691: unconditionally bump generation so earlier in-flight bakes cannot
    // overwrite a newly selected look, AND keep any existing `_rig` painted
    // until the new bake finishes (atomic swap, zero blank/flash frame).
    final int gen = ++_bakeGeneration;
    final PlushRigLayers? cached =
        PlushCompositor.getCached(look, targetPx: resolvedTargetPx);
    if (cached != null) {
      if (!identical(cached, _rig)) {
        final PlushRigLayers? prev = _rig;
        cached.retain();
        _rig = cached;
        prev?.release();
      }
      return;
    }
    PlushCompositor.bakeLayers(look, targetPx: resolvedTargetPx)
        .then((PlushRigLayers? baked) {
      if (!mounted || gen != _bakeGeneration || baked == null || baked.isDisposed) {
        return;
      }
      final PlushRigLayers? prev = _rig;
      baked.retain();
      setState(() => _rig = baked);
      prev?.release();
    });
  }

  void _removePokeOverlay() {
    final OverlayEntry? entry = _pokeEntry;
    _pokeEntry = null;
    if (entry != null) {
      if (entry.mounted) {
        entry.remove();
      }
      entry.dispose();
    }
  }

  void _clearPokeResources() {
    _pokeTimer?.cancel();
    _pokeTimer = null;
    _removePokeOverlay();
  }

  bool _insertPokeOverlay(String line) {
    final OverlayState? overlay = Overlay.maybeOf(context, rootOverlay: true);
    final RenderObject? ro = context.findRenderObject();
    final RenderBox? box =
        ro is RenderBox && ro.hasSize && ro.attached ? ro : null;
    if (overlay == null || box == null) {
      return false;
    }
    final RenderObject? overlayRo = overlay.context.findRenderObject();
    final RenderObject? ancestor =
        overlayRo != null && overlayRo.attached ? overlayRo : null;
    final Rect avatarRect =
        box.localToGlobal(Offset.zero, ancestor: ancestor) & box.size;
    final Size screenSize = MediaQuery.sizeOf(overlay.context);
    final EdgeInsets pad = MediaQuery.paddingOf(overlay.context);
    final EdgeInsets viewPad = MediaQuery.viewPaddingOf(context);
    final double topInset = math.max(pad.top, viewPad.top);
    final double bottomInset = math.max(pad.bottom, viewPad.bottom);
    const double edgeMargin = 12.0;
    const double gap = 8.0;
    final double maxW =
        math.min(220.0, math.max(120.0, screenSize.width - edgeMargin * 2));
    final TextPainter tp = TextPainter(
      text: TextSpan(
        text: line,
        style: const TextStyle(
          fontSize: 11,
          fontWeight: FontWeight.w500,
          height: 1.25,
        ),
      ),
      maxLines: 1,
      textDirection: Directionality.maybeOf(context) ?? TextDirection.ltr,
    )..layout(maxWidth: maxW - 20.0);
    final double bubbleWidth = (tp.width + 24.0).clamp(48.0, maxW);
    final double bubbleHeight = (tp.height + 12.0).clamp(24.0, 42.0);
    tp.dispose();
    final double left = (avatarRect.center.dx - bubbleWidth / 2.0).clamp(
      edgeMargin,
      math.max(edgeMargin, screenSize.width - bubbleWidth - edgeMargin),
    );
    final double safeTop = topInset + gap;
    final double safeBottom = screenSize.height - bottomInset - gap;
    final double aboveTop = avatarRect.top - bubbleHeight - gap;
    final bool placedAbove = aboveTop >= safeTop;
    final double top = placedAbove
        ? aboveTop
        : (avatarRect.bottom + gap)
            .clamp(safeTop, math.max(safeTop, safeBottom - bubbleHeight));

    final OverlayEntry entry = OverlayEntry(
      builder: (BuildContext overlayCtx) => Positioned(
        left: left,
        top: top,
        width: bubbleWidth,
        child: IgnorePointer(
          child: Material(
            type: MaterialType.transparency,
            child: AnimatedBuilder(
              animation: _pokeBubbleCtrl,
              builder: (BuildContext _, Widget? child) {
                final double t = _pokeBubbleCtrl.value.clamp(0.0, 1.0);
                final double scale =
                    0.84 + 0.16 * Curves.easeOutBack.transform(t);
                return Transform.scale(
                  scale: scale,
                  alignment: placedAbove
                      ? Alignment.bottomCenter
                      : Alignment.topCenter,
                  child: Opacity(
                    opacity: Curves.easeOutCubic.transform(t).clamp(0.0, 1.0),
                    child: child,
                  ),
                );
              },
              child: PlushPokeBubbleSurface(line: line),
            ),
          ),
        ),
      ),
    );
    _pokeEntry = entry;
    overlay.insert(entry);
    return true;
  }

  void _handlePoke() {
    _clearPokeResources();
    final String line =
        PlushAvatar.pokeLines[_pokeCount % PlushAvatar.pokeLines.length];
    _pokeCount += 1;
    _pokeBounceCtrl.forward(from: 0.0);
    _pokeBubbleCtrl.forward(from: 0.0);
    final bool insertedOverlay = _insertPokeOverlay(line);
    setState(() {
      _pokeBubble = line;
      _useInlinePokeFallback = !insertedOverlay;
    });
    widget.onPoke?.call(line);
    _pokeTimer = Timer(PlushAvatar.pokeBubbleDuration, () {
      _removePokeOverlay();
      if (mounted) {
        setState(() {
          _pokeBubble = null;
          _useInlinePokeFallback = false;
        });
      }
    });
  }

  @override
  void deactivate() {
    _clearPokeResources();
    super.deactivate();
  }

  @override
  void dispose() {
    _clearPokeResources();
    _pokeBubbleCtrl.dispose();
    _pokeBounceCtrl.dispose();
    _releaseRig();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    if (widget.bot != null && widget.displayStatus == null && widget.showStatus) {
      return Consumer(
        builder: (BuildContext ctx, WidgetRef ref, Widget? _) {
          final BotStatusDisplay resolved =
              ref.watch(botStatusDisplayProvider(widget.bot!.id));
          return _buildAvatarContent(
            ctx,
            resolvedStatus: resolved.status,
            resolvedTitle: resolved.title,
          );
        },
      );
    }
    return _buildAvatarContent(
      context,
      resolvedStatus: widget.displayStatus,
      resolvedTitle: widget.displayStatus?.label,
    );
  }

  Widget _buildAvatarContent(
    BuildContext context, {
    required BotDisplayStatus? resolvedStatus,
    required String? resolvedTitle,
  }) {
    final PlushLook look = _look;
    final PlushRigLayers? rig = _rig;
    final String activeEyes =
        _pokeBubble != null ? 'smile' : PlushLook.normalizeEyes(look.eyes);
    final bool effectiveBusy =
        widget.isBusy || (resolvedStatus?.isBusy ?? false);
    final bool isWorking = resolvedStatus == BotDisplayStatus.busy ||
        resolvedStatus == BotDisplayStatus.thinking ||
        (resolvedStatus == null && widget.isBusy);
    final bool renderStatusOverlay =
        widget.showStatus && resolvedStatus != null;
    final bool effectiveShowProps =
        widget.showProps ?? (renderStatusOverlay && widget.size >= 18);
    final bool showTopRightStar = widget.isManager && widget.showManagerStar;

    final Widget plushBody = (rig != null && !rig.isDisposed)
        ? _buildRigStack(rig, activeEyes)
        : CustomPaint(
            key: const Key('plush_avatar_vector_fallback'),
            size: Size(widget.size, widget.size),
            painter: PlushFallbackPainter(
              look: look,
              eyesExpression: activeEyes,
              isBusy: effectiveBusy,
            ),
          );

    Widget visual = RepaintBoundary(
      child: AnimatedBuilder(
        animation: _pokeBounceCtrl,
        builder: (BuildContext context, Widget? child) {
          double sx = 1.0;
          double sy = 1.0;
          double dy = 0.0;
          if (_pokeBounceCtrl.isAnimating) {
            final double t = _pokeBounceCtrl.value;
            final double damp = (1.0 - t) * math.sin(t * math.pi * 2.5);
            sx = 1.0 + 0.14 * damp;
            sy = 1.0 - 0.13 * damp;
            dy = -2.2 * (1.0 - t) * math.sin(t * math.pi).abs();
          }
          return Transform(
            alignment: Alignment.bottomCenter,
            transform: Matrix4.identity()
              ..translateByDouble(0.0, dy, 0.0, 1.0)
              ..scaleByDouble(sx, sy, 1.0, 1.0),
            child: child,
          );
        },
        child: SizedBox(
          width: widget.size,
          height: widget.size,
          child: Stack(
            clipBehavior: Clip.none,
            alignment: Alignment.center,
            children: <Widget>[
              _WorkingBobWrapper(
                isWorking: isWorking,
                child: plushBody,
              ),
              if (showTopRightStar)
                Positioned(
                  top: -1,
                  right: -1,
                  child: IgnorePointer(
                    child: PlushManagerStarBadge(avatarSize: widget.size),
                  ),
                ),
              if (renderStatusOverlay)
                Positioned.fill(
                  child: PlushStatusOverlay(
                    status: resolvedStatus,
                    avatarSize: widget.size,
                    statusTitle: resolvedTitle,
                    showProps: effectiveShowProps,
                    hasTopRightStar: showTopRightStar,
                  ),
                ),
              if (_pokeBubble != null && _useInlinePokeFallback)
                Positioned(
                  top: -28,
                  child: IgnorePointer(
                    child: PlushPokeBubbleSurface(line: _pokeBubble!),
                  ),
                ),
            ],
          ),
        ),
      ),
    );

    if (!widget.interactive && widget.onPoke == null) {
      return visual;
    }
    return GestureDetector(
      key: Key('plush_poke_target_${widget.label}'),
      behavior: HitTestBehavior.opaque,
      onTap: _handlePoke,
      child: visual,
    );
  }

  Widget _buildRigStack(
    PlushRigLayers rig,
    String eyesExpression,
  ) {
    return SizedBox(
      key: const Key('plush_avatar_composited'),
      width: widget.size,
      height: widget.size,
      child: Stack(
        fit: StackFit.expand,
        children: <Widget>[
          RawImage(image: rig.body, fit: BoxFit.contain, filterQuality: FilterQuality.medium),
          CustomPaint(
            painter: PlushEyesPainter(
              rigSize: rig.size,
              eyes: rig.eyes,
              expression: eyesExpression,
            ),
          ),
          if (rig.neck != null)
            RawImage(image: rig.neck, fit: BoxFit.contain, filterQuality: FilterQuality.medium),
          if (rig.glasses != null)
            RawImage(image: rig.glasses, fit: BoxFit.contain, filterQuality: FilterQuality.medium),
          if (rig.head != null)
            RawImage(image: rig.head, fit: BoxFit.contain, filterQuality: FilterQuality.medium),
        ],
      ),
    );
  }
}

/// Lightweight GPU-friendly vertical sine bob running ONLY while a Bot is actively
/// `busy` or `thinking` (~1.4s cycle, ~1.8px amplitude). Zero tickers/controllers
/// are allocated when idle or steady; controller is stopped & disposed immediately
/// upon leaving `busy`/`thinking`.
class _WorkingBobWrapper extends StatefulWidget {
  const _WorkingBobWrapper({
    required this.isWorking,
    required this.child,
  });

  final bool isWorking;
  final Widget child;

  @override
  State<_WorkingBobWrapper> createState() => _WorkingBobWrapperState();
}

class _WorkingBobWrapperState extends State<_WorkingBobWrapper>
    with TickerProviderStateMixin {
  static const int _quantizedSteps = 21; // ~15fps over 1400ms (cuts 60-120fps CPU/GC churn)

  AnimationController? _ctrl;
  final ValueNotifier<int> _stepNotifier = ValueNotifier<int>(0);

  void _onTick() {
    final AnimationController? ctrl = _ctrl;
    if (ctrl == null) return;
    final int nextStep = (ctrl.value * _quantizedSteps).floor() % _quantizedSteps;
    if (nextStep != _stepNotifier.value) {
      _stepNotifier.value = nextStep;
    }
  }

  void _syncController() {
    if (widget.isWorking) {
      if (_ctrl == null) {
        final AnimationController ctrl = AnimationController(
          vsync: this,
          duration: const Duration(milliseconds: 1400),
        )..addListener(_onTick);
        _ctrl = ctrl;
        ctrl.repeat();
      }
    } else {
      final AnimationController? existing = _ctrl;
      _ctrl = null;
      existing?.removeListener(_onTick);
      existing?.stop();
      existing?.dispose();
      _stepNotifier.value = 0;
    }
  }

  @override
  void initState() {
    super.initState();
    _syncController();
  }

  @override
  void didUpdateWidget(covariant _WorkingBobWrapper oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.isWorking != widget.isWorking) {
      _syncController();
    }
  }

  @override
  void dispose() {
    final AnimationController? existing = _ctrl;
    _ctrl = null;
    existing?.removeListener(_onTick);
    existing?.dispose();
    _stepNotifier.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    if (_ctrl == null) {
      return widget.child;
    }
    return ValueListenableBuilder<int>(
      valueListenable: _stepNotifier,
      child: RepaintBoundary(child: widget.child),
      builder: (BuildContext context, int step, Widget? child) {
        final double t = step / _quantizedSteps;
        final double dy = -1.8 * (0.5 - 0.5 * math.cos(t * 2.0 * math.pi));
        return Transform.translate(
          key: const Key('plush_working_bob'),
          offset: Offset(0.0, dy),
          child: child,
        );
      },
    );
  }
}

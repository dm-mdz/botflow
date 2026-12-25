import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/chat_state.dart';
import '../state/server_clock.dart';
import '../theme/bf_ui_primitives.dart';
import 'chat_stream_and_process.dart';

/// Shared live work-status line for single-source streaming messages (`PhoneChatMessageRow`
/// & `TabletChatMessageRow`), aligned 1:1 with `LiveTurnStreamBubble` and Desktop
/// `TurnProcessPanel` (phase icon + micro-shimmer + ticking whole-second timer with
/// background pause and 120s heartbeat-silence watchdog).
class LivePhaseStatusLine extends ConsumerStatefulWidget {
  const LivePhaseStatusLine({
    super.key,
    required this.snapshot,
    this.hasContent = false,
    this.hasDetails = false,
    this.labelKey = const Key('live_turn_phase_label'),
  });

  final TurnStreamSnapshot snapshot;
  final bool hasContent;
  final bool hasDetails;
  final Key labelKey;

  static TurnStreamSnapshot resolveSnapshot({
    required ChatMessage message,
    required TurnStreamSnapshot? liveStream,
    required String effectiveContent,
  }) {
    if (liveStream != null) {
      return liveStream;
    }
    final bool hasToolEvidence = message.processSteps.isNotEmpty ||
        message.blocks.any((StreamTimelineBlock b) => b.kind == 'tool');
    final String inferredPhase = effectiveContent.trim().isNotEmpty
        ? 'streaming'
        : (hasToolEvidence
            ? 'tool_calling'
            : ((message.thinkingSummary?.trim().isNotEmpty ?? false)
                ? 'thinking'
                : 'connecting'));
    return TurnStreamSnapshot(
      convId: message.convId,
      botId: message.senderBotId,
      turnId: message.turnId ?? 0,
      active: true,
      phase: inferredPhase,
      startedAtMs: message.createdAtMs,
      elapsedMs: message.elapsedMs ?? 0,
      content: effectiveContent,
      thinkingText: message.thinkingSummary ?? '',
      blocks: message.blocks,
      msgId: message.msgId,
    );
  }

  /// Resolves a concise Desktop-aligned active step action label (e.g. `执行终端命令` /
  /// `读取文件`) from live `toolSteps` or `blocks` (`BF-630`).
  static String resolveActiveActionSummary(TurnStreamSnapshot snapshot) {
    if (snapshot.toolSteps.isNotEmpty) {
      final TurnToolStep target = snapshot.toolSteps.lastWhere(
        (TurnToolStep s) => s.status == 'running',
        orElse: () => snapshot.toolSteps.last,
      );
      final TurnToolClassification cls =
          classifyToolStep(target.name, detail: target.detail);
      return conciseActionSummaryForCategory(
        cls.category,
        fallbackTitle: target.name,
      );
    }
    final List<StreamTimelineBlock> toolBlocks = snapshot.blocks
        .where((StreamTimelineBlock b) => b.kind == 'tool')
        .toList(growable: false);
    if (toolBlocks.isNotEmpty) {
      final StreamTimelineBlock target = toolBlocks.lastWhere(
        (StreamTimelineBlock b) => b.status == 'running',
        orElse: () => toolBlocks.last,
      );
      final TurnToolClassification cls = classifyToolStep(
        target.name,
        detail: target.effectiveSummary,
      );
      return conciseActionSummaryForCategory(
        cls.category,
        fallbackTitle: target.name,
      );
    }
    return '';
  }

  static bool _hasRunningTool(TurnStreamSnapshot snapshot) {
    if (snapshot.toolSteps.any((TurnToolStep s) => s.status == 'running')) {
      return true;
    }
    return snapshot.blocks.any(
      (StreamTimelineBlock b) => b.kind == 'tool' && b.status == 'running',
    );
  }

  static BfIconKind iconForPhase(String phase) => switch (phase) {
        'sending' => BfIconKind.arrowUp,
        'waking' => BfIconKind.zap,
        'connecting' => BfIconKind.globe,
        'session' || 'configuring' || 'ready' => BfIconKind.activity,
        _ => BfIconKind.sparkles,
      };

  /// Desktop-parity live elapsed timer threshold (`turn-process-model.ts:185`, `BF-729`).
  static const int elapsedShowThresholdMs = 250;

  static String formatLabel({
    required TurnStreamSnapshot snapshot,
    required int shownElapsedMs,
    required bool hasContent,
    required bool hasDetails,
  }) {
    final String wholeTimerText =
        TurnProcessCollapsePanel.formatElapsedWhole(shownElapsedMs);
    final bool showTimer = shownElapsedMs >= elapsedShowThresholdMs;
    final String rawCustom = snapshot.customPhaseLabel.trim();
    if (rawCustom.isNotEmpty) {
      // Never dump raw multi-line, PowerShell, or heredoc commands through customPhaseLabel (`BF-630`).
      final String strippedCustom =
          rawCustom.replaceFirst(RegExp(r'^正在执行\s*'), '').trim();
      final bool looksLikeRawCommand = rawCustom.contains('\n') ||
          rawCustom.contains('\r') ||
          strippedCustom.contains("@'") ||
          strippedCustom.contains('@"') ||
          strippedCustom.contains('<<') ||
          isTerminalCommandStep(strippedCustom);
      if (looksLikeRawCommand) {
        final TurnToolClassification cls = classifyToolStep(strippedCustom);
        final String action = conciseActionSummaryForCategory(
          cls.category,
          fallbackTitle: strippedCustom,
        );
        return '正在处理 · $wholeTimerText · $action';
      }
      final String custom = sanitizeSingleLineText(rawCustom, maxChars: 48);
      return showTimer ? '$custom · $wholeTimerText' : custom;
    }
    final String activeAction = resolveActiveActionSummary(snapshot);
    final bool hasRunningTool = _hasRunningTool(snapshot);
    if (hasRunningTool && activeAction.isNotEmpty) {
      return '正在处理 · $wholeTimerText · $activeAction';
    }
    final bool hasAnyToolSteps = snapshot.toolSteps.isNotEmpty ||
        snapshot.blocks.any((StreamTimelineBlock b) => b.kind == 'tool');
    final String effectivePhase = (hasAnyToolSteps &&
            (snapshot.phase == 'connecting' ||
                snapshot.phase == 'waking' ||
                snapshot.phase == 'sending'))
        ? 'tool_calling'
        : snapshot.phase;
    if (effectivePhase == 'tool_calling') {
      return showTimer ? '执行工具中… · $wholeTimerText' : '执行工具中…';
    }
    if (effectivePhase == 'cancelling') {
      return showTimer ? '正在停止当前生成… · $wholeTimerText' : '正在停止当前生成…';
    }
    if (hasContent || hasDetails) {
      final String base = hasAnyToolSteps
          ? '正在处理 · $wholeTimerText'
          : '思考中 · $wholeTimerText';
      return activeAction.isNotEmpty ? '$base · $activeAction' : base;
    }
    final String preOutputText = switch (effectivePhase) {
      'sending' => '发送至主电脑…',
      'starting' => '正在启动引擎…',
      'waking' => '正在唤醒引擎…',
      'connecting' || 'session' => '正在连接引擎…',
      'configuring' => '正在同步模型与权限配置…',
      'thinking' || 'streaming' || 'waiting' || 'prompt_sent' => '等待首字响应…',
      _ => '引擎已连接，等待回复…',
    };
    return showTimer ? '$preOutputText · $wholeTimerText' : preOutputText;
  }

  @override
  ConsumerState<LivePhaseStatusLine> createState() => LivePhaseStatusLineState();
}

class LivePhaseStatusLineState extends ConsumerState<LivePhaseStatusLine> {
  static const int _watchdogSilenceMaxMs = 120000;

  VoidCallback? _unsubscribeTicker;
  Timer? _thresholdTimer;
  int _liveElapsedMs = 0;
  String _lastTurnKey = '';
  bool _wasActive = false;

  bool get hasActiveTimer => _unsubscribeTicker != null;

  @override
  void initState() {
    super.initState();
    _syncTimer(appBackgrounded: ref.read(appBackgroundedProvider));
  }

  @override
  void didUpdateWidget(covariant LivePhaseStatusLine oldWidget) {
    super.didUpdateWidget(oldWidget);
    _syncTimer(appBackgrounded: ref.read(appBackgroundedProvider));
  }

  void _cancelThresholdTimer() {
    _thresholdTimer?.cancel();
    _thresholdTimer = null;
  }

  void _stopTimer() {
    _cancelThresholdTimer();
    _unsubscribeTicker?.call();
    _unsubscribeTicker = null;
  }

  void _onThresholdTimerFired() {
    _thresholdTimer = null;
    if (!mounted ||
        !widget.snapshot.active ||
        ref.read(appBackgroundedProvider)) {
      return;
    }
    final int nowMs = DateTime.now().millisecondsSinceEpoch;
    final int wall = _computeWallElapsed(widget.snapshot, nowMs: nowMs);
    final int next = wall < LivePhaseStatusLine.elapsedShowThresholdMs
        ? LivePhaseStatusLine.elapsedShowThresholdMs
        : wall;
    setState(() => _liveElapsedMs = next);
  }

  void _scheduleThresholdTimerIfNeeded() {
    _cancelThresholdTimer();
    if (_liveElapsedMs >= LivePhaseStatusLine.elapsedShowThresholdMs) {
      return;
    }
    final int remainingMs =
        LivePhaseStatusLine.elapsedShowThresholdMs - _liveElapsedMs;
    _thresholdTimer = Timer(
      Duration(milliseconds: remainingMs),
      _onThresholdTimerFired,
    );
  }

  void _onSecondTick() {
    if (!mounted ||
        !widget.snapshot.active ||
        ref.read(appBackgroundedProvider)) {
      _stopTimer();
      return;
    }
    final int tickNowMs = DateTime.now().millisecondsSinceEpoch;
    final int next = _computeWallElapsed(widget.snapshot, nowMs: tickNowMs);
    if (_computeHeartbeatSilenceMs(widget.snapshot, tickNowMs) >=
        _watchdogSilenceMaxMs) {
      _stopTimer();
    }
    setState(() => _liveElapsedMs = next);
  }

  int _computeWallElapsed(TurnStreamSnapshot snap, {int? nowMs}) {
    final String idPart = snap.turnUid.isNotEmpty
        ? snap.turnUid
        : (snap.turnId > 0 ? '${snap.turnId}' : 's_${snap.startedAtMs}');
    final String turnKey = '${snap.convId}:$idPart';
    final bool sameTurn = _wasActive && turnKey == _lastTurnKey;
    final int next = ServerClock.instance.computeMonotonicElapsedMs(
      startedAtMs: snap.startedAtMs,
      nowMs: nowMs ?? DateTime.now().millisecondsSinceEpoch,
      prevDisplayedMs: sameTurn ? _liveElapsedMs : 0,
      sameTurn: sameTurn,
    );
    _lastTurnKey = turnKey;
    return next;
  }

  /// Computes silence duration strictly in client-local clock domain (`BF-673` P1-3c):
  /// both `hbMs` (local receipt time) and `snap.startedAtMs` (client-local anchor via
  /// `ServerClock.resolveStreamLocalAnchorStartMs`) share the same wall clock, so
  /// cross-host skew (`+66s`) never falsely trips the 120s watchdog.
  int _computeHeartbeatSilenceMs(TurnStreamSnapshot snap, int nowMs) {
    final int? hbMs =
        ref.read(chatProvider.notifier).lastHeartbeatMsFor(snap.convId);
    final int anchorMs =
        (hbMs != null && hbMs > snap.startedAtMs) ? hbMs : snap.startedAtMs;
    if (anchorMs <= 0) return 0;
    final int delta = nowMs - anchorMs;
    return delta < 0 ? 0 : delta;
  }

  void _syncTimer({required bool appBackgrounded}) {
    final TurnStreamSnapshot snap = widget.snapshot;
    if (!snap.active || appBackgrounded) {
      _stopTimer();
      _liveElapsedMs =
          snap.elapsedMs > 0 ? snap.elapsedMs : _computeWallElapsed(snap);
      if (!snap.active) {
        _wasActive = false;
      }
      return;
    }
    final int nowMs = DateTime.now().millisecondsSinceEpoch;
    _liveElapsedMs = _computeWallElapsed(snap, nowMs: nowMs);
    _wasActive = true;
    if (_computeHeartbeatSilenceMs(snap, nowMs) >= _watchdogSilenceMaxMs) {
      _stopTimer();
      return;
    }
    _scheduleThresholdTimerIfNeeded();
    _unsubscribeTicker ??= SharedSecondTicker.instance.subscribe(_onSecondTick);
  }

  @override
  void dispose() {
    _stopTimer();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final bool appBackgrounded = ref.watch(appBackgroundedProvider);
    if (appBackgrounded && _unsubscribeTicker != null) {
      _stopTimer();
    } else if (!appBackgrounded &&
        widget.snapshot.active &&
        _unsubscribeTicker == null) {
      _syncTimer(appBackgrounded: false);
    }

    final TurnStreamSnapshot snap = widget.snapshot;
    final bool isDark = BfPalette.isDark(context);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final int shownElapsedMs = snap.active
        ? _liveElapsedMs
        : (snap.elapsedMs > 0 ? snap.elapsedMs : _liveElapsedMs);
    final String label = LivePhaseStatusLine.formatLabel(
      snapshot: snap,
      shownElapsedMs: shownElapsedMs,
      hasContent: widget.hasContent,
      hasDetails: widget.hasDetails,
    );
    final BfIconKind icon = LivePhaseStatusLine.iconForPhase(snap.phase);
    final bool useShimmer = snap.active && !appBackgrounded;

    final Text textWidget = Text(
      label,
      key: widget.labelKey,
      maxLines: 1,
      overflow: TextOverflow.ellipsis,
      style: TextStyle(
        fontSize: 12.5,
        fontWeight: FontWeight.w500,
        color: snap.active ? secondaryFg : mutedFg,
      ),
    );

    final Widget renderedText = SmoothShimmerSweep(
      enabled: useShimmer,
      dimColor: mutedFg,
      brightColor: BfPalette.textPrimary(isDark),
      child: textWidget,
    );

    return Padding(
      key: const Key('single_source_live_phase_line'),
      padding: const EdgeInsets.only(top: 2, bottom: 6),
      child: Row(
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          BfLinearIcon(icon, size: 13.5, color: mutedFg),
          const SizedBox(width: 6),
          Flexible(child: renderedText),
        ],
      ),
    );
  }
}

/// 60fps `RepaintBoundary`-isolated linear shimmer sweep used by active
/// thinking/processing phase labels (`LivePhaseStatusLine` & `LiveTurnStreamBubble`).
/// Allocates and repeats its `AnimationController` ONLY while [enabled] is `true`;
/// immediately stops & disposes the controller when idle or backgrounded (0 idle tickers).
class SmoothShimmerSweep extends StatefulWidget {
  const SmoothShimmerSweep({
    super.key,
    required this.enabled,
    required this.dimColor,
    required this.brightColor,
    required this.child,
    this.duration = const Duration(milliseconds: 1800),
  });

  final bool enabled;
  final Color dimColor;
  final Color brightColor;
  final Widget child;
  final Duration duration;

  @override
  State<SmoothShimmerSweep> createState() => _SmoothShimmerSweepState();
}

class _SmoothShimmerSweepState extends State<SmoothShimmerSweep>
    with TickerProviderStateMixin {
  AnimationController? _ctrl;

  void _syncController() {
    if (widget.enabled) {
      _ctrl ??= AnimationController(
        vsync: this,
        duration: widget.duration,
      )..repeat();
    } else {
      final AnimationController? existing = _ctrl;
      _ctrl = null;
      existing?.stop();
      existing?.dispose();
    }
  }

  @override
  void initState() {
    super.initState();
    _syncController();
  }

  @override
  void didUpdateWidget(covariant SmoothShimmerSweep oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.enabled != widget.enabled ||
        oldWidget.duration != widget.duration) {
      if (oldWidget.duration != widget.duration && _ctrl != null) {
        _ctrl!.duration = widget.duration;
      }
      _syncController();
    }
  }

  @override
  void dispose() {
    final AnimationController? existing = _ctrl;
    _ctrl = null;
    existing?.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final AnimationController? ctrl = _ctrl;
    if (ctrl == null) {
      return widget.child;
    }
    return RepaintBoundary(
      key: const Key('smooth_shimmer_sweep_boundary'),
      child: AnimatedBuilder(
        animation: ctrl,
        child: widget.child,
        builder: (BuildContext context, Widget? child) {
          final double slide = -1.6 + ctrl.value * 3.2;
          return ShaderMask(
            key: const Key('smooth_shimmer_sweep_mask'),
            blendMode: BlendMode.srcIn,
            shaderCallback: (Rect bounds) => LinearGradient(
              begin: Alignment(slide - 0.9, 0),
              end: Alignment(slide + 0.9, 0),
              colors: <Color>[
                widget.dimColor,
                widget.brightColor,
                widget.dimColor,
              ],
              stops: const <double>[0.15, 0.5, 0.85],
            ).createShader(bounds),
            child: child,
          );
        },
      ),
    );
  }
}

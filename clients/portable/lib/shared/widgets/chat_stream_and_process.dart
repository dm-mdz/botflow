// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/chat_state.dart';
import '../state/server_clock.dart';
import '../theme/bf_ui_primitives.dart';
import 'live_phase_status_line.dart';
import 'markdown_message_view.dart';
import 'portable_icons.dart';
import 'turn_process_collapse_panel.dart';
import 'turn_timeline_view.dart';

export 'tool_step_classifier.dart'
    show
        TurnToolCategory,
        TurnToolClassification,
        classifyToolStep,
        conciseActionSummaryForCategory,
        formatConciseToolStepTitle,
        isRawToolStdoutOrJson,
        isSubagentToolStep,
        isTerminalCommandStep,
        sanitizeSingleLineText,
        sanitizeToolStepSummary,
        stripRawToolOutputSuffix,
        summarizeToolCommandLine;
export 'turn_process_collapse_panel.dart';

/// Real-time ACP turn stream bubble (`connecting`/`session`/`configuring`/`thinking`/
/// `streaming` + terminal `done`/`cancelled`/`error`) with strict power-saving timer lifecycle:
/// - Subscribes to `SharedSecondTicker.instance` ONLY while `snapshot.active && !appBackgrounded`.
/// - Freezes immediately at `snapshot.elapsedMs` and cancels the timer on `done`/`cancelled`/`error`,
///   route dispose, or app backgrounding (0 background CPU spin + 120s heartbeat-silence watchdog).
class LiveTurnStreamBubble extends ConsumerStatefulWidget {
  const LiveTurnStreamBubble({
    super.key,
    required this.snapshot,
    required this.botName,
  });

  final TurnStreamSnapshot snapshot;
  final String botName;

  @override
  ConsumerState<LiveTurnStreamBubble> createState() =>
      LiveTurnStreamBubbleState();
}

class LiveTurnStreamBubbleState extends ConsumerState<LiveTurnStreamBubble> {
  static const int _watchdogSilenceMaxMs = 120000;

  VoidCallback? _unsubscribeTicker;
  int _liveElapsedMs = 0;
  String _lastTurnKey = '';
  bool _wasActive = false;
  bool _expanded = false;

  bool get hasActiveTimer => _unsubscribeTicker != null;

  @override
  void initState() {
    super.initState();
    _syncTimer(appBackgrounded: ref.read(appBackgroundedProvider));
  }

  @override
  void didUpdateWidget(covariant LiveTurnStreamBubble oldWidget) {
    super.didUpdateWidget(oldWidget);
    _syncTimer(appBackgrounded: ref.read(appBackgroundedProvider));
  }

  void _stopTimer() {
    _unsubscribeTicker?.call();
    _unsubscribeTicker = null;
  }

  void _onSecondTick() {
    if (!mounted || !widget.snapshot.active || ref.read(appBackgroundedProvider)) {
      _stopTimer();
      return;
    }
    final int tickNowMs = DateTime.now().millisecondsSinceEpoch;
    final int next = _computeWallElapsed(widget.snapshot, nowMs: tickNowMs);
    if (_computeHeartbeatSilenceMs(widget.snapshot, tickNowMs) >= _watchdogSilenceMaxMs) {
      _stopTimer();
    }
    setState(() => _liveElapsedMs = next);
  }

  void _syncTimer({required bool appBackgrounded}) {
    final TurnStreamSnapshot snap = widget.snapshot;
    if (!snap.active || appBackgrounded) {
      _stopTimer();
      _liveElapsedMs = snap.elapsedMs > 0 ? snap.elapsedMs : _computeWallElapsed(snap);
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

    _unsubscribeTicker ??= SharedSecondTicker.instance.subscribe(_onSecondTick);
  }

  int _computeHeartbeatSilenceMs(TurnStreamSnapshot snap, int nowMs) {
    final int? hbMs = ref.read(chatProvider.notifier).lastHeartbeatMsFor(snap.convId);
    final int anchorMs = (hbMs != null && hbMs > snap.startedAtMs) ? hbMs : snap.startedAtMs;
    if (anchorMs <= 0) return 0;
    final int delta = nowMs - anchorMs;
    return delta < 0 ? 0 : delta;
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
    final List<StreamTimelineBlock> liveBlocks = snap.blocks.isNotEmpty
        ? snap.blocks
        : ref.watch(
            streamTimelineProvider.select((s) => s.blocksForConv(snap.convId)),
          );
    final bool hasInterleavedBlocks = liveBlocks.length >= 2 &&
        liveBlocks.any((StreamTimelineBlock b) => b.kind == 'text') &&
        liveBlocks.any((StreamTimelineBlock b) => b.kind != 'text');
    final bool isDark = BfPalette.isDark(context);
    final ColorScheme scheme = Theme.of(context).colorScheme;
    final Color mutedFg = BfPalette.textMuted(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color lineColor = BfPalette.border(isDark);
    final int shownElapsedMs = snap.active
        ? _liveElapsedMs
        : (snap.elapsedMs > 0 ? snap.elapsedMs : _liveElapsedMs);
    final String precisionTimerText =
        TurnProcessCollapsePanel.formatElapsed(shownElapsedMs);
    final bool isError = snap.phase == 'error';
    final bool isCancelled = snap.phase == 'cancelled';
    final bool hasDetails = snap.thinkingText.isNotEmpty ||
        snap.toolSteps.isNotEmpty ||
        liveBlocks.any((StreamTimelineBlock b) => b.kind != 'text');

    final String headerLabel;
    if (snap.active) {
      headerLabel = LivePhaseStatusLine.formatLabel(
        snapshot: snap,
        shownElapsedMs: shownElapsedMs,
        hasContent: snap.content.isNotEmpty,
        hasDetails: hasDetails,
      );
    } else if (isError || isCancelled) {
      headerLabel = '${widget.botName} · ${snap.phaseLabel}';
    } else {
      headerLabel = TurnProcessCollapsePanel.formatCompletedLabel(
        elapsedMs: shownElapsedMs,
        stepCount: snap.toolSteps.length,
      );
    }

    final BfIconKind phaseIcon = LivePhaseStatusLine.iconForPhase(snap.phase);

    final bool showFramedStatus = isError || isCancelled;
    final bool useMicroShimmer = snap.active && !showFramedStatus && !appBackgrounded;

    Widget buildHeaderText() {
      final Text textWidget = Text(
        headerLabel,
        key: const Key('live_turn_phase_label'),
        maxLines: 1,
        overflow: TextOverflow.ellipsis,
        style: TextStyle(
          fontSize: 12.5,
          fontWeight: showFramedStatus ? FontWeight.w600 : FontWeight.w500,
          color: isError
              ? scheme.onErrorContainer
              : (snap.active ? secondaryFg : mutedFg),
        ),
      );
      return SmoothShimmerSweep(
        enabled: useMicroShimmer,
        dimColor: mutedFg,
        brightColor: BfPalette.textPrimary(isDark),
        child: textWidget,
      );
    }

    return Align(
      alignment: Alignment.centerLeft,
      child: Container(
        key: Key('live_turn_stream_bubble_${snap.convId}'),
        constraints: const BoxConstraints(maxWidth: 620),
        margin: const EdgeInsets.only(bottom: 10),
        padding: showFramedStatus
            ? const EdgeInsets.symmetric(horizontal: 12, vertical: 10)
            : const EdgeInsets.symmetric(horizontal: 2, vertical: 4),
        decoration: showFramedStatus
            ? BoxDecoration(
                color: isError
                    ? scheme.errorContainer
                    : BfPalette.cardSubtle(isDark),
                borderRadius: BorderRadius.circular(12),
                border: Border.all(
                  color: isError ? scheme.error : BfPalette.amber,
                ),
              )
            : null,
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: <Widget>[
            InkWell(
              key: const Key('live_turn_details_toggle'),
              borderRadius: BorderRadius.circular(6),
              onTap: hasDetails
                  ? () => setState(() => _expanded = !_expanded)
                  : null,
              child: Padding(
                padding: const EdgeInsets.symmetric(vertical: 2),
                child: Row(
                  mainAxisSize:
                      showFramedStatus ? MainAxisSize.max : MainAxisSize.min,
                  children: <Widget>[
                    if (isError) ...<Widget>[
                      PortableAlertCircleIcon(size: 14, color: scheme.error),
                      const SizedBox(width: 6),
                    ] else if (isCancelled) ...<Widget>[
                      const BfLinearIcon(
                        BfIconKind.close,
                        size: 14,
                        color: BfPalette.amber,
                      ),
                      const SizedBox(width: 6),
                    ] else if (snap.active) ...<Widget>[
                      BfLinearIcon(phaseIcon, size: 13.5, color: mutedFg),
                      const SizedBox(width: 6),
                    ],
                    Flexible(child: buildHeaderText()),
                    if (hasDetails) ...<Widget>[
                      const SizedBox(width: 4),
                      BfLinearIcon(
                        _expanded
                            ? BfIconKind.chevronDown
                            : BfIconKind.chevronRight,
                        size: 13,
                        color: mutedFg,
                      ),
                    ],
                    if (showFramedStatus) ...<Widget>[
                      const SizedBox(width: 6),
                      Text(
                        precisionTimerText,
                        key: const Key('live_turn_elapsed_badge'),
                        style: TextStyle(
                          fontSize: 11.5,
                          color: isError ? scheme.onErrorContainer : mutedFg,
                          fontFamily: 'monospace',
                        ),
                      ),
                    ],
                  ],
                ),
              ),
            ),
            if (isError && snap.errorCode.isNotEmpty) ...<Widget>[
              const SizedBox(height: 4),
              Text(
                '错误码：${snap.errorCode}',
                style: TextStyle(
                  fontSize: 11.5,
                  color: scheme.onErrorContainer,
                ),
              ),
            ],
            if (hasInterleavedBlocks) ...<Widget>[
              const SizedBox(height: 6),
              TurnTimelineView(
                blocks: liveBlocks,
                isStreaming: snap.active,
                totalElapsedMs: shownElapsedMs,
                msgKeyId: 'live_${snap.convId}',
                compactStreamingFold: true,
              ),
            ] else ...<Widget>[
              if (_expanded && hasDetails)
                Container(
                  margin: const EdgeInsets.only(top: 6, left: 2),
                  padding: const EdgeInsets.only(left: 10, top: 2, bottom: 2),
                  decoration: BoxDecoration(
                    border: Border(
                      left: BorderSide(color: lineColor, width: 2),
                    ),
                  ),
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: <Widget>[
                      if (snap.thinkingText.isNotEmpty)
                        Text(
                          snap.thinkingText,
                          style: TextStyle(
                            fontSize: 12.5,
                            height: 1.55,
                            color: secondaryFg,
                          ),
                        ),
                      for (final TurnToolStep step in snap.toolSteps)
                        Padding(
                          padding: const EdgeInsets.only(top: 3),
                          child: Text(
                            '• ${formatCompactToolStepLabel(step, maxChars: 48)}',
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(
                              fontSize: 11.5,
                              color: secondaryFg,
                              fontFamily: 'monospace',
                            ),
                          ),
                        ),
                    ],
                  ),
                ),
              if (snap.content.isNotEmpty) ...<Widget>[
                const SizedBox(height: 8),
                MarkdownMessageView(
                  data: snap.content,
                  selectable: false,
                  isStreaming: snap.active,
                ),
              ],
            ],
          ],
        ),
      ),
    );
  }
}

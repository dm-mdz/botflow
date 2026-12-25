// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/chat_models.dart';
import '../state/stream_timeline_models.dart';
import '../theme/bf_ui_primitives.dart';
import 'chat_stream_and_process.dart';
import 'turn_timeline_view.dart';

/// Compact single-line collapsible process trace divider for `BF-554`
/// (`msg_kind == 'turn_trace'`): zero Bot avatar, zero large card border,
/// zero empty reply body, and zero copy/quote/retry action bar.
class TurnTraceDivider extends StatefulWidget {
  const TurnTraceDivider({
    super.key,
    required this.msg,
    this.blocks = const <StreamTimelineBlock>[],
  });

  final ChatMessage msg;
  final List<StreamTimelineBlock> blocks;

  @override
  State<TurnTraceDivider> createState() => _TurnTraceDividerState();
}

class _TurnTraceDividerState extends State<TurnTraceDivider> {
  bool _expanded = false;

  String _formatThinkingLabel(int ms) {
    if (ms <= 0) return '';
    if (ms < 1000) return '${ms}ms';
    final double sec = ms / 1000.0;
    return sec >= 10 ? '${sec.round()}s' : '${sec.toStringAsFixed(1)}s';
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color lineColor = BfPalette.border(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final ChatMessage msg = widget.msg;
    final List<StreamTimelineBlock> effectiveBlocks =
        widget.blocks.isNotEmpty ? widget.blocks : msg.blocks;
    final int blockToolCount =
        effectiveBlocks.where((StreamTimelineBlock b) => b.kind == 'tool').length;
    final int stepCount = msg.traceStepCount > 0
        ? msg.traceStepCount
        : (blockToolCount > 0 ? blockToolCount : msg.processSteps.length);
    final int thinkingMs =
        msg.traceThinkingMs > 0 ? msg.traceThinkingMs : (msg.elapsedMs ?? 0);
    final int idTag = msg.msgId > 0 ? msg.msgId : msg.convSeq;

    final List<String> parts = <String>['阶段过程'];
    if (stepCount > 0) {
      parts.add('已完成 $stepCount 个步骤');
    }
    if (thinkingMs > 0) {
      parts.add('思考 ${_formatThinkingLabel(thinkingMs)}');
    }
    final String summaryText = parts.join(' · ');

    final bool hasThinking = (msg.thinkingSummary?.trim().isNotEmpty ?? false);
    final bool hasSteps = msg.processSteps.isNotEmpty;

    return Padding(
      key: Key('msg_turn_trace_$idTag'),
      padding: const EdgeInsets.symmetric(vertical: 6),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          GestureDetector(
            key: Key('msg_turn_trace_toggle_$idTag'),
            behavior: HitTestBehavior.opaque,
            onTap: () => setState(() => _expanded = !_expanded),
            child: Padding(
              padding: const EdgeInsets.symmetric(horizontal: 4, vertical: 4),
              child: Row(
                children: <Widget>[
                  Container(
                    width: 6,
                    height: 6,
                    decoration: BoxDecoration(
                      color: mutedFg.withValues(alpha: 0.72),
                      shape: BoxShape.circle,
                    ),
                  ),
                  const SizedBox(width: 8),
                  Expanded(
                    child: Text(
                      summaryText,
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      style: TextStyle(
                        fontSize: 11.5,
                        fontWeight: FontWeight.w500,
                        color: mutedFg,
                      ),
                    ),
                  ),
                  const SizedBox(width: 6),
                  BfLinearIcon(
                    _expanded
                        ? BfIconKind.chevronDown
                        : BfIconKind.chevronRight,
                    size: 12,
                    color: mutedFg,
                  ),
                ],
              ),
            ),
          ),
          if (_expanded)
            Container(
              key: Key('msg_turn_trace_detail_$idTag'),
              margin: const EdgeInsets.only(top: 4, left: 10),
              padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 8),
              decoration: BoxDecoration(
                color: BfPalette.cardSubtle(isDark),
                borderRadius: BorderRadius.circular(10),
                border: Border.all(color: lineColor),
              ),
              child: effectiveBlocks.isNotEmpty
                  ? TurnTimelineView(
                      blocks: effectiveBlocks,
                      isStreaming: false,
                      totalElapsedMs: thinkingMs > 0 ? thinkingMs : null,
                      msgKeyId: msg.clientMsgId,
                    )
                  : (hasThinking || hasSteps)
                      ? TurnProcessCollapsePanel(
                          summary: msg.thinkingSummary ?? '',
                          steps: msg.processSteps,
                          elapsedMs: thinkingMs > 0 ? thinkingMs : null,
                          defaultExpanded: true,
                        )
                      : Text(
                          '暂无更多过程明细',
                          style: TextStyle(fontSize: 11.5, color: mutedFg),
                        ),
            ),
        ],
      ),
    );
  }
}

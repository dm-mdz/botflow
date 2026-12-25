// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/stream_timeline_models.dart';
import 'chat_stream_and_process.dart';
import 'markdown_message_view.dart';
import 'tool_step_classifier.dart';

/// Grouped segment built from ordered [StreamTimelineBlock]s (`BF-497`):
/// either a contiguous thinking/tool process run or a markdown text block.
class _TimelineSegment {
  const _TimelineSegment.process({
    required this.thinkingParts,
    required this.toolBlocks,
    required this.totalMs,
  }) : text = null;

  const _TimelineSegment.text(this.text)
      : thinkingParts = const <String>[],
        toolBlocks = const <StreamTimelineBlock>[],
        totalMs = 0;

  final String? text;
  final List<String> thinkingParts;
  final List<StreamTimelineBlock> toolBlocks;
  final int totalMs;

  bool get isText => text != null;
}

/// Renders `BF-497` interleaved `thinking` / `tool` / `text` blocks in exact
/// chronological `seq` order, grouping adjacent thinking+tool blocks into compact
/// [TurnProcessCollapsePanel]s while rendering each `text` block as standalone
/// [MarkdownMessageView].
class TurnTimelineView extends StatelessWidget {
  const TurnTimelineView({
    super.key,
    required this.blocks,
    this.isStreaming = false,
    this.totalElapsedMs,
    this.msgKeyId = '',
    this.compactStreamingFold = false,
  });

  final List<StreamTimelineBlock> blocks;
  final bool isStreaming;
  final int? totalElapsedMs;
  final String msgKeyId;
  final bool compactStreamingFold;

  static List<_TimelineSegment> _groupBlocks(List<StreamTimelineBlock> raw) {
    final List<StreamTimelineBlock> ordered =
        List<StreamTimelineBlock>.from(raw)
          ..sort((StreamTimelineBlock a, StreamTimelineBlock b) =>
              a.seq.compareTo(b.seq));
    final List<_TimelineSegment> out = <_TimelineSegment>[];
    final List<String> curThinking = <String>[];
    final List<StreamTimelineBlock> curTools = <StreamTimelineBlock>[];
    int curMs = 0;

    void flushProcess() {
      if (curThinking.isEmpty && curTools.isEmpty) {
        return;
      }
      out.add(
        _TimelineSegment.process(
          thinkingParts: List<String>.unmodifiable(curThinking),
          toolBlocks: List<StreamTimelineBlock>.unmodifiable(curTools),
          totalMs: curMs,
        ),
      );
      curThinking.clear();
      curTools.clear();
      curMs = 0;
    }

    for (final StreamTimelineBlock blk in ordered) {
      if (blk.kind == 'text') {
        if (blk.text.isEmpty) {
          continue;
        }
        flushProcess();
        out.add(_TimelineSegment.text(blk.text));
      } else if (blk.kind == 'thinking') {
        if (blk.text.trim().isNotEmpty) {
          curThinking.add(blk.text.trim());
        }
        if (blk.ms > 0) {
          curMs += blk.ms;
        }
      } else if (blk.kind == 'tool') {
        curTools.add(blk);
        if (blk.ms > 0) {
          curMs += blk.ms;
        }
      }
    }
    flushProcess();
    return out;
  }

  static String _formatToolBlockLine(StreamTimelineBlock blk) {
    final String rawName = blk.name.isNotEmpty ? blk.name : 'tool';
    final String status = blk.status.isNotEmpty ? blk.status : 'done';
    final String rawSummary = blk.effectiveSummary.trim();
    final TurnToolClassification cls = classifyToolStep(rawName, detail: rawSummary);
    final String displayName = formatConciseToolStepTitle(rawName, maxChars: 60);
    final String conciseSummary = dedupeToolStepSummary(
      displayName,
      sanitizeToolStepSummary(rawSummary, maxChars: 48),
    );
    final String tag = cls.badgeLabel;
    final String core = conciseSummary.isEmpty
        ? '$displayName ($status)'
        : '$displayName ($status): $conciseSummary';
    return tag.isNotEmpty ? '[$tag] $core' : core;
  }

  static String? _resolveStreamingHeaderLabel({
    required bool isStreaming,
    required bool compactStreamingFold,
    required List<StreamTimelineBlock> toolBlocks,
    required int? elapsedMs,
  }) {
    if (!isStreaming) {
      return null;
    }
    if (compactStreamingFold) {
      if (toolBlocks.isNotEmpty) {
        return '执行过程 · ${toolBlocks.length} 个步骤';
      }
      return '思考过程';
    }
    final String elapsedText =
        TurnProcessCollapsePanel.formatElapsedWhole(elapsedMs ?? 0);
    if (toolBlocks.isNotEmpty) {
      final StreamTimelineBlock active = toolBlocks.lastWhere(
        (StreamTimelineBlock b) => b.status == 'running',
        orElse: () => toolBlocks.last,
      );
      final TurnToolClassification cls = classifyToolStep(
        active.name,
        detail: active.effectiveSummary,
      );
      final String action = conciseActionSummaryForCategory(
        cls.category,
        fallbackTitle: active.name,
      );
      return '正在处理 · $elapsedText · $action';
    }
    return '思考中 · $elapsedText';
  }

  @override
  Widget build(BuildContext context) {
    final List<_TimelineSegment> segments = _groupBlocks(blocks);
    if (segments.isEmpty) {
      return const SizedBox.shrink();
    }
    final int processSegmentCount =
        segments.where((_TimelineSegment s) => !s.isText).length;

    return Column(
      key: msgKeyId.isNotEmpty
          ? Key('turn_timeline_view_$msgKeyId')
          : const Key('turn_timeline_view'),
      crossAxisAlignment: CrossAxisAlignment.start,
      children: <Widget>[
        for (int i = 0; i < segments.length; i += 1)
          Padding(
            padding: EdgeInsets.only(top: i == 0 ? 0 : 6),
            child: _buildSegment(
              context,
              segments[i],
              index: i,
              useTotalElapsed: processSegmentCount == 1,
            ),
          ),
      ],
    );
  }

  Widget _buildSegment(
    BuildContext context,
    _TimelineSegment seg, {
    required int index,
    required bool useTotalElapsed,
  }) {
    if (seg.isText) {
      return KeyedSubtree(
        key: Key('timeline_text_block_$index'),
        child: MarkdownMessageView(
          data: seg.text ?? '',
          selectable: false,
          isStreaming: isStreaming,
        ),
      );
    }
    final String summary = seg.thinkingParts.join('\n\n');
    final List<String> stepLines = seg.toolBlocks
        .map(_formatToolBlockLine)
        .toList(growable: false);
    final int? elapsed = seg.totalMs > 0
        ? seg.totalMs
        : (useTotalElapsed ? totalElapsedMs : null);
    final bool hasRunningTool = seg.toolBlocks.any(
      (StreamTimelineBlock b) => b.status == 'running',
    );
    final String? streamingHeaderLabel = _resolveStreamingHeaderLabel(
      isStreaming: isStreaming,
      compactStreamingFold: compactStreamingFold,
      toolBlocks: seg.toolBlocks,
      elapsedMs: elapsed,
    );
    return KeyedSubtree(
      key: Key('timeline_process_block_$index'),
      child: TurnProcessCollapsePanel(
        summary: summary,
        steps: stepLines,
        elapsedMs: elapsed,
        defaultExpanded: !compactStreamingFold && isStreaming && hasRunningTool,
        isStreaming: isStreaming,
        streamingHeaderLabel: streamingHeaderLabel,
      ),
    );
  }
}

import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/chat_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'composer_floating_popover.dart';

/// Compact ~228px anchored context telemetry popover (`BF-395`), replacing the old
/// centered `AlertDialog` and redundant "关闭" button:
/// - Anchors directly above (or cleanly below when near top edge) the trigger ring
/// - Tap outside dismisses immediately
/// - Row 1: `上下文 X%` + `used / window`
/// - Row 2: 4-segment wide rounded bar (25% per segment, 6px tall, 4px gap)
/// - Row 3: 2x2 frameless compact telemetry metrics
/// - Row 4: Single-row bottom action `压缩上下文`.
class ContextUsagePopover {
  const ContextUsagePopover._();

  static const double popoverWidth = 228.0;

  static String formatCount(int n) {
    if (n >= 1000000) {
      return '${(n / 1000000).toStringAsFixed(1)}M';
    }
    if (n >= 1000) {
      return '${(n / 1000).toStringAsFixed(1)}k';
    }
    return '$n';
  }

  static Future<void> show(
    BuildContext triggerContext, {
    required double ratio,
    required Color activeColor,
    required ContextUsage usage,
    VoidCallback? onCompact,
  }) async {
    final double safeRatio =
        (ratio.isNaN || ratio.isInfinite) ? 0.0 : ratio.clamp(0.0, 1.0);
    final bool hasContext = usage.hasKnownContext || safeRatio > 0.0;
    final String pctLabel = !hasContext
        ? '—'
        : (safeRatio > 0.0 && (safeRatio * 100).round() == 0
            ? '<1%'
            : '${(safeRatio * 100).round()}%');
    final String headerTitle = usage.contextSource == 'estimated'
        ? '上下文 $pctLabel（估算）'
        : '上下文 $pctLabel';
    final String usageText = usage.windowSize > 0
        ? (hasContext
            ? '${formatCount(usage.usedTokens)} / ${formatCount(usage.windowSize)}'
            : '— / ${formatCount(usage.windowSize)}')
        : (hasContext ? formatCount(usage.usedTokens) : '—');
    final String speedText = usage.tokensPerSec > 0
        ? '${usage.tokensPerSec.toStringAsFixed(1)} tok/s'
        : '—';
    final String ttftText = usage.ttftMs > 0 ? '${usage.ttftMs} ms' : '—';
    final String turnSec = usage.lastTurnDurationMs > 0
        ? '${(usage.lastTurnDurationMs / 1000).toStringAsFixed(1)}s'
        : '—';
    final double safeCache =
        (usage.cacheHitRatio.isNaN || usage.cacheHitRatio.isInfinite)
            ? 0.0
            : usage.cacheHitRatio.clamp(0.0, 1.0);
    final String cachePct = safeCache > 0
        ? '${(safeCache * 100).round()}%'
        : '—';

    await showComposerFloatingPopover<void>(
      triggerContext: triggerContext,
      width: popoverWidth,
      maxHeight: 280.0,
      align: ComposerPopoverAlign.right,
      cardKey: const Key('context_telemetry_popover'),
      barrierLabel: '关闭上下文浮层',
      builder: (BuildContext dialogContext) {
        final bool isDark = BfPalette.isDark(dialogContext);
        final Color primaryFg = BfPalette.textPrimary(isDark);
        final Color secondaryFg = BfPalette.textSecondary(isDark);
        final Color mutedFg = BfPalette.textMuted(isDark);

        return SingleChildScrollView(
          padding: const EdgeInsets.fromLTRB(12, 11, 12, 9),
          child: Column(
            mainAxisSize: MainAxisSize.min,
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: <Widget>[
              Row(
                children: <Widget>[
                  Flexible(
                    child: Text(
                      headerTitle,
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      style: TextStyle(
                        fontSize: 12.5,
                        fontWeight: FontWeight.w700,
                        color: primaryFg,
                      ),
                    ),
                  ),
                  const SizedBox(width: 6),
                  Flexible(
                    child: Align(
                      alignment: Alignment.centerRight,
                      child: Text(
                        usageText,
                        maxLines: 1,
                        overflow: TextOverflow.ellipsis,
                        textAlign: TextAlign.right,
                        style: TextStyle(
                          fontSize: 11,
                          fontFamily: 'monospace',
                          color: secondaryFg,
                        ),
                      ),
                    ),
                  ),
                ],
              ),
              const SizedBox(height: 8),
              BfSegmentedProgressBar(
                key: const Key('context_telemetry_segmented_bar'),
                ratio: safeRatio,
                segments: 4,
                height: 6.0,
                gap: 4.0,
                activeColor: activeColor,
              ),
              const SizedBox(height: 10),
              Row(
                children: <Widget>[
                  Expanded(
                    child: _FramelessMetric(
                      label: '输出速度',
                      value: speedText,
                      labelColor: mutedFg,
                      valueColor: primaryFg,
                    ),
                  ),
                  const SizedBox(width: 8),
                  Expanded(
                    child: _FramelessMetric(
                      label: '首字延迟',
                      value: ttftText,
                      labelColor: mutedFg,
                      valueColor: primaryFg,
                    ),
                  ),
                ],
              ),
              const SizedBox(height: 7),
              Row(
                children: <Widget>[
                  Expanded(
                    child: _FramelessMetric(
                      label: '本轮耗时',
                      value: turnSec,
                      labelColor: mutedFg,
                      valueColor: primaryFg,
                    ),
                  ),
                  const SizedBox(width: 8),
                  Expanded(
                    child: _FramelessMetric(
                      label: '缓存命中',
                      value: cachePct,
                      labelColor: mutedFg,
                      valueColor: primaryFg,
                    ),
                  ),
                ],
              ),
              if (onCompact != null) ...<Widget>[
                ComposerPopoverHairline(
                  isDark: isDark,
                  margin: const EdgeInsets.only(top: 9, bottom: 5),
                ),
                InkWell(
                  key: const Key('context_popover_compact_btn'),
                  borderRadius: BorderRadius.circular(8),
                  onTap: () {
                    Navigator.of(dialogContext).pop();
                    onCompact();
                  },
                  child: Padding(
                    padding: const EdgeInsets.symmetric(
                      vertical: 5,
                      horizontal: 4,
                    ),
                    child: Row(
                      mainAxisAlignment: MainAxisAlignment.center,
                      children: <Widget>[
                        BfLinearIcon(
                          BfIconKind.layers,
                          size: 13,
                          color: primaryFg,
                        ),
                        const SizedBox(width: 5),
                        Text(
                          '压缩上下文',
                          style: TextStyle(
                            fontSize: 12,
                            fontWeight: FontWeight.w600,
                            color: primaryFg,
                          ),
                        ),
                      ],
                    ),
                  ),
                ),
              ],
            ],
          ),
        );
      },
    );
  }
}

class _FramelessMetric extends StatelessWidget {
  const _FramelessMetric({
    required this.label,
    required this.value,
    required this.labelColor,
    required this.valueColor,
  });

  final String label;
  final String value;
  final Color labelColor;
  final Color valueColor;

  @override
  Widget build(BuildContext context) {
    return Column(
      crossAxisAlignment: CrossAxisAlignment.start,
      mainAxisSize: MainAxisSize.min,
      children: <Widget>[
        Text(
          label,
          maxLines: 1,
          overflow: TextOverflow.ellipsis,
          style: TextStyle(fontSize: 10.5, color: labelColor),
        ),
        const SizedBox(height: 1),
        Text(
          value,
          maxLines: 1,
          overflow: TextOverflow.ellipsis,
          style: TextStyle(
            fontSize: 12,
            fontWeight: FontWeight.w600,
            fontFamily: 'monospace',
            color: valueColor,
          ),
        ),
      ],
    );
  }
}

/// Vector context window ring indicator with strict NaN guard (`windowSize == 0 -> 0.0`)
/// and interactive telemetry popover (5-segment bar + tok/s + TTFT + turn duration + cache hit + `/compact`).
class ContextRingIndicator extends StatelessWidget {
  const ContextRingIndicator({
    super.key,
    required this.ratio,
    this.size = 22,
    this.usage,
    this.onCompact,
  });

  final double ratio;
  final double size;
  final ContextUsage? usage;
  final VoidCallback? onCompact;

  void _showTelemetryPopover(BuildContext ctx, double safeRatio, Color color) {
    ContextUsagePopover.show(
      ctx,
      ratio: safeRatio,
      activeColor: color,
      usage: usage ?? const ContextUsage(usedTokens: 0, windowSize: 0),
      onCompact: onCompact,
    );
  }

  @override
  Widget build(BuildContext context) {
    final double safeRatio =
        (ratio.isNaN || ratio.isInfinite) ? 0.0 : ratio.clamp(0.0, 1.0);
    final Color activeColor = safeRatio >= 0.85
        ? const Color(0xFFDC2626)
        : (safeRatio >= 0.65
            ? const Color(0xFFD97706)
            : Theme.of(context).colorScheme.primary);
    final Color trackColor = Theme.of(context).colorScheme.outlineVariant;
    final bool hasContext = (usage?.hasKnownContext ?? false) || safeRatio > 0.0;
    final String pctLabel = !hasContext
        ? '—'
        : (safeRatio > 0.0 && (safeRatio * 100).round() == 0
            ? '<1%'
            : '${(safeRatio * 100).round()}%');
    final bool isEstimated = usage?.contextSource == 'estimated';
    final String tooltipMsg = isEstimated
        ? '上下文占用 $pctLabel（估算，点击查看遥测与压缩）'
        : '上下文占用 $pctLabel（点击查看遥测与压缩）';

    final double hitSize = math.max(size, 28.0);
    return Tooltip(
      message: tooltipMsg,
      child: Builder(
        builder: (BuildContext triggerContext) => GestureDetector(
          behavior: HitTestBehavior.opaque,
          onTap: () =>
              _showTelemetryPopover(triggerContext, safeRatio, activeColor),
          child: SizedBox(
            width: hitSize,
            height: hitSize,
            child: Center(
              child: CustomPaint(
                size: Size(size, size),
                painter: _RingPainter(
                  ratio: safeRatio,
                  activeColor: activeColor,
                  trackColor: trackColor,
                ),
              ),
            ),
          ),
        ),
      ),
    );
  }
}

class _RingPainter extends CustomPainter {
  const _RingPainter({
    required this.ratio,
    required this.activeColor,
    required this.trackColor,
  });

  final double ratio;
  final Color activeColor;
  final Color trackColor;

  @override
  void paint(Canvas canvas, Size size) {
    final Offset center = Offset(size.width / 2, size.height / 2);
    final double radius = (size.width - 4) / 2;
    canvas.drawCircle(
      center,
      radius,
      Paint()
        ..color = trackColor
        ..style = PaintingStyle.stroke
        ..strokeWidth = 3,
    );
    if (ratio > 0) {
      canvas.drawArc(
        Rect.fromCircle(center: center, radius: radius),
        -math.pi / 2,
        2 * math.pi * ratio,
        false,
        Paint()
          ..color = activeColor
          ..style = PaintingStyle.stroke
          ..strokeCap = StrokeCap.round
          ..strokeWidth = 3,
      );
    }
  }

  @override
  bool shouldRepaint(covariant _RingPainter oldDelegate) =>
      oldDelegate.ratio != ratio ||
      oldDelegate.activeColor != activeColor ||
      oldDelegate.trackColor != trackColor;
}

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../theme/bf_ui_primitives.dart';

/// Displays an AI reply's relative completion timestamp (`已完成 · X 分钟前 · 待审阅`)
/// driven solely by C1's global single-timer [minuteClockProvider] (`BF-497`,
/// zero per-bubble timers, compliant with `G-idle-cpu-1pct`).
class RelativeCompletionTicker extends StatelessWidget {
  const RelativeCompletionTicker({
    super.key,
    required this.finishedAtMs,
    this.pendingReview = false,
    this.compact = false,
    this.textKey,
    this.style,
  });

  final int finishedAtMs;
  final bool pendingReview;
  final bool compact;
  final Key? textKey;
  final TextStyle? style;

  static bool _hasProviderScope(BuildContext context) {
    try {
      ProviderScope.containerOf(context, listen: false);
      return true;
    } on StateError {
      return false;
    }
  }

  Widget _buildWithNow(BuildContext context, int nowMs) {
    final String label = formatCompletedRelative(
      finishedAtMs,
      nowMs,
      pendingReview: pendingReview,
      compact: compact,
    );
    if (label.isEmpty) {
      return const SizedBox.shrink();
    }
    final bool isDark = BfPalette.isDark(context);
    final String exact = formatExactTimestamp(finishedAtMs);
    final TextStyle resolvedStyle = style ??
        TextStyle(
          fontSize: 10.5,
          fontWeight: pendingReview ? FontWeight.w600 : FontWeight.w500,
          color: pendingReview
              ? BfPalette.sky
              : BfPalette.textMuted(isDark),
        );

    final Widget content = Text(
      label,
      key: textKey,
      maxLines: 1,
      overflow: TextOverflow.ellipsis,
      style: resolvedStyle,
    );
    if (exact.isEmpty) {
      return content;
    }
    return Tooltip(
      message: exact,
      child: content,
    );
  }

  @override
  Widget build(BuildContext context) {
    if (finishedAtMs <= 0) {
      return const SizedBox.shrink();
    }
    if (!_hasProviderScope(context)) {
      return _buildWithNow(context, DateTime.now().millisecondsSinceEpoch);
    }
    return Consumer(
      builder: (BuildContext ctx, WidgetRef ref, Widget? _) {
        final int nowMs = ref.watch(minuteClockProvider);
        return _buildWithNow(ctx, nowMs);
      },
    );
  }
}

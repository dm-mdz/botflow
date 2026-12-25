// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/chat_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'tool_step_classifier.dart';

/// Embedded Browser / Desktop real-time stream & takeover preview card inside chat bubbles.
class ChatAppStreamCard extends StatelessWidget {
  const ChatAppStreamCard({
    super.key,
    required this.data,
    required this.onOpenRemote,
  });

  final ChatAppStreamData data;
  final VoidCallback onOpenRemote;

  @override
  Widget build(BuildContext context) {
    final ColorScheme scheme = Theme.of(context).colorScheme;
    final String title = data.isBrowser ? '内置浏览器' : '电脑';
    final String actionLabel = data.isBrowser
        ? (data.needsAction ? '接管浏览器' : '查看浏览器')
        : (data.needsAction ? '接管电脑' : '查看电脑');

    return Container(
      key: const Key('chat_app_stream_card'),
      margin: const EdgeInsets.only(top: 8),
      padding: const EdgeInsets.all(12),
      decoration: BoxDecoration(
        color: scheme.surface,
        borderRadius: BorderRadius.circular(14),
        border: Border.all(color: Theme.of(context).dividerColor),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            children: <Widget>[
              Icon(
                data.isBrowser
                    ? Icons.language_outlined
                    : Icons.desktop_windows_outlined,
                size: 16,
                color: scheme.primary,
              ),
              const SizedBox(width: 6),
              Expanded(
                child: Text(
                  '$title · ${data.deviceName}',
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: Theme.of(context)
                      .textTheme
                      .labelMedium
                      ?.copyWith(fontWeight: FontWeight.w700),
                ),
              ),
              const SizedBox(width: 6),
              Container(
                padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 2),
                decoration: BoxDecoration(
                  color: data.needsAction
                      ? const Color(0xFFFEF3C7)
                      : scheme.secondaryContainer,
                  borderRadius: BorderRadius.circular(999),
                ),
                child: Text(
                  data.heading,
                  style: TextStyle(
                    fontSize: 10.5,
                    fontWeight: FontWeight.w700,
                    color: data.needsAction
                        ? const Color(0xFF92400E)
                        : scheme.onSecondaryContainer,
                  ),
                ),
              ),
            ],
          ),
          const SizedBox(height: 6),
          Text(
            data.statusText,
            style: Theme.of(context).textTheme.bodySmall,
          ),
          const SizedBox(height: 8),
          GestureDetector(
            key: const Key('chat_app_stream_stage'),
            onTap: onOpenRemote,
            child: ClipRRect(
              borderRadius: BorderRadius.circular(10),
              child: AspectRatio(
                aspectRatio: 16 / 9,
                child: Container(
                  color: BfPalette.cardSubtle(BfPalette.isDark(context)),
                  alignment: Alignment.center,
                  child: data.thumbnailBytes != null &&
                          data.thumbnailBytes!.isNotEmpty
                      ? Image.memory(
                          data.thumbnailBytes!,
                          fit: BoxFit.cover,
                          gaplessPlayback: true,
                        )
                      : Column(
                          mainAxisSize: MainAxisSize.min,
                          children: <Widget>[
                            Icon(
                              data.isBrowser
                                  ? Icons.web_outlined
                                  : Icons.cast_connected_outlined,
                              size: 28,
                              color: scheme.primary,
                            ),
                            const SizedBox(height: 4),
                            Text(
                              data.urlOrDetail.isEmpty
                                  ? '点击进入实时远控画面'
                                  : data.urlOrDetail,
                              maxLines: 1,
                              overflow: TextOverflow.ellipsis,
                              style: Theme.of(context).textTheme.labelSmall,
                            ),
                          ],
                        ),
                ),
              ),
            ),
          ),
          const SizedBox(height: 8),
          Align(
            alignment: Alignment.centerRight,
            child: FilledButton.tonalIcon(
              key: const Key('chat_app_stream_open_btn'),
              onPressed: onOpenRemote,
              icon: const Icon(Icons.open_in_full_outlined, size: 15),
              label: Text(actionLabel),
            ),
          ),
        ],
      ),
    );
  }
}

/// Expandable historical thinking summary & tool-step process panel,
/// 1:1 aligned with Desktop `TurnProcessPanel.svelte` (`BF-392`):
/// - Minimalist transparent inline header (`用时 6s >`), zero brain-gear icon or heavy box
/// - Expanded body uses a clean left accent line with muted thought text & steps.
class TurnProcessCollapsePanel extends StatefulWidget {
  const TurnProcessCollapsePanel({
    super.key,
    required this.summary,
    required this.steps,
    this.elapsedMs,
    this.defaultExpanded = false,
    this.isStreaming = false,
    this.streamingHeaderLabel,
  });

  final String summary;
  final List<String> steps;
  final int? elapsedMs;
  final bool defaultExpanded;
  final bool isStreaming;
  final String? streamingHeaderLabel;

  static bool shouldShow({
    required String? summary,
    required List<String> steps,
    required int? elapsedMs,
  }) {
    return (summary?.trim().isNotEmpty ?? false) ||
        steps.isNotEmpty ||
        (elapsedMs ?? 0) >= 1000;
  }

  /// Whole-second duration aligned with Desktop `turn-process-model.ts` (`6s`, `1m 5s`).
  static String formatElapsedWhole(int ms) {
    final int totalSec = ms <= 0 ? 0 : (ms ~/ 1000);
    if (totalSec < 60) {
      return '${totalSec}s';
    }
    final int min = totalSec ~/ 60;
    final int sec = totalSec % 60;
    return '${min}m ${sec}s';
  }

  /// Precision duration (`3.4s`, `1m 5s`) preserved for terminal live-stream elapsed badges.
  static String formatElapsed(int ms) {
    final int clamped = ms < 0 ? 0 : ms;
    if (clamped < 60000) {
      return '${(clamped / 1000.0).toStringAsFixed(1)}s';
    }
    final int totalSec = clamped ~/ 1000;
    final int min = totalSec ~/ 60;
    final int sec = totalSec % 60;
    return '${min}m ${sec}s';
  }

  /// Desktop-aligned completed header label (`用时 6s` / `已完成 N 个步骤` / `思考与执行过程`).
  static String formatCompletedLabel({
    required int? elapsedMs,
    required int stepCount,
  }) {
    if (elapsedMs != null && elapsedMs >= 1000) {
      return '用时 ${formatElapsedWhole(elapsedMs)}';
    }
    if (stepCount > 0) {
      return '已完成 $stepCount 个步骤';
    }
    return '思考与执行过程';
  }

  @override
  State<TurnProcessCollapsePanel> createState() =>
      _TurnProcessCollapsePanelState();
}

class _TurnProcessCollapsePanelState extends State<TurnProcessCollapsePanel> {
  late bool _expanded;
  bool _userToggled = false;

  @override
  void initState() {
    super.initState();
    _expanded = widget.defaultExpanded;
  }

  @override
  void didUpdateWidget(covariant TurnProcessCollapsePanel oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (_userToggled) return;
    if (oldWidget.defaultExpanded != widget.defaultExpanded) {
      _expanded = widget.defaultExpanded;
    } else if (oldWidget.isStreaming && !widget.isStreaming) {
      _expanded = false;
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color lineColor = BfPalette.border(isDark);
    final bool hasBody =
        widget.summary.trim().isNotEmpty || widget.steps.isNotEmpty;
    final String customStreaming = (widget.streamingHeaderLabel ?? '').trim();
    final String headerText = (widget.isStreaming && customStreaming.isNotEmpty)
        ? sanitizeSingleLineText(customStreaming, maxChars: 64)
        : TurnProcessCollapsePanel.formatCompletedLabel(
            elapsedMs: widget.elapsedMs,
            stepCount: widget.steps.length,
          );

    return Padding(
      key: const Key('turn_process_panel'),
      padding: const EdgeInsets.only(top: 2, bottom: 6),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          InkWell(
            key: const Key('turn_process_toggle'),
            borderRadius: BorderRadius.circular(6),
            onTap: hasBody
                ? () => setState(() {
                      _userToggled = true;
                      _expanded = !_expanded;
                    })
                : null,
            child: Padding(
              padding: const EdgeInsets.symmetric(vertical: 2, horizontal: 2),
              child: Row(
                mainAxisSize: MainAxisSize.min,
                children: <Widget>[
                  Flexible(
                    child: Text(
                      headerText,
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      style: TextStyle(
                        fontSize: 12.5,
                        fontWeight: FontWeight.w500,
                        color: mutedFg,
                      ),
                    ),
                  ),
                  if (hasBody) ...<Widget>[
                    const SizedBox(width: 4),
                    BfLinearIcon(
                      _expanded
                          ? BfIconKind.chevronDown
                          : BfIconKind.chevronRight,
                      size: 13,
                      color: mutedFg,
                    ),
                  ],
                ],
              ),
            ),
          ),
          if (_expanded && hasBody)
            Container(
              key: const Key('turn_process_steps_body'),
              margin: const EdgeInsets.only(top: 6, left: 2),
              padding: const EdgeInsets.only(left: 10, top: 2, bottom: 2),
              decoration: BoxDecoration(
                border: Border(left: BorderSide(color: lineColor, width: 2)),
              ),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  if (widget.summary.trim().isNotEmpty)
                    Text(
                      widget.summary.trim(),
                      style: TextStyle(
                        fontSize: 12.5,
                        height: 1.55,
                        color: secondaryFg,
                      ),
                    ),
                  for (int i = 0; i < widget.steps.length; i++)
                    Padding(
                      padding: EdgeInsets.only(
                        top: (i == 0 && widget.summary.trim().isEmpty) ? 0 : 4,
                      ),
                      child: Row(
                        crossAxisAlignment: CrossAxisAlignment.start,
                        children: <Widget>[
                          Text(
                            '${i + 1}. ',
                            style: TextStyle(
                              fontSize: 11.5,
                              color: mutedFg,
                              fontFamily: 'monospace',
                            ),
                          ),
                          Expanded(
                            child: Text(
                              sanitizeSingleLineText(
                                stripRawToolOutputSuffix(widget.steps[i]),
                                maxChars: 96,
                              ),
                              maxLines: 1,
                              overflow: TextOverflow.ellipsis,
                              style: TextStyle(
                                fontSize: 11.5,
                                height: 1.4,
                                color: secondaryFg,
                                fontFamily: 'monospace',
                              ),
                            ),
                          ),
                        ],
                      ),
                    ),
                ],
              ),
            ),
        ],
      ),
    );
  }
}

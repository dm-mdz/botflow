// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/stream_timeline_models.dart';
import '../theme/bf_ui_primitives.dart';

/// Collapsible single-line gray divider for `BF-490` seamless session handoffs
/// (`msg_kind == 'session_handoff'` & `card_json = {kind:'handoff', summary, old_sess, new_sess, reason}`).
class HandoffDivider extends StatefulWidget {
  const HandoffDivider({
    super.key,
    required this.card,
    this.fallbackContent = '',
  });

  final SessionHandoffCard card;
  final String fallbackContent;

  static String shortenSessionId(String id) {
    final String trimmed = id.trim();
    if (trimmed.isEmpty) {
      return '—';
    }
    if (trimmed.length <= 14) {
      return trimmed;
    }
    return '${trimmed.substring(0, 6)}…${trimmed.substring(trimmed.length - 4)}';
  }

  @override
  State<HandoffDivider> createState() => _HandoffDividerState();
}

class _HandoffDividerState extends State<HandoffDivider> {
  bool _expanded = false;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color lineColor = BfPalette.border(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final SessionHandoffCard card = widget.card;
    final int idTag = card.msgId > 0 ? card.msgId : card.convSeq;
    final String summaryText = card.summary.trim().isNotEmpty
        ? card.summary.trim()
        : widget.fallbackContent.trim();
    final bool hasSessions =
        card.oldSess.trim().isNotEmpty || card.newSess.trim().isNotEmpty;

    return Padding(
      key: Key('msg_handoff_divider_$idTag'),
      padding: const EdgeInsets.symmetric(vertical: 10),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            children: <Widget>[
              Expanded(child: Container(height: 1, color: lineColor)),
              const SizedBox(width: 8),
              Flexible(
                flex: 0,
                child: GestureDetector(
                  key: Key('msg_handoff_toggle_$idTag'),
                  behavior: HitTestBehavior.opaque,
                  onTap: () => setState(() => _expanded = !_expanded),
                  child: Container(
                    padding: const EdgeInsets.symmetric(
                      horizontal: 10,
                      vertical: 4,
                    ),
                    decoration: BoxDecoration(
                      color: BfPalette.cardSubtle(isDark),
                      borderRadius: BorderRadius.circular(999),
                      border: Border.all(color: lineColor),
                    ),
                    child: Row(
                      mainAxisSize: MainAxisSize.min,
                      children: <Widget>[
                        Text(
                          '已交接新会话（${card.reasonLabel}）',
                          style: TextStyle(fontSize: 11.5, color: mutedFg),
                        ),
                        Text(
                          ' · ',
                          style: TextStyle(fontSize: 11.5, color: mutedFg),
                        ),
                        Text(
                          _expanded ? '收起摘要' : '查看摘要',
                          style: const TextStyle(
                            fontSize: 11.5,
                            fontWeight: FontWeight.w600,
                            color: BfPalette.sky,
                          ),
                        ),
                        const SizedBox(width: 3),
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
              ),
              const SizedBox(width: 8),
              Expanded(child: Container(height: 1, color: lineColor)),
            ],
          ),
          if (_expanded)
            Container(
              key: Key('msg_handoff_summary_$idTag'),
              margin: const EdgeInsets.only(top: 8),
              padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 10),
              decoration: BoxDecoration(
                color: BfPalette.cardSubtle(isDark),
                borderRadius: BorderRadius.circular(12),
                border: Border.all(color: lineColor),
              ),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  if (hasSessions) ...<Widget>[
                    Row(
                      mainAxisSize: MainAxisSize.min,
                      children: <Widget>[
                        Text(
                          '会话切换',
                          style: TextStyle(
                            fontSize: 11,
                            fontWeight: FontWeight.w600,
                            color: mutedFg,
                          ),
                        ),
                        const SizedBox(width: 8),
                        Text(
                          '${HandoffDivider.shortenSessionId(card.oldSess)} → ${HandoffDivider.shortenSessionId(card.newSess)}',
                          style: TextStyle(
                            fontSize: 11,
                            fontFamily: 'monospace',
                            color: secondaryFg,
                          ),
                        ),
                      ],
                    ),
                    const SizedBox(height: 6),
                  ],
                  Text(
                    summaryText.isNotEmpty ? summaryText : '暂无交接摘要',
                    style: TextStyle(
                      fontSize: 12.5,
                      height: 1.5,
                      color: secondaryFg,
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

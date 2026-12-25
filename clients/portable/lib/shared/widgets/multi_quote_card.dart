// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../theme/bf_ui_primitives.dart';
import 'message_quote_widgets.dart';

/// Compact aggregated multi-quote card rendered when a merged assistant reply
/// covers `>= 2` valid user messages (`fed_msg_ids`, `BF-554`).
class MultiQuoteCard extends StatefulWidget {
  const MultiQuoteCard({
    super.key,
    required this.quotes,
    required this.msgKeyId,
    this.onJumpToQuote,
  });

  final List<ResolvedMessageQuote> quotes;
  final String msgKeyId;
  final ValueChanged<ResolvedMessageQuote>? onJumpToQuote;

  @override
  State<MultiQuoteCard> createState() => _MultiQuoteCardState();
}

class _MultiQuoteCardState extends State<MultiQuoteCard> {
  bool _expanded = false;

  String _itemTitle(ResolvedMessageQuote q) {
    if (q.snippet.isNotEmpty) {
      return q.sender.isNotEmpty ? '${q.sender}：${q.snippet}' : q.snippet;
    }
    return q.sender.isNotEmpty ? q.sender : '历史消息 #${q.msgId ?? q.convSeq ?? 0}';
  }

  @override
  Widget build(BuildContext context) {
    if (widget.quotes.isEmpty) return const SizedBox.shrink();
    final bool isDark = BfPalette.isDark(context);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final Color borderColor = BfPalette.border(isDark);
    final int count = widget.quotes.length;

    return Container(
      key: Key('msg_multi_quote_card_${widget.msgKeyId}'),
      width: double.infinity,
      margin: const EdgeInsets.only(bottom: 6),
      child: ClipRRect(
        borderRadius: const BorderRadius.only(
          topRight: Radius.circular(8),
          bottomRight: Radius.circular(8),
          topLeft: Radius.circular(2),
          bottomLeft: Radius.circular(2),
        ),
        child: Container(
          padding: const EdgeInsets.fromLTRB(9, 6, 10, 6),
          decoration: BoxDecoration(
            color: BfPalette.cardSubtle(isDark).withValues(alpha: isDark ? 0.9 : 0.85),
            border: const Border(left: BorderSide(color: BfPalette.sky, width: 2.5)),
          ),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            mainAxisSize: MainAxisSize.min,
            children: <Widget>[
              GestureDetector(
                key: Key('msg_multi_quote_toggle_${widget.msgKeyId}'),
                behavior: HitTestBehavior.opaque,
                onTap: () => setState(() => _expanded = !_expanded),
                child: Row(
                  children: <Widget>[
                    Text(
                      '回复 $count 条消息',
                      style: TextStyle(fontSize: 11.5, fontWeight: FontWeight.w600, color: secondaryFg),
                    ),
                    const SizedBox(width: 6),
                    Container(
                      padding: const EdgeInsets.symmetric(horizontal: 5, vertical: 1),
                      decoration: BoxDecoration(
                        color: BfPalette.sky.withValues(alpha: 0.14),
                        borderRadius: BorderRadius.circular(999),
                      ),
                      child: Text(
                        '+${count - 1} 条',
                        style: const TextStyle(fontSize: 10, fontWeight: FontWeight.w600, color: BfPalette.sky),
                      ),
                    ),
                    const Spacer(),
                    BfLinearIcon(
                      _expanded ? BfIconKind.chevronDown : BfIconKind.chevronRight,
                      size: 12,
                      color: mutedFg,
                    ),
                  ],
                ),
              ),
              if (!_expanded) ...<Widget>[
                const SizedBox(height: 2),
                Text(
                  _itemTitle(widget.quotes.first),
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(fontSize: 11.5, height: 1.35, color: mutedFg),
                ),
              ] else ...<Widget>[
                const SizedBox(height: 6),
                Column(
                  key: Key('msg_multi_quote_list_${widget.msgKeyId}'),
                  crossAxisAlignment: CrossAxisAlignment.stretch,
                  children: <Widget>[
                    for (int i = 0; i < count; i += 1)
                      InkWell(
                        key: Key('msg_multi_quote_item_${widget.msgKeyId}_${widget.quotes[i].msgId ?? i}'),
                        borderRadius: BorderRadius.circular(6),
                        onTap: (widget.onJumpToQuote != null && widget.quotes[i].canJump)
                            ? () => widget.onJumpToQuote!(widget.quotes[i])
                            : null,
                        child: Container(
                          padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 4),
                          margin: EdgeInsets.only(top: i == 0 ? 0 : 4),
                          decoration: BoxDecoration(
                            color: BfPalette.card(isDark).withValues(alpha: 0.65),
                            borderRadius: BorderRadius.circular(6),
                            border: Border.all(color: borderColor),
                          ),
                          child: Text(
                            _itemTitle(widget.quotes[i]),
                            maxLines: 2,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(fontSize: 11.5, height: 1.35, color: secondaryFg),
                          ),
                        ),
                      ),
                  ],
                ),
              ],
            ],
          ),
        ),
      ),
    );
  }
}

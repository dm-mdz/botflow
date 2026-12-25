import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/chat_models.dart';
import '../theme/bf_ui_primitives.dart';

/// Compact queued-pending strip (`BF-700`) with tap-to-expand full draft text,
/// attachment summary, and enqueue timestamp — bounded cleanly by available
/// visible height (excluding open IME `viewInsets.bottom`) so simultaneous
/// multi-item expansion never overflows or hides the composer.
class ChatOfflinePendingStrip extends StatefulWidget {
  const ChatOfflinePendingStrip({
    super.key,
    required this.items,
    required this.execOnline,
    this.availableHeight,
    required this.onPromoteItem,
    required this.onWithdrawItem,
    required this.onWithdrawAll,
  });

  final List<QueuedMessage> items;
  final bool execOnline;
  /// Post-Scaffold post-SafeArea post-IME available body height measured via
  /// `LayoutBuilder` in [PhoneFullscreenChatView] (`B2`).
  final double? availableHeight;
  final ValueChanged<QueuedMessage> onPromoteItem;
  final ValueChanged<QueuedMessage> onWithdrawItem;
  final VoidCallback onWithdrawAll;

  @override
  State<ChatOfflinePendingStrip> createState() =>
      _ChatOfflinePendingStripState();
}

class _ChatOfflinePendingStripState extends State<ChatOfflinePendingStrip> {
  final Set<String> _expandedKeys = <String>{};

  static String _itemKeyOf(QueuedMessage item) =>
      item.msgId > 0 ? 'm_${item.msgId}' : 'q_${item.queueId}';

  static String _legacyIdOf(QueuedMessage item) =>
      item.msgId > 0 ? '${item.msgId}' : item.queueId;

  static String _formatEnqueuedTime(int ms) {
    if (ms <= 0) {
      return '';
    }
    final int safeMs = ms > 8640000000000000 ? ms ~/ 1000 : ms;
    if (safeMs <= 0 || safeMs > 8640000000000000) {
      return '';
    }
    final DateTime dt = DateTime.fromMillisecondsSinceEpoch(safeMs);
    final DateTime now = DateTime.now();
    final String hh = dt.hour.toString().padLeft(2, '0');
    final String mm = dt.minute.toString().padLeft(2, '0');
    if (dt.year == now.year && dt.month == now.month && dt.day == now.day) {
      final String ss = dt.second.toString().padLeft(2, '0');
      return '$hh:$mm:$ss';
    }
    return '${dt.month}/${dt.day} $hh:$mm';
  }

  @override
  void didUpdateWidget(covariant ChatOfflinePendingStrip oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (_expandedKeys.isNotEmpty) {
      final Set<String> liveKeys =
          widget.items.map(_itemKeyOf).toSet();
      _expandedKeys.removeWhere((String k) => !liveKeys.contains(k));
    }
  }

  void _toggle(String itemKey) {
    setState(() {
      if (!_expandedKeys.remove(itemKey)) {
        _expandedKeys.add(itemKey);
      }
    });
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final MediaQueryData mq = MediaQuery.of(context);
    final double availH = (widget.availableHeight ??
            (mq.size.height - mq.viewInsets.bottom - mq.padding.vertical))
        .clamp(180.0, 1200.0);
    final double ratioCap = (availH * 0.30).clamp(96.0, 220.0);
    final double safeRemainingCap = (availH - 252.0).clamp(56.0, 220.0);
    final double maxStripHeight = math.min(ratioCap, safeRemainingCap);

    return ConstrainedBox(
      key: const Key('phone_offline_pending_strip'),
      constraints: BoxConstraints(maxHeight: maxStripHeight),
      child: Container(
        margin: const EdgeInsets.fromLTRB(12, 0, 12, 6),
        padding: const EdgeInsets.fromLTRB(12, 7, 10, 7),
      decoration: BoxDecoration(
        color: BfPalette.card(isDark),
        borderRadius: BorderRadius.circular(12),
        border: Border.all(
          color: (widget.execOnline ? BfPalette.sky : BfPalette.amber)
              .withValues(alpha: 0.45),
        ),
      ),
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            children: <Widget>[
              BfLinearIcon(
                BfIconKind.clock,
                size: 14,
                color: widget.execOnline ? BfPalette.sky : BfPalette.amber,
              ),
              const SizedBox(width: 7),
              Expanded(
                child: Text(
                  widget.execOnline
                      ? '排队待发 · ${widget.items.length} 条消息'
                      : '执行机离线 · ${widget.items.length} 条待发消息（上线自动发送）',
                  style: TextStyle(
                    fontSize: 12,
                    fontWeight: FontWeight.w600,
                    color: primaryFg,
                  ),
                ),
              ),
              TextButton(
                key: const Key('offline_pending_withdraw_btn'),
                style: TextButton.styleFrom(
                  padding:
                      const EdgeInsets.symmetric(horizontal: 8, vertical: 2),
                  minimumSize: Size.zero,
                  tapTargetSize: MaterialTapTargetSize.shrinkWrap,
                ),
                onPressed: widget.onWithdrawAll,
                child: const Text('全部撤回', style: TextStyle(fontSize: 11.5)),
              ),
            ],
          ),
          Flexible(
            child: SingleChildScrollView(
              key: const Key('offline_pending_scroll_view'),
              child: Column(
                mainAxisSize: MainAxisSize.min,
                crossAxisAlignment: CrossAxisAlignment.stretch,
                children: <Widget>[
                  for (final QueuedMessage item in widget.items)
                    _buildQueuedItem(item, isDark, primaryFg, secondaryFg),
                ],
              ),
            ),
          ),
        ],
      ),
      ),
    );
  }

  Widget _buildQueuedItem(
    QueuedMessage item,
    bool isDark,
    Color primaryFg,
    Color secondaryFg,
  ) {
    final String itemKey = _itemKeyOf(item);
    final String legacyId = _legacyIdOf(item);
    final bool expanded = _expandedKeys.contains(itemKey);
    final String trimmed = item.text.trim();
    final String preview = trimmed.isNotEmpty ? trimmed : '[附件消息]';
    final String enqueuedLabel = _formatEnqueuedTime(item.enqueuedAtMs);

    return Padding(
      padding: const EdgeInsets.only(top: 5),
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            key: Key('queued_pending_item_$legacyId'),
            children: <Widget>[
              Expanded(
                child: Material(
                  color: Colors.transparent,
                  child: InkWell(
                    key: Key('queued_pending_toggle_$itemKey'),
                    borderRadius: BorderRadius.circular(8),
                    onTap: () => _toggle(itemKey),
                    child: Padding(
                      padding: const EdgeInsets.symmetric(
                        horizontal: 2,
                        vertical: 3,
                      ),
                      child: Row(
                        children: <Widget>[
                          BfLinearIcon(
                            expanded
                                ? BfIconKind.chevronDown
                                : BfIconKind.chevronRight,
                            size: 12,
                            color: secondaryFg,
                          ),
                          const SizedBox(width: 4),
                          Expanded(
                            child: Text(
                              preview,
                              maxLines: 1,
                              overflow: TextOverflow.ellipsis,
                              style: TextStyle(
                                fontSize: 11.5,
                                color: expanded ? primaryFg : secondaryFg,
                                fontWeight: expanded
                                    ? FontWeight.w500
                                    : FontWeight.w400,
                              ),
                            ),
                          ),
                          if (!expanded && item.attachments.isNotEmpty) ...<Widget>[
                            const SizedBox(width: 5),
                            Container(
                              padding: const EdgeInsets.symmetric(
                                horizontal: 5,
                                vertical: 1,
                              ),
                              decoration: BoxDecoration(
                                color: BfPalette.cardSubtle(isDark),
                                borderRadius: BorderRadius.circular(999),
                              ),
                              child: Row(
                                mainAxisSize: MainAxisSize.min,
                                children: <Widget>[
                                  BfLinearIcon(
                                    BfIconKind.paperclip,
                                    size: 10,
                                    color: secondaryFg,
                                  ),
                                  const SizedBox(width: 2),
                                  Text(
                                    '${item.attachments.length}',
                                    style: TextStyle(
                                      fontSize: 10,
                                      color: secondaryFg,
                                    ),
                                  ),
                                ],
                              ),
                            ),
                          ],
                        ],
                      ),
                    ),
                  ),
                ),
              ),
              if (widget.execOnline && item.msgId > 0) ...<Widget>[
                const SizedBox(width: 6),
                TextButton(
                  key: Key('queued_promote_btn_${item.msgId}'),
                  style: TextButton.styleFrom(
                    padding:
                        const EdgeInsets.symmetric(horizontal: 7, vertical: 2),
                    minimumSize: Size.zero,
                    tapTargetSize: MaterialTapTargetSize.shrinkWrap,
                  ),
                  onPressed: () => widget.onPromoteItem(item),
                  child: const Text('插队', style: TextStyle(fontSize: 11.5)),
                ),
              ],
              const SizedBox(width: 4),
              TextButton(
                key: Key('queued_withdraw_btn_$legacyId'),
                style: TextButton.styleFrom(
                  padding:
                      const EdgeInsets.symmetric(horizontal: 7, vertical: 2),
                  minimumSize: Size.zero,
                  tapTargetSize: MaterialTapTargetSize.shrinkWrap,
                ),
                onPressed: () => widget.onWithdrawItem(item),
                child: const Text('撤回', style: TextStyle(fontSize: 11.5)),
              ),
            ],
          ),
          ClipRect(
            child: AnimatedSize(
              duration: const Duration(milliseconds: 160),
              curve: Curves.easeOutCubic,
              alignment: Alignment.topCenter,
              child: expanded
                  ? Container(
                      key: Key('queued_pending_detail_$itemKey'),
                      margin: const EdgeInsets.fromLTRB(16, 4, 4, 2),
                      padding: const EdgeInsets.all(8),
                      decoration: BoxDecoration(
                        color: BfPalette.cardElevated(isDark),
                        borderRadius: BorderRadius.circular(8),
                        border: Border.all(color: BfPalette.border(isDark)),
                      ),
                      child: Column(
                        mainAxisSize: MainAxisSize.min,
                        crossAxisAlignment: CrossAxisAlignment.start,
                        children: <Widget>[
                          Text(
                            trimmed.isNotEmpty ? trimmed : '[附件消息]',
                            style: TextStyle(
                              fontSize: 12,
                              color: primaryFg,
                              height: 1.4,
                            ),
                          ),
                          if (item.attachments.isNotEmpty) ...<Widget>[
                            const SizedBox(height: 6),
                            Wrap(
                              key: Key('queued_pending_atts_$itemKey'),
                              spacing: 6,
                              runSpacing: 5,
                              children: <Widget>[
                                for (final ChatAttachmentRef att
                                    in item.attachments)
                                  Container(
                                    padding: const EdgeInsets.symmetric(
                                      horizontal: 7,
                                      vertical: 3,
                                    ),
                                    decoration: BoxDecoration(
                                      color: BfPalette.card(isDark),
                                      borderRadius: BorderRadius.circular(7),
                                      border: Border.all(
                                        color: BfPalette.border(isDark),
                                      ),
                                    ),
                                    child: Row(
                                      mainAxisSize: MainAxisSize.min,
                                      children: <Widget>[
                                        BfLinearIcon(
                                          BfIconKind.paperclip,
                                          size: 11,
                                          color: secondaryFg,
                                        ),
                                        const SizedBox(width: 4),
                                        Flexible(
                                          child: Text(
                                            att.fileName,
                                            maxLines: 1,
                                            overflow: TextOverflow.ellipsis,
                                            style: TextStyle(
                                              fontSize: 11,
                                              color: primaryFg,
                                            ),
                                          ),
                                        ),
                                        if (att.sizeBytes > 0) ...<Widget>[
                                          const SizedBox(width: 4),
                                          Text(
                                            att.formattedSize,
                                            style: TextStyle(
                                              fontSize: 10,
                                              color: secondaryFg,
                                            ),
                                          ),
                                        ],
                                      ],
                                    ),
                                  ),
                              ],
                            ),
                          ],
                          if (enqueuedLabel.isNotEmpty) ...<Widget>[
                            const SizedBox(height: 5),
                            Text(
                              '排队于 $enqueuedLabel',
                              style: TextStyle(
                                fontSize: 10.5,
                                color: secondaryFg,
                              ),
                            ),
                          ],
                        ],
                      ),
                    )
                  : const SizedBox.shrink(),
            ),
          ),
        ],
      ),
    );
  }
}

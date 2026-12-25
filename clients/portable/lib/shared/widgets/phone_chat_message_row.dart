// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/account_state.dart';
import '../state/chat_state.dart';
import '../state/stream_timeline_models.dart';
import '../state/system_notice_prefs_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'account_avatar.dart';
import 'chat_attachment_card.dart';
import 'chat_continue_bar.dart';
import 'chat_stream_and_process.dart';
import 'live_phase_status_line.dart';
import 'markdown_message_view.dart';
import 'message_quote_widgets.dart';
import 'plush_avatar.dart';
import 'relative_time_ticker.dart';
import 'system_notice_card.dart';
import 'turn_timeline_view.dart';

part 'tablet_chat_message_row.dart';

Widget _buildAssistantAvatar({
  required BotItem? senderBot,
  required bool isDark,
  required Color secondaryFg,
}) {
  if (senderBot != null) {
    return PlushAvatar(
      accentColor: Color(senderBot.accentColorValue),
      label: senderBot.name,
      avatarJson: senderBot.avatarJson,
      size: 24,
      isManager: senderBot.isManager,
    );
  }
  return Container(
    width: 24,
    height: 24,
    decoration: BoxDecoration(color: BfPalette.cardSubtle(isDark), shape: BoxShape.circle),
    alignment: Alignment.center,
    child: BfLinearIcon(BfIconKind.bot, size: 13, color: secondaryFg),
  );
}

Widget _buildSourceConvChip(String label, bool isDark, {VoidCallback? onTap}) {
  final Widget pill = Container(
    margin: const EdgeInsets.only(left: 6), padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 1),
    decoration: BoxDecoration(color: BfPalette.cardSubtle(isDark), borderRadius: BorderRadius.circular(999)),
    child: Text(label, maxLines: 1, overflow: TextOverflow.ellipsis, style: TextStyle(fontSize: 10, color: BfPalette.textSecondary(isDark))),
  );
  return onTap != null ? GestureDetector(onTap: onTap, child: pill) : pill;
}

Widget _buildBotBodyColumn({
  required ChatMessage message,
  required TurnStreamSnapshot? liveStream,
  required Widget? quoteWidget,
  required bool useTimelineBlocks,
  required List<StreamTimelineBlock> effectiveBlocks,
  required bool showProcessPanel,
  required String effectiveContent,
  required bool isDark,
  required Color secondaryFg,
  required bool showCompletedRelative,
  required int effectiveFinishedMs,
  required bool pendingReview,
  required VoidCallback? onOpenStreamRemote,
  required VoidCallback? onCopy,
  required VoidCallback? onQuote,
  required VoidCallback? onRetry,
  VoidCallback? onContinue,
}) {
  final bool hasProcessDetails =
      (message.thinkingSummary?.trim().isNotEmpty ?? false) ||
          message.processSteps.isNotEmpty ||
          effectiveBlocks.isNotEmpty;
  final bool showCollapsePanel =
      showProcessPanel && (!message.isStreamingStatus || hasProcessDetails);
  return Column(
      crossAxisAlignment: CrossAxisAlignment.start,
      children: <Widget>[
        if (quoteWidget != null) quoteWidget,
        if (message.isStreamingStatus)
          LivePhaseStatusLine(
            snapshot: LivePhaseStatusLine.resolveSnapshot(
              message: message,
              liveStream: liveStream,
              effectiveContent: effectiveContent,
            ),
            hasContent: effectiveContent.trim().isNotEmpty,
            hasDetails: hasProcessDetails,
          ),
        if (useTimelineBlocks)
          TurnTimelineView(
            blocks: effectiveBlocks,
            isStreaming: message.isStreamingStatus,
            totalElapsedMs: message.elapsedMs,
            msgKeyId: message.clientMsgId,
            compactStreamingFold: true,
          )
        else ...<Widget>[
          if (showCollapsePanel)
            TurnProcessCollapsePanel(
              summary: message.thinkingSummary ?? '',
              steps: message.processSteps,
              elapsedMs: message.elapsedMs,
              isStreaming: message.isStreamingStatus,
            ),
          if (effectiveContent.isNotEmpty)
            MarkdownMessageView(
              data: effectiveContent,
              selectable: false,
              isStreaming: message.isStreamingStatus,
            ),
        ],
        if (message.attachments.isNotEmpty) ...<Widget>[
          if (effectiveContent.isNotEmpty ||
              quoteWidget != null ||
              useTimelineBlocks ||
              showCollapsePanel ||
              message.isStreamingStatus)
            const SizedBox(height: 8),
          Wrap(
            key: Key('bubble_attachments_${message.clientMsgId}'),
            spacing: 8,
            runSpacing: 8,
            children: message.attachments.map((ChatAttachmentRef a) => ChatAttachmentCard(att: a)).toList(),
          ),
        ],
        if (message.appStreamCard != null)
          ChatAppStreamCard(data: message.appStreamCard!, onOpenRemote: onOpenStreamRemote ?? () {}),
        if (!message.isStreamingStatus) ...<Widget>[
          if (message.isAbortedOrInterrupted || message.isErrorStatus)
            ChatAbortedStatusRow(message: message, onContinue: onContinue),
          if (onCopy != null || onQuote != null || onRetry != null || showCompletedRelative)
            ChatReplyActionBar(
              msgKeyId: message.clientMsgId,
              onCopy: onCopy,
              onQuote: onQuote,
              onRetry: onRetry,
              trailing: showCompletedRelative
                  ? RelativeCompletionTicker(
                      finishedAtMs: effectiveFinishedMs,
                      pendingReview: pendingReview,
                      textKey: Key('msg_completed_rel_bottom_${message.clientMsgId}'),
                    )
                  : null,
            ),
        ],
      ],
    );
}

/// Resolves effective completion timestamp aligned with Desktop `resolveMsgCompletedAtMs`:
/// prefers explicit `overrideFinishedAtMs` / `message.finishedAtMs`, falling back to
/// `createdAtMs + max(0, elapsedMs)` for historical messages without `finished_at_ms`.
int _resolveEffectiveFinishedAtMs(ChatMessage message, int overrideFinishedAtMs) {
  if (overrideFinishedAtMs > 0) {
    return overrideFinishedAtMs;
  }
  if (message.finishedAtMs > 0) {
    return message.finishedAtMs;
  }
  if (message.createdAtMs > 0) {
    final int dur = (message.elapsedMs != null && message.elapsedMs! > 0)
        ? message.elapsedMs!
        : 0;
    return message.createdAtMs + dur;
  }
  return 0;
}

/// Shared slim `BfLinearIcon` quick action bar below completed AI replies (`BF-394`):
/// Copy (`复制`), Quote (`引用`), Retry (`重试`).
class ChatReplyActionBar extends StatefulWidget {
  const ChatReplyActionBar({
    super.key,
    required this.msgKeyId,
    this.onCopy,
    this.onQuote,
    this.onRetry,
    this.trailing,
  });

  final String msgKeyId;
  final VoidCallback? onCopy;
  final VoidCallback? onQuote;
  final VoidCallback? onRetry;
  final Widget? trailing;

  @override
  State<ChatReplyActionBar> createState() => _ChatReplyActionBarState();
}

class _ChatReplyActionBarState extends State<ChatReplyActionBar> {
  bool _copied = false;

  void _handleCopy() {
    widget.onCopy?.call();
    if (!mounted) {
      return;
    }
    setState(() => _copied = true);
    Future<void>.delayed(const Duration(milliseconds: 1400), () {
      if (mounted) {
        setState(() => _copied = false);
      }
    });
  }

  Widget _buildBtn({
    required Key key,
    required BfIconKind icon,
    required String label,
    required Color fg,
    required VoidCallback? onTap,
  }) {
    return InkWell(
      key: key,
      borderRadius: BorderRadius.circular(6),
      onTap: onTap,
      child: Padding(
        padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 3),
        child: Row(
          mainAxisSize: MainAxisSize.min,
          children: <Widget>[
            BfLinearIcon(icon, size: 13, color: fg, strokeWidth: 1.6),
            const SizedBox(width: 4),
            Text(
              label,
              style: TextStyle(fontSize: 11.5, color: fg),
            ),
          ],
        ),
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color mutedFg = BfPalette.textMuted(isDark);
    return Padding(
      key: Key('ai_reply_actions_${widget.msgKeyId}'),
      padding: const EdgeInsets.only(top: 6),
      child: Wrap(
        spacing: 6,
        runSpacing: 2,
        crossAxisAlignment: WrapCrossAlignment.center,
        children: <Widget>[
          if (widget.trailing != null) widget.trailing!,
          if (widget.onCopy != null)
            _buildBtn(
              key: Key('ai_action_copy_${widget.msgKeyId}'),
              icon: _copied ? BfIconKind.check : BfIconKind.copy,
              label: _copied ? '已复制' : '复制',
              fg: _copied ? BfPalette.emeraldBright : mutedFg,
              onTap: _handleCopy,
            ),
          if (widget.onQuote != null)
            _buildBtn(
              key: Key('ai_action_quote_${widget.msgKeyId}'),
              icon: BfIconKind.quote,
              label: '引用',
              fg: mutedFg,
              onTap: widget.onQuote,
            ),
          if (widget.onRetry != null)
            _buildBtn(
              key: Key('ai_action_retry_${widget.msgKeyId}'),
              icon: BfIconKind.refresh,
              label: '重试',
              fg: mutedFg,
              onTap: widget.onRetry,
            ),
        ],
      ),
    );
  }
}

/// Unified Desktop-aligned Phone chat message row (`BF-394` & `BF-397`):
/// - User message: right-aligned 24dp avatar header + pure white `#FFFFFF` / dark
///   `#232730` floating `20px` rounded bubble with hairline border & subtle shadow.
/// - Bot reply: frameless direct-on-canvas body (ZERO outer card box) + top 24dp
///   `PlushAvatar` / name / clock header + bottom slim `BfLinearIcon` action bar.
class PhoneChatMessageRow extends StatelessWidget {
  const PhoneChatMessageRow({
    super.key,
    required this.message,
    required this.senderBot,
    required this.account,
    this.resolvedQuote,
    this.resolvedMultiQuotes = const <ResolvedMessageQuote>[],
    this.displayContent,
    this.timelineBlocks = const <StreamTimelineBlock>[],
    this.finishedAtMs = 0,
    this.pendingReview = false,
    this.highlighted = false,
    this.onJumpToQuote,
    this.onJumpToQuoteItem,
    this.onLongPress,
    this.onSecondaryTapUp,
    this.onOpenStreamRemote,
    this.onCopy, this.onQuote, this.onRetry, this.onContinue,
    this.lookupBotName, this.alignRight, this.sourceConvBadge, this.onTapSourceConv, this.senderDisplayName, this.liveStream,
    this.systemNoticeMode = SystemNoticeDisplayMode.expand,
  });

  final ChatMessage message;
  final BotItem? senderBot;
  final AccountState account;
  final ResolvedMessageQuote? resolvedQuote;
  final List<ResolvedMessageQuote> resolvedMultiQuotes;
  final String? displayContent;
  final List<StreamTimelineBlock> timelineBlocks;
  final int finishedAtMs;
  final bool pendingReview;
  final bool highlighted;
  final VoidCallback? onJumpToQuote;
  final ValueChanged<ResolvedMessageQuote>? onJumpToQuoteItem;
  final VoidCallback? onLongPress;
  final GestureTapUpCallback? onSecondaryTapUp;
  final VoidCallback? onOpenStreamRemote;
  final VoidCallback? onCopy;
  final VoidCallback? onQuote;
  final VoidCallback? onRetry;
  final VoidCallback? onContinue;
  final String? Function(int botId)? lookupBotName;
  final bool? alignRight;
  final String? sourceConvBadge;
  final VoidCallback? onTapSourceConv;
  final String? senderDisplayName;
  final TurnStreamSnapshot? liveStream;
  final SystemNoticeDisplayMode systemNoticeMode;

  static String _formatClock(int createdAtMs) {
    if (createdAtMs <= 0) {
      return '';
    }
    final int safeMs =
        createdAtMs > 8640000000000000 ? createdAtMs ~/ 1000 : createdAtMs;
    if (safeMs <= 0 || safeMs > 8640000000000000) {
      return '';
    }
    final DateTime dt = DateTime.fromMillisecondsSinceEpoch(safeMs);
    final String hh = dt.hour.toString().padLeft(2, '0');
    final String mm = dt.minute.toString().padLeft(2, '0');
    return '$hh:$mm';
  }

  @override
  Widget build(BuildContext context) {
    final String timeLabel = _formatClock(message.createdAtMs);
    if (message.isSystemMessage) {
      return SystemNoticeCard(
        message: message,
        lookupBotName: lookupBotName ?? (int _) => null,
        timeLabel: timeLabel,
        highlighted: highlighted,
        displayMode: systemNoticeMode,
        onLongPress: onLongPress,
        onSecondaryTapUp: onSecondaryTapUp,
      );
    }
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final String effectiveContent = displayContent ?? message.content;
    final ResolvedMessageQuote? effectiveQuote = resolvedMultiQuotes.isNotEmpty
        ? null
        : (resolvedQuote ??
            ((message.isUser &&
                    (message.replyToSeq != null || message.replyToMsgId != null))
                ? ResolvedMessageQuote(
                    msgId: message.replyToMsgId,
                    convSeq: message.replyToSeq,
                    sender: '回复自 #${message.replyToSeq ?? message.replyToMsgId}',
                    snippet: '',
                  )
                : null));
    final Widget? quoteWidget = buildChatQuoteSlot(
      msgKeyId: message.clientMsgId,
      singleQuote: effectiveQuote,
      multiQuotes: resolvedMultiQuotes,
      onJumpToQuote: onJumpToQuote,
      onJumpToQuoteItem: onJumpToQuoteItem,
    );
    final Color? highlightBg = highlighted
        ? BfPalette.sky.withValues(alpha: isDark ? 0.16 : 0.12)
        : null;
    final bool renderRight = alignRight ?? message.isUser;

    if (renderRight) {
      final String rightLabel = (senderDisplayName != null && senderDisplayName!.isNotEmpty)
          ? senderDisplayName!
          : (message.isUser
              ? (account.accountName.trim().isNotEmpty ? account.accountName.trim() : '我')
              : (senderBot?.name ?? (message.senderName.isNotEmpty ? message.senderName : 'Bot')));
      final Widget userContent = Padding(
        padding: const EdgeInsets.only(bottom: 16, left: 32),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.end,
          children: <Widget>[
            Padding(
              padding: const EdgeInsets.only(bottom: 5, right: 2),
              child: Row(
                mainAxisSize: MainAxisSize.min,
                children: <Widget>[
                  if (sourceConvBadge != null && sourceConvBadge!.isNotEmpty) ...<Widget>[
                    _buildSourceConvChip(sourceConvBadge!, isDark, onTap: onTapSourceConv),
                    const SizedBox(width: 6),
                  ],
                  if (timeLabel.isNotEmpty) ...<Widget>[
                    Text(timeLabel, style: TextStyle(fontSize: 10.5, color: secondaryFg)),
                    const SizedBox(width: 6),
                  ],
                  Text(rightLabel, style: TextStyle(fontSize: 11.5, fontWeight: FontWeight.w600, color: secondaryFg)),
                  const SizedBox(width: 6),
                  if (message.isUser)
                    AccountAvatar(accountName: rightLabel, avatarJson: account.avatarJson, size: 24)
                  else
                    _buildAssistantAvatar(senderBot: senderBot, isDark: isDark, secondaryFg: secondaryFg),
                ],
              ),
            ),
            Container(
              key: Key(message.isUser ? 'user_bubble_${message.clientMsgId}' : 'bot_right_bubble_${message.clientMsgId}'),
              constraints: const BoxConstraints(maxWidth: 520),
              padding: const EdgeInsets.symmetric(horizontal: 15, vertical: 11),
              decoration: BoxDecoration(
                color: BfPalette.userBubble(isDark),
                borderRadius: BorderRadius.circular(20),
                border: Border.all(color: BfPalette.userBubbleBorder(isDark), width: 0.8),
                boxShadow: BfPalette.userBubbleShadow(isDark),
              ),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  if (quoteWidget != null) quoteWidget,
                  if (effectiveContent.isNotEmpty)
                    MarkdownMessageView(data: effectiveContent, selectable: false),
                  if (message.attachments.isNotEmpty) ...<Widget>[
                    const SizedBox(height: 8),
                    Wrap(
                      key: Key('bubble_attachments_${message.clientMsgId}'),
                      spacing: 8,
                      runSpacing: 8,
                      children: message.attachments.map((ChatAttachmentRef a) => ChatAttachmentCard(att: a)).toList(),
                    ),
                  ],
                ],
              ),
            ),
            if (message.steered) ChatSteeredBadge(msgKeyId: message.clientMsgId),
          ],
        ),
      );
      return GestureDetector(
        behavior: HitTestBehavior.opaque,
        onLongPress: onLongPress,
        onSecondaryTapUp: onSecondaryTapUp,
        child: highlightBg != null
            ? DecoratedBox(
                decoration: BoxDecoration(color: highlightBg, borderRadius: BorderRadius.circular(14)),
                child: userContent,
              )
            : userContent,
      );
    }

    final List<StreamTimelineBlock> effectiveBlocks =
        timelineBlocks.isNotEmpty ? timelineBlocks : message.blocks;
    final bool useTimelineBlocks = effectiveBlocks.isNotEmpty;
    final int effectiveFinishedMs =
        _resolveEffectiveFinishedAtMs(message, finishedAtMs);
    final bool showCompletedRelative = !message.isStreaming &&
        effectiveFinishedMs > 0 &&
        message.status != 'error' &&
        message.status != 'cancelled';
    final bool showProcessPanel = !useTimelineBlocks &&
        TurnProcessCollapsePanel.shouldShow(
          summary: message.thinkingSummary,
          steps: message.processSteps,
          elapsedMs: message.elapsedMs,
        );
    final String? elapsedText =
        (!useTimelineBlocks && !showProcessPanel && message.elapsedMs != null && message.elapsedMs! > 0)
            ? TurnProcessCollapsePanel.formatElapsed(message.elapsedMs!)
            : null;
    final String displaySenderName = (senderDisplayName != null && senderDisplayName!.isNotEmpty)
        ? senderDisplayName!
        : (message.isUser
            ? (account.accountName.trim().isNotEmpty ? account.accountName.trim() : '我')
            : ((message.senderName.isNotEmpty && message.senderName != 'Bot')
                ? message.senderName
                : (senderBot?.name ?? message.senderName)));

    final Widget botBody = Padding(
      key: Key('bot_reply_${message.clientMsgId}'),
      padding: const EdgeInsets.only(bottom: 18, right: 8),
      child: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: <Widget>[
            Padding(
              padding: const EdgeInsets.only(bottom: 6),
              child: Row(
                children: <Widget>[
                  if (message.isUser)
                    AccountAvatar(accountName: displaySenderName, avatarJson: account.avatarJson, size: 24)
                  else
                    _buildAssistantAvatar(senderBot: senderBot, isDark: isDark, secondaryFg: secondaryFg),
                  const SizedBox(width: 7),
                  Flexible(
                    child: Text(
                      displaySenderName,
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      style: TextStyle(fontSize: 12.5, fontWeight: FontWeight.w700, color: primaryFg),
                    ),
                  ),
                  if (sourceConvBadge != null && sourceConvBadge!.isNotEmpty)
                    _buildSourceConvChip(sourceConvBadge!, isDark, onTap: onTapSourceConv),
                  if (timeLabel.isNotEmpty) ...<Widget>[
                    const SizedBox(width: 6),
                    Text(timeLabel, style: TextStyle(fontSize: 10.5, color: secondaryFg)),
                  ],
                  if (elapsedText != null) ...<Widget>[
                    const SizedBox(width: 6),
                    Text(elapsedText, style: TextStyle(fontFamily: 'monospace', fontSize: 10.5, color: secondaryFg)),
                  ],
                ],
              ),
            ),
            Padding(
              padding: const EdgeInsets.only(left: 2),
              child: _buildBotBodyColumn(
                message: message, liveStream: liveStream, quoteWidget: quoteWidget, useTimelineBlocks: useTimelineBlocks,
                effectiveBlocks: effectiveBlocks, showProcessPanel: showProcessPanel,
                effectiveContent: effectiveContent, isDark: isDark, secondaryFg: secondaryFg,
                showCompletedRelative: showCompletedRelative, effectiveFinishedMs: effectiveFinishedMs,
                pendingReview: pendingReview, onOpenStreamRemote: onOpenStreamRemote,
                onCopy: onCopy, onQuote: onQuote, onRetry: onRetry, onContinue: onContinue,
              ),
            ),
          ],
        ),
      );
    return GestureDetector(
      behavior: HitTestBehavior.opaque,
      onLongPress: onLongPress,
      onSecondaryTapUp: onSecondaryTapUp,
      child: highlightBg != null
          ? DecoratedBox(
              decoration: BoxDecoration(
                color: highlightBg,
                borderRadius: BorderRadius.circular(14),
              ),
              child: botBody,
            )
          : botBody,
    );
  }
}

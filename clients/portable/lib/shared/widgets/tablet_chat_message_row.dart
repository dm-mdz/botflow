part of 'phone_chat_message_row.dart';

/// Tablet/Desktop-style message row shared by [ChatMessageList] (`BF-479` / `BF-497` / `BF-491`).
class TabletChatMessageRow extends StatelessWidget {
  const TabletChatMessageRow({
    super.key,
    required this.message,
    required this.senderBot,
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

  @override
  Widget build(BuildContext context) {
    if (message.isSystemMessage) {
      return SystemNoticeCard(
        message: message,
        lookupBotName: lookupBotName ?? (int _) => null,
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
    final Widget? quoteWidget = buildChatQuoteSlot(
      msgKeyId: message.clientMsgId,
      singleQuote: resolvedQuote,
      multiQuotes: resolvedMultiQuotes,
      onJumpToQuote: onJumpToQuote,
      onJumpToQuoteItem: onJumpToQuoteItem,
    );
    final Color? highlightBg =
        highlighted ? BfPalette.sky.withValues(alpha: isDark ? 0.16 : 0.12) : null;
    final bool renderRight = alignRight ?? message.isUser;

    if (renderRight) {
      return GestureDetector(
        behavior: HitTestBehavior.opaque,
        onLongPress: onLongPress,
        onSecondaryTapUp: onSecondaryTapUp,
        child: Align(
          alignment: Alignment.centerRight,
          child: Container(
            key: Key(message.isUser ? 'user_bubble_${message.clientMsgId}' : 'bot_right_bubble_${message.clientMsgId}'),
            constraints: const BoxConstraints(maxWidth: 520),
            margin: const EdgeInsets.only(bottom: 14, left: 40),
            padding: const EdgeInsets.symmetric(horizontal: 15, vertical: 11),
            decoration: BoxDecoration(
              color: highlightBg ?? BfPalette.userBubble(isDark),
              borderRadius: BorderRadius.circular(20),
              border: Border.all(
                color: highlighted ? BfPalette.sky : BfPalette.userBubbleBorder(isDark),
                width: highlighted ? 1.2 : 0.8,
              ),
              boxShadow: BfPalette.userBubbleShadow(isDark),
            ),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: <Widget>[
                if (!message.isUser)
                  Padding(
                    padding: const EdgeInsets.only(bottom: 4),
                    child: Row(mainAxisSize: MainAxisSize.min, children: <Widget>[
                      Text(senderBot?.name ?? message.senderName,
                          style: TextStyle(fontSize: 11, fontWeight: FontWeight.w600, color: secondaryFg)),
                      if (sourceConvBadge != null && sourceConvBadge!.isNotEmpty)
                        _buildSourceConvChip(sourceConvBadge!, isDark, onTap: onTapSourceConv),
                    ]),
                  ),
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
                if (message.steered) ChatSteeredBadge(msgKeyId: message.clientMsgId),
              ],
            ),
          ),
        ),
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
            ? (message.senderName.isNotEmpty ? message.senderName : '我')
            : ((message.senderName.isNotEmpty && message.senderName != 'Bot')
                ? message.senderName
                : (senderBot?.name ?? message.senderName)));

    final Widget tabletBotBody = Padding(
      key: Key('bot_reply_${message.clientMsgId}'),
      padding: const EdgeInsets.only(bottom: 16, right: 12),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          Row(
            children: <Widget>[
              if (message.isUser)
                AccountAvatar(accountName: displaySenderName, avatarJson: '', size: 24)
              else
                _buildAssistantAvatar(senderBot: senderBot, isDark: isDark, secondaryFg: secondaryFg),
              const SizedBox(width: 8),
              Flexible(
                child: Text(displaySenderName, maxLines: 1, overflow: TextOverflow.ellipsis,
                    style: TextStyle(fontSize: 12.5, fontWeight: FontWeight.w700, color: primaryFg)),
              ),
              if (sourceConvBadge != null && sourceConvBadge!.isNotEmpty)
                _buildSourceConvChip(sourceConvBadge!, isDark, onTap: onTapSourceConv),
              const SizedBox(width: 6),
              Text('#${message.convSeq}', style: TextStyle(fontSize: 11, color: secondaryFg)),
              if (elapsedText != null) ...<Widget>[
                const SizedBox(width: 6),
                Text(elapsedText, style: TextStyle(fontFamily: 'monospace', fontSize: 10.5, color: secondaryFg)),
              ],
            ],
          ),
          const SizedBox(height: 6),
          Padding(
            padding: const EdgeInsets.only(left: 32),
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
              decoration: BoxDecoration(color: highlightBg, borderRadius: BorderRadius.circular(14)),
              child: tabletBotBody,
            )
          : tabletBotBody,
    );
  }
}

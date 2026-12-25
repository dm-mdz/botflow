import 'dart:async';
import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/account_state.dart';
import '../state/app_providers.dart';
import '../state/chat_state.dart';
import '../state/presence_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';
import 'chat_attachment_card.dart';
import 'chat_continue_bar.dart';
import 'chat_header_bar.dart';
import 'chat_popovers_and_sheets.dart';
import 'chat_scroll_pin.dart';
import 'chat_stream_and_process.dart';
import 'handoff_divider.dart';
import 'message_quote_widgets.dart';
import 'phone_chat_message_row.dart';
import 'plush_avatar.dart';
import 'system_notice_card.dart';
import 'turn_trace_divider.dart';

export 'chat_attachment_card.dart';
export 'chat_composer_bar.dart';
export 'chat_header_bar.dart';

/// Strictly ordered (`conv_seq ASC`) message list with:
/// - `BF-497` interleaved timeline blocks & 60s single-clock relative completion timestamps
/// - `BF-490` collapsible gray `HandoffDivider`
/// - `BF-479` structured quote cards with tap-to-scroll & highlight flash
/// - `BF-494` circular downward arrow scroll-to-bottom button (`>= 180px` threshold)
/// - `BF-491` exact `senderBotId` attribution for multi-bot collaboration (`dm_human` / `named_group`)
class ChatMessageList extends ConsumerStatefulWidget {
  const ChatMessageList({
    super.key,
    required this.convId,
    this.listKey,
    this.onMessageContextMenu,
    this.onOpenStreamRemote,
    this.v21MobileStyle = false,
  });

  /// Decoupled `BF-494` visibility threshold (distance from bottom in logical px).
  static const double scrollToBottomThresholdPx =
      ChatScrollPinController.scrollToBottomButtonThresholdPx;

  final int convId;
  final String? listKey;
  final void Function(BuildContext context, Offset globalPos, ChatMessage msg)?
      onMessageContextMenu;
  final ValueChanged<ChatAppStreamData>? onOpenStreamRemote;
  final bool v21MobileStyle;

  @override
  ConsumerState<ChatMessageList> createState() => _ChatMessageListState();
}

class _ChatMessageListState extends ConsumerState<ChatMessageList> {
  static const double _kTopLoadTriggerPx = 80.0;

  final ScrollController _scrollController = ScrollController();
  final ChatScrollPinController _pinCtrl = ChatScrollPinController();
  final Map<String, GlobalKey> _itemKeysByClientId = <String, GlobalKey>{};

  bool _showScrollToBottom = false;
  int _prevMsgCount = 0;
  String _prevStreamSig = '';
  String _prevTailSendId = '';
  int? _highlightedMsgId;
  int? _highlightedSeq;
  Timer? _highlightTimer;
  List<ChatMessage> _latestVisibleMsgs = const <ChatMessage>[];
  bool _olderAnchorPending = false;

  @override
  void initState() {
    super.initState();
    _scrollController.addListener(_onScrollChanged);
  }

  @override
  void didUpdateWidget(covariant ChatMessageList oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.convId != widget.convId) {
      _itemKeysByClientId.clear();
      _showScrollToBottom = false;
      _clearHighlight();
    }
  }

  void _onScrollChanged() {
    if (!_scrollController.hasClients) return;
    final bool shouldShow = _pinCtrl.shouldShowScrollToBottom(_scrollController.position);
    if (shouldShow != _showScrollToBottom && mounted) {
      setState(() => _showScrollToBottom = shouldShow);
    }
  }

  void _scheduleBottomSettle() {
    _pinCtrl.beginInitialBottomSettle();
    if (_showScrollToBottom && mounted) {
      _showScrollToBottom = false;
    }
    WidgetsBinding.instance.addPostFrameCallback((_) => _runBottomSettleFrame());
  }

  void _runBottomSettleFrame() {
    if (!mounted || !_pinCtrl.isSettlingToBottom || !_pinCtrl.pinned) return;
    final bool more = _pinCtrl.stepBottomSettle(_scrollController);
    if (more) {
      WidgetsBinding.instance.addPostFrameCallback((_) => _runBottomSettleFrame());
    } else if (mounted) {
      _onScrollChanged();
    }
  }

  void _maybeTriggerLoadOlder(ScrollMetrics metrics, List<ChatMessage> msgs) {
    if (metrics.axis != Axis.vertical) return;
    if (_pinCtrl.isSettlingToBottom || _olderAnchorPending) return;
    if (metrics.maxScrollExtent <= 0 || metrics.pixels > _kTopLoadTriggerPx) {
      return;
    }
    int oldestSeq = 0;
    for (final ChatMessage m in msgs) {
      if (m.convId == widget.convId && m.convSeq > 0) {
        if (oldestSeq == 0 || m.convSeq < oldestSeq) {
          oldestSeq = m.convSeq;
        }
      }
    }
    if (oldestSeq <= 1) return;
    final ChatNotifier notifier = ref.read(chatProvider.notifier);
    if (!notifier.hasMoreHistory(widget.convId) ||
        notifier.isLoadingOlderHistory(widget.convId)) {
      return;
    }
    final double prevMax = metrics.maxScrollExtent;
    final double prevPixels = metrics.pixels;
    final int targetConvId = widget.convId;
    _olderAnchorPending = true;
    unawaited(() async {
      try {
        await notifier.loadHistory(convId: targetConvId, beforeSeq: oldestSeq);
        if (!mounted || widget.convId != targetConvId) return;
        WidgetsBinding.instance.addPostFrameCallback((_) {
          if (!mounted || widget.convId != targetConvId || !_scrollController.hasClients) {
            return;
          }
          final ScrollPosition pos = _scrollController.position;
          final double delta = pos.maxScrollExtent - prevMax;
          if (delta > 0.5) {
            final double target = (prevPixels + delta).clamp(0.0, pos.maxScrollExtent);
            _scrollController.jumpTo(target);
          }
        });
      } finally {
        _olderAnchorPending = false;
      }
    }());
  }

  bool _onScrollNotification(ScrollNotification notification) {
    if (notification.depth != 0 || notification.metrics.axis != Axis.vertical) {
      return false;
    }
    if ((notification is ScrollStartNotification &&
            notification.dragDetails != null) ||
        (notification is ScrollUpdateNotification &&
            notification.dragDetails != null) ||
        (notification is OverscrollNotification &&
            notification.dragDetails != null)) {
      FocusManager.instance.primaryFocus?.unfocus();
    }
    final bool shouldShow = _pinCtrl.handleScrollNotification(notification);
    if (shouldShow != _showScrollToBottom && mounted) {
      setState(() => _showScrollToBottom = shouldShow);
    }
    if (notification is ScrollUpdateNotification ||
        notification is ScrollEndNotification ||
        notification is OverscrollNotification) {
      _maybeTriggerLoadOlder(notification.metrics, _latestVisibleMsgs);
    }
    return false;
  }

  bool _onScrollMetricsNotification(ScrollMetricsNotification notification) {
    if (notification.depth != 0 || notification.metrics.axis != Axis.vertical) {
      return false;
    }
    _pinCtrl.handleScrollMetricsNotification(notification, _scrollController);
    return false;
  }

  Future<void> _scrollToBottom() async {
    await _pinCtrl.forcePinToBottom(_scrollController, animate: true);
    if (mounted) _onScrollChanged();
  }

  void _syncScrollPin(String listKey, List<ChatMessage> msgs, TurnStreamSnapshot? live) {
    final ChatMessage? tailStreaming = msgs.isNotEmpty && msgs.last.isStreamingStatus ? msgs.last : null;
    final String streamSig = live != null
        ? '${live.turnId}:${live.msgId}:${live.content.length}:${live.blocks.length}:${live.thinkingText.length}:${live.active}'
        : (tailStreaming != null
            ? 'msg:${tailStreaming.msgId}:${tailStreaming.content.length}:${tailStreaming.blocks.length}:${tailStreaming.msgStatus}'
            : '');
    final String tailSendId = msgs.isNotEmpty && msgs.last.queueState == 'SENDING' ? msgs.last.clientMsgId : '';
    final bool isInitialBind = _pinCtrl.listKey.isEmpty;
    if (_pinCtrl.onListKeyChanged(listKey)) {
      _itemKeysByClientId.clear();
      _clearHighlight();
      _prevMsgCount = msgs.length;
      _prevStreamSig = streamSig;
      _prevTailSendId = tailSendId;
      if (msgs.isNotEmpty || live != null) _scheduleBottomSettle();
      return;
    }
    if (isInitialBind) {
      _prevMsgCount = msgs.length;
      _prevStreamSig = streamSig;
      _prevTailSendId = tailSendId;
      if (msgs.isNotEmpty || live != null) _scheduleBottomSettle();
      return;
    }
    final bool wasEmpty = _prevMsgCount == 0 && msgs.isNotEmpty;
    final bool userJustSent = tailSendId.isNotEmpty && tailSendId != _prevTailSendId;
    final bool grew = msgs.length > _prevMsgCount || streamSig != _prevStreamSig;
    _prevMsgCount = msgs.length;
    _prevStreamSig = streamSig;
    _prevTailSendId = tailSendId;
    if (userJustSent) {
      WidgetsBinding.instance.addPostFrameCallback((_) { if (mounted) unawaited(_pinCtrl.forcePinToBottom(_scrollController)); });
    } else if (wasEmpty && _pinCtrl.pinned) {
      _scheduleBottomSettle();
    } else if (grew && _pinCtrl.pinned) {
      WidgetsBinding.instance.addPostFrameCallback((_) { if (mounted) _pinCtrl.onContentGrew(_scrollController); });
    }
  }

  void _clearHighlight() {
    _highlightTimer?.cancel();
    _highlightTimer = null;
    _highlightedMsgId = null;
    _highlightedSeq = null;
  }

  void _jumpToQuotedMessage(
    ResolvedMessageQuote quote,
    List<ChatMessage> messages,
  ) {
    final int targetIdx = messages.indexWhere(
      (ChatMessage m) =>
          (quote.msgId != null && quote.msgId! > 0 && m.msgId == quote.msgId) ||
          (quote.convSeq != null &&
              quote.convSeq! > 0 &&
              m.convSeq == quote.convSeq),
    );
    if (targetIdx < 0) {
      if (messages.isNotEmpty && messages.first.convSeq > 1) {
        unawaited(ref.read(chatProvider.notifier).loadHistory(convId: widget.convId, beforeSeq: messages.first.convSeq));
      }
      showBfTopToast(context, '原消息不在当前已加载列表中', kind: BfToastKind.info);
      return;
    }
    final ChatMessage target = messages[targetIdx];
    final GlobalKey? key = _itemKeysByClientId[buildChatRowKeyId(target, targetIdx)];
    if (key?.currentContext != null) {
      Scrollable.ensureVisible(
        key!.currentContext!,
        duration: const Duration(milliseconds: 240),
        curve: Curves.easeOutCubic,
        alignment: 0.32,
      );
    } else if (_scrollController.hasClients && messages.isNotEmpty) {
      final double maxExt = _scrollController.position.maxScrollExtent;
      final double approxOffset =
          (maxExt * (targetIdx / math.max(1, messages.length - 1))).clamp(0.0, maxExt);
      _scrollController.animateTo(
        approxOffset,
        duration: const Duration(milliseconds: 240),
        curve: Curves.easeOutCubic,
      );
    }

    _highlightTimer?.cancel();
    setState(() {
      _highlightedMsgId = target.msgId > 0 ? target.msgId : null;
      _highlightedSeq = target.convSeq > 0 ? target.convSeq : null;
    });
    _highlightTimer = Timer(const Duration(milliseconds: 1600), () {
      if (mounted) {
        setState(() {
          _highlightedMsgId = null;
          _highlightedSeq = null;
        });
      }
    });
  }

  @override
  void dispose() {
    _highlightTimer?.cancel();
    _scrollController.removeListener(_onScrollChanged);
    _scrollController.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final WorkspaceState ws = ref.watch(workspaceProvider);
    final AccountState acct = ref.watch(accountProvider);
    final ConversationItem? activeConv = ws.conversationById(widget.convId);
    final BotItem? fallbackBot = resolveAnchorBotForConv(ws, widget.convId);
    final List<int> botOwnedIds = resolveBotPerspectiveConvIds(ws, activeConvId: widget.convId, anchorBot: fallbackBot);
    final BotPerspectiveChatSlice? botSlice = botOwnedIds.isNotEmpty
        ? ref.watch(chatProvider.select((ChatState s) => BotPerspectiveChatSlice.capture(s, botOwnedIds))) : null;
    final List<ChatMessage> rawMessages = botSlice != null
        ? (botSlice.messagesByConv[widget.convId] ?? const <ChatMessage>[])
        : ref.watch(chatProvider.select((ChatState s) => s.messagesByConv[widget.convId] ?? const <ChatMessage>[]));
    final List<CompactionMarker> compactions = ref.watch(chatProvider.select((ChatState s) => s.compactionsFor(widget.convId)));
    final TurnStreamSnapshot? liveStream = botSlice != null ? botSlice.streamsByConv[widget.convId] : ref.watch(chatProvider.select((ChatState s) => s.streamFor(widget.convId)));
    ref.watch(chatProvider.select((ChatState s) => s.searchQuery));
    final ChatState chatState = ref.read(chatProvider);
    final Map<int, List<StreamTimelineBlock>> blocksByMsg = ref.watch(streamTimelineProvider.select((StreamTimelineState s) => s.blocksByMsgId));
    final Map<int, int> finishedByMsg = ref.watch(streamTimelineProvider.select((StreamTimelineState s) => s.finishedAtMsByMsgId));
    final Map<int, SessionHandoffCard> handoffByMsg = ref.watch(streamTimelineProvider.select((StreamTimelineState s) => s.handoffByMsgId));
    final TurnStreamSnapshot? effectiveLiveStream = (liveStream != null && liveStream.active)
        ? liveStream
        : (botSlice?.activeStreamFor(widget.convId, fallbackBot?.id ?? 0) ??
            resolveEffectiveLiveStreamForPerspective(chatState: chatState, ws: ws, activeConvId: widget.convId, perspective: ws.perspective, anchorBot: fallbackBot));
    final SystemNoticeDisplayMode systemNoticeMode =
        ref.watch(systemNoticeModeProvider);
    final List<ChatMessage> allMessages = buildPerspectiveMessages(chatState: chatState, ws: ws, convId: widget.convId, perspective: ws.perspective, anchorBot: fallbackBot, botSlice: botSlice);
    final List<ChatMessage> messages =
        systemNoticeMode == SystemNoticeDisplayMode.hide
            ? allMessages
                .where((ChatMessage m) => !isHideableOrdinarySystemNotice(m))
                .toList(growable: false)
            : allMessages;
    final bool coveredBySingleSource =
        isLiveStreamCoveredBySingleSource(messages, effectiveLiveStream);
    final bool showLiveStream = effectiveLiveStream != null &&
        !coveredBySingleSource &&
        (effectiveLiveStream.active || effectiveLiveStream.isTerminal);
    final String streamBotName = effectiveLiveStream != null
        ? (ws.botById(effectiveLiveStream.botId)?.name ?? fallbackBot?.name ?? 'Bot')
        : 'Bot';
    final String effectiveListKey = widget.listKey ??
        buildChatListKey(
          perspective: ws.perspective,
          anchorBotId: fallbackBot?.id ?? 0,
          convId: widget.convId,
        );
    final bool loadingOlder = ref.watch(
      chatProvider.select((ChatState s) => s.isLoadingOlderHistory(widget.convId)),
    );
    _latestVisibleMsgs = messages;
    _syncScrollPin(effectiveListKey, messages, effectiveLiveStream);

    if (messages.isEmpty && !showLiveStream) {
      return GestureDetector(
        behavior: HitTestBehavior.translucent,
        onTap: () => FocusManager.instance.primaryFocus?.unfocus(),
        child: SizedBox.expand(
          child: Center(
            child: Padding(
              padding: const EdgeInsets.symmetric(horizontal: 28, vertical: 36),
              child: Column(
                mainAxisSize: MainAxisSize.min,
                children: <Widget>[
                  if (fallbackBot != null)
                    PlushAvatar(
                      accentColor: Color(fallbackBot.accentColorValue),
                      label: fallbackBot.name,
                      avatarJson: fallbackBot.avatarJson,
                      size: 64,
                      isManager: fallbackBot.isManager,
                      interactive: true,
                    ),
                  const SizedBox(height: 12),
                  Text(
                    fallbackBot != null ? '和 ${fallbackBot.name} 开始对话' : '暂无消息，在下方输入开始对话',
                    style: TextStyle(fontSize: 15, fontWeight: FontWeight.w600, color: BfPalette.textPrimary(isDark)),
                  ),
                  const SizedBox(height: 4),
                  Text(
                    '直接描述你的目标，它会自动在电脑上执行并汇报进展',
                    textAlign: TextAlign.center,
                    style: TextStyle(fontSize: 12.5, color: BfPalette.textSecondary(isDark)),
                  ),
                ],
              ),
            ),
          ),
        ),
      );
    }

    // Determine trailing assistant index (`BF-639-D` Continue guard) & `待审阅` (`BF-497`).
    final ({int? pendingReviewIndex, int? latestAssistantIndex}) tailIdx =
        resolveTrailingMessageIndices(messages, showLiveStream: showLiveStream);
    final int? pendingReviewIndex = tailIdx.pendingReviewIndex;
    final int? latestAssistantIndex = tailIdx.latestAssistantIndex;
    final BotItem? latestAssistantBot = latestAssistantIndex != null
        ? _resolveBotForMessage(ws, messages[latestAssistantIndex], fallbackBot)
        : fallbackBot;
    final int latestBotId = latestAssistantBot?.id ?? 0;
    final bool latestBotBusy = (effectiveLiveStream?.active == true) ||
        (latestBotId > 0 &&
            ref.watch(
              presenceProvider.select((PresenceState s) => s.isBotBusy(latestBotId)),
            ));

    return GestureDetector(
      behavior: HitTestBehavior.translucent,
      onTap: () => FocusManager.instance.primaryFocus?.unfocus(),
      child: Stack(
      children: <Widget>[
        NotificationListener<ScrollMetricsNotification>(
          onNotification: _onScrollMetricsNotification,
          child: NotificationListener<ScrollNotification>(
            onNotification: _onScrollNotification,
            child: ListView.builder(
          controller: _scrollController,
          keyboardDismissBehavior: ScrollViewKeyboardDismissBehavior.onDrag,
          padding: const EdgeInsets.fromLTRB(16, 12, 16, 14),
          itemCount: messages.length + (showLiveStream ? 1 : 0),
          findChildIndexCallback: (Key key) {
            for (int i = 0; i < messages.length; i += 1) {
              if (_itemKeysByClientId[buildChatRowKeyId(messages[i], i)] == key) {
                return i;
              }
            }
            return null;
          },
          itemBuilder: (BuildContext context, int index) {
            if (showLiveStream && index == messages.length) {
              return LiveTurnStreamBubble(
                snapshot: effectiveLiveStream,
                botName: streamBotName,
              );
            }
            final ChatMessage msg = messages[index];
            final SessionHandoffCard? handoff = msg.handoffCard ?? handoffByMsg[msg.msgId];
            if (msg.isSessionHandoff || handoff != null) {
              return HandoffDivider(
                card: handoff ??
                    SessionHandoffCard(
                      kind: 'handoff',
                      summary: msg.content,
                      oldSess: '',
                      newSess: '',
                      reason: '',
                      msgId: msg.msgId,
                      convId: msg.convId,
                      convSeq: msg.convSeq,
                    ),
                fallbackContent: msg.content,
              );
            }
            if (msg.isTurnTrace) {
              return TurnTraceDivider(msg: msg, blocks: msg.blocks.isNotEmpty ? msg.blocks : (blocksByMsg[msg.msgId] ?? const <StreamTimelineBlock>[]));
            }
            final GlobalKey rowKey = _itemKeysByClientId.putIfAbsent(
              buildChatRowKeyId(msg, index),
              GlobalKey.new,
            );
            final bool isHighlighted = (_highlightedMsgId != null && msg.msgId == _highlightedMsgId) ||
                (_highlightedSeq != null && msg.convSeq > 0 && msg.convSeq == _highlightedSeq);
            final BotItem? senderBot = _resolveBotForMessage(ws, msg, fallbackBot);
            final List<CompactionMarker> afterMarkers =
                compactions.where((CompactionMarker c) => c.afterConvSeq == msg.convSeq).toList();
            final quoteGroup = resolveMessageQuoteGroup(
              msg,
              rawMessages.isNotEmpty ? rawMessages : messages,
              prevSemanticMsg: resolvePrevSemanticMessage(messages, index),
            );
            final List<StreamTimelineBlock> blocks =
                msg.blocks.isNotEmpty ? msg.blocks : (blocksByMsg[msg.msgId] ?? const <StreamTimelineBlock>[]);
            final int finishedMs = msg.finishedAtMs > 0 ? msg.finishedAtMs : (finishedByMsg[msg.msgId] ?? 0);
            final bool isPendingReview = pendingReviewIndex == index;

            void copyMsg() {
              Clipboard.setData(ClipboardData(text: msg.content));
              showBfTopToast(context, '已复制到剪贴板', kind: BfToastKind.success);
            }

            void quoteMsg() =>
                ref.read(chatProvider.notifier).setReplyTarget(msg.convId, msg);

            void retryMsg() {
              ref.read(chatProvider.notifier).retryTurnForMessage(
                convId: msg.convId,
                assistantMessage: msg,
                senderName: acct.accountName.trim().isNotEmpty ? acct.accountName.trim() : '我',
              );
            }

            final VoidCallback? onJump =
                (quoteGroup.singleQuote != null && quoteGroup.singleQuote!.canJump)
                    ? () => _jumpToQuotedMessage(quoteGroup.singleQuote!, messages)
                    : null;
            void onJumpItem(ResolvedMessageQuote q) =>
                _jumpToQuotedMessage(q, messages);

            final ConversationItem? msgConv = ws.conversationById(msg.convId) ?? activeConv;
            final bool alignRight = shouldAlignMessageRight(msg, perspective: ws.perspective, anchorBotId: fallbackBot?.id, conv: msgConv);
            final String humanLabel = acct.accountName.trim().isNotEmpty ? acct.accountName.trim() : '我';
            final String? sourceConvBadge = ws.perspective == ChatPerspective.bot && msgConv != null
                ? formatPerspectiveBadgeLabel(conv: msgConv, ws: ws, anchorBot: fallbackBot, alignRight: alignRight, humanLabel: humanLabel)
                : null;
            final VoidCallback? onTapSourceConv = sourceConvBadge != null && msgConv != null ? () => jumpToSessionConversation(ref, msgConv.id) : null;
            final String resolvedSenderName = resolveMessageSenderName(msg, ws: ws, conv: msgConv, senderBot: senderBot, userLabel: humanLabel);
            final bool canContinue = index == latestAssistantIndex &&
                shouldShowContinueButton(
                  message: msg,
                  isLatestAssistantMsg: true,
                  isBotBusy: latestBotBusy,
                );
            final VoidCallback? continueMsg = canContinue
                ? () {
                    ref.read(chatProvider.notifier).continueInterruptedTurn(
                      convId: msg.convId,
                      botId: senderBot?.id ?? fallbackBot?.id ?? 0,
                      botUid: senderBot?.botUid ?? fallbackBot?.botUid ?? '',
                      targetTurnUid: msg.turnUid,
                    );
                  }
                : null;

            void onSecTap(TapUpDetails details) {
              if (widget.onMessageContextMenu != null) {
                widget.onMessageContextMenu!(context, details.globalPosition, msg);
              } else {
                showChatMessageActionSheet(
                  context,
                  ref,
                  msg,
                  onRetry: msg.isUser ? null : retryMsg,
                  onContinue: continueMsg,
                );
              }
            }
            String? lookupBotName(int id) => resolveBotNameWithConvFallback(id, ws, msgConv);
            final VoidCallback? openRemote = widget.onOpenStreamRemote == null || msg.appStreamCard == null
                ? null
                : () => widget.onOpenStreamRemote!(msg.appStreamCard!);
            final TurnStreamSnapshot? rowStreamCandidate =
                msg.convId == widget.convId
                    ? effectiveLiveStream
                    : chatState.streamFor(msg.convId);
            final TurnStreamSnapshot? rowLiveStream =
                isMessageMatchedByLiveStream(msg, rowStreamCandidate)
                    ? rowStreamCandidate
                    : null;
            return RepaintBoundary(
              key: rowKey,
              child: Column(
                  crossAxisAlignment: CrossAxisAlignment.stretch,
                  children: <Widget>[
                    if (widget.v21MobileStyle)
                      PhoneChatMessageRow(
                        message: msg, senderBot: senderBot, account: acct,
                        liveStream: rowLiveStream,
                        systemNoticeMode: systemNoticeMode,
                        resolvedQuote: quoteGroup.singleQuote, resolvedMultiQuotes: quoteGroup.multiQuotes,
                        displayContent: quoteGroup.displayBody, timelineBlocks: blocks,
                        finishedAtMs: finishedMs, pendingReview: isPendingReview, highlighted: isHighlighted,
                        onJumpToQuote: onJump, onJumpToQuoteItem: onJumpItem,
                        onLongPress: () => showChatMessageActionSheet(
                          context,
                          ref,
                          msg,
                          onRetry: msg.isUser ? null : retryMsg,
                          onContinue: continueMsg,
                        ),
                        onSecondaryTapUp: onSecTap,
                        onOpenStreamRemote: openRemote,
                        onContinue: continueMsg,
                        lookupBotName: lookupBotName, alignRight: alignRight, sourceConvBadge: sourceConvBadge, onTapSourceConv: onTapSourceConv, senderDisplayName: resolvedSenderName,
                      )
                    else
                      TabletChatMessageRow(
                        message: msg, senderBot: senderBot,
                        liveStream: rowLiveStream,
                        systemNoticeMode: systemNoticeMode,
                        resolvedQuote: quoteGroup.singleQuote, resolvedMultiQuotes: quoteGroup.multiQuotes,
                        displayContent: quoteGroup.displayBody, timelineBlocks: blocks,
                        finishedAtMs: finishedMs, pendingReview: isPendingReview, highlighted: isHighlighted,
                        onJumpToQuote: onJump, onJumpToQuoteItem: onJumpItem,
                        onLongPress: () => showChatMessageActionSheet(
                          context,
                          ref,
                          msg,
                          onRetry: msg.isUser ? null : retryMsg,
                          onContinue: continueMsg,
                        ),
                        onSecondaryTapUp: onSecTap,
                        onOpenStreamRemote: openRemote,
                        onCopy: msg.isUser ? null : copyMsg, onQuote: msg.isUser ? null : quoteMsg,
                        onRetry: msg.isUser ? null : retryMsg,
                        onContinue: continueMsg,
                        lookupBotName: lookupBotName, alignRight: alignRight, sourceConvBadge: sourceConvBadge, onTapSourceConv: onTapSourceConv, senderDisplayName: resolvedSenderName,
                      ),
                    for (final CompactionMarker marker in afterMarkers)
                      ChatCompactionBanner(marker: marker),
                  ],
                ),
            );
          },
        ),
        ),
        ),
        if (loadingOlder)
          Positioned(
            top: 8,
            left: 0,
            right: 0,
            child: IgnorePointer(
              child: Center(
                child: Container(
                  key: const Key('chat_loading_older_indicator'),
                  padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 5),
                  decoration: BoxDecoration(
                    color: BfPalette.cardElevated(isDark),
                    borderRadius: BorderRadius.circular(999),
                    border: Border.all(color: BfPalette.border(isDark)),
                  ),
                  child: Row(
                    mainAxisSize: MainAxisSize.min,
                    children: <Widget>[
                      const SizedBox(
                        width: 12,
                        height: 12,
                        child: CircularProgressIndicator(strokeWidth: 2),
                      ),
                      const SizedBox(width: 6),
                      Text(
                        '正在加载更早消息…',
                        style: TextStyle(fontSize: 11, color: BfPalette.textSecondary(isDark)),
                      ),
                    ],
                  ),
                ),
              ),
            ),
          ),
        if (_showScrollToBottom && !_pinCtrl.isSettlingToBottom)
          Positioned(
            right: 14,
            bottom: 12,
            child: ChatScrollToBottomButton(
              isStreaming: liveStream?.active == true,
              onTap: _scrollToBottom,
            ),
          ),
      ],
      ),
    );
  }

  BotItem? _resolveBotForMessage(WorkspaceState ws, ChatMessage msg, BotItem? fallbackBot) {
    if (msg.isUser || msg.isSystemMessage) return null;
    if (msg.senderBotId > 0) return ws.botById(msg.senderBotId);
    for (final BotItem b in ws.bots) {
      if (b.name == msg.senderName) return b;
    }
    return fallbackBot;
  }
}

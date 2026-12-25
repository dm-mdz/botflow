// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/chat_models.dart';
import '../theme/bf_ui_primitives.dart';
import 'multi_quote_card.dart';

/// Structured quote reference aligned 1:1 with Desktop `MessageQuoteCard.svelte` (`BF-479`).
class ResolvedMessageQuote {
  const ResolvedMessageQuote({
    this.msgId,
    this.convSeq,
    required this.sender,
    required this.snippet,
  });

  final int? msgId;
  final int? convSeq;
  final String sender;
  final String snippet;

  bool get canJump =>
      (msgId != null && msgId! > 0) || (convSeq != null && convSeq! > 0);
}

final RegExp _legacyQuoteWithBodyRe = RegExp(
  r'^>\s*([^:\n：]{1,40})[:：]\s*([^\n]+)(?:\r?\n\r?\n|\r?\n)([\s\S]*)$',
);
final RegExp _legacyQuoteOnlyRe = RegExp(
  r'^>\s*([^:\n：]{1,40})[:：]\s*([^\n]+)\s*$',
);
final RegExp _legacyBracketQuoteRe = RegExp(
  r'^>\s*\[引用\]\s*([^\n]+)(?:\r?\n\r?\n|\r?\n)?([\s\S]*)$',
);

/// Extracts a concise single-line snippet for structured quote cards & composer bar.
String formatQuoteSnippet(String content, {int maxLen = 84}) {
  final List<String> lines = content
      .split(RegExp(r'\r?\n'))
      .map((String s) => s.trim())
      .where((String s) => s.isNotEmpty)
      .toList();
  final String firstNonQuote = lines.firstWhere(
    (String s) => !s.startsWith('> '),
    orElse: () => lines.isNotEmpty ? lines.first : '',
  );
  if (firstNonQuote.isEmpty) {
    return '';
  }
  return firstNonQuote.length > maxLen
      ? '${firstNonQuote.substring(0, maxLen)}…'
      : firstNonQuote;
}

/// Parses historical markdown-quoted messages (`> Sender: snippet` or `> [引用] ...`).
({ResolvedMessageQuote? quote, String body}) parseLegacyQuotedContent(
  String content,
) {
  if (content.isEmpty || !content.startsWith('>')) {
    return (quote: null, body: content);
  }
  final RegExpMatch? bracketMatch = _legacyBracketQuoteRe.firstMatch(content);
  if (bracketMatch != null) {
    final String rawSnippet = (bracketMatch.group(1) ?? '').trim();
    final String body = (bracketMatch.group(2) ?? '').trimLeft();
    if (rawSnippet.isNotEmpty) {
      return (
        quote: ResolvedMessageQuote(
          sender: '引用消息',
          snippet: formatQuoteSnippet(rawSnippet),
        ),
        body: body,
      );
    }
  }
  final RegExpMatch? withBody = _legacyQuoteWithBodyRe.firstMatch(content);
  if (withBody != null) {
    final String sender = (withBody.group(1) ?? '').trim();
    final String snippet = (withBody.group(2) ?? '').trim();
    if (sender.isNotEmpty && snippet.isNotEmpty) {
      return (
        quote: ResolvedMessageQuote(
          sender: sender,
          snippet: formatQuoteSnippet(snippet),
        ),
        body: withBody.group(3) ?? '',
      );
    }
  }
  final RegExpMatch? onlyQuote = _legacyQuoteOnlyRe.firstMatch(content);
  if (onlyQuote != null) {
    final String sender = (onlyQuote.group(1) ?? '').trim();
    final String snippet = (onlyQuote.group(2) ?? '').trim();
    if (sender.isNotEmpty && snippet.isNotEmpty) {
      return (
        quote: ResolvedMessageQuote(
          sender: sender,
          snippet: formatQuoteSnippet(snippet),
        ),
        body: '',
      );
    }
  }
  return (quote: null, body: content);
}

/// Resolves structured quote metadata + stripped display body for a [ChatMessage].
({ResolvedMessageQuote? quote, String displayBody}) resolveMessageQuote(
  ChatMessage message,
  List<ChatMessage> conversationMessages,
) {
  final int? targetMsgId = message.replyToMsgId;
  final int? targetSeq = message.replyToSeq;
  if ((targetMsgId != null && targetMsgId > 0) ||
      (targetSeq != null && targetSeq > 0)) {
    ChatMessage? refMsg;
    for (final ChatMessage candidate in conversationMessages) {
      if (targetMsgId != null &&
          targetMsgId > 0 &&
          candidate.msgId == targetMsgId) {
        refMsg = candidate;
        break;
      }
      if (targetSeq != null &&
          targetSeq > 0 &&
          candidate.convSeq == targetSeq) {
        refMsg = candidate;
        break;
      }
    }
    if (refMsg != null) {
      final String sender = refMsg.isUser ? '我' : refMsg.senderName;
      final String snippet = formatQuoteSnippet(
        refMsg.content.isNotEmpty
            ? refMsg.content
            : (refMsg.attachments.isNotEmpty
                ? '[附件 ${refMsg.attachments.first.fileName}]'
                : '消息 #${refMsg.convSeq}'),
      );
      return (
        quote: ResolvedMessageQuote(
          msgId: refMsg.msgId > 0 ? refMsg.msgId : targetMsgId,
          convSeq: refMsg.convSeq > 0 ? refMsg.convSeq : targetSeq,
          sender: sender,
          snippet: snippet,
        ),
        displayBody: message.content,
      );
    }
    final int refNum = targetSeq ?? targetMsgId ?? 0;
    return (
      quote: ResolvedMessageQuote(
        msgId: targetMsgId,
        convSeq: targetSeq,
        sender: '回复自 #$refNum',
        snippet: '',
      ),
      displayBody: message.content,
    );
  }

  final ({ResolvedMessageQuote? quote, String body}) legacy =
      parseLegacyQuotedContent(message.content);
  return (quote: legacy.quote, displayBody: legacy.body);
}

/// Three-state quote group resolver (`BF-554`, aligned 1:1 with Desktop):
/// - Filters out `WITHDRAWN` targets from `fedMsgIds` / `replyToMsgId`.
/// - `k == 0`: hides quote card.
/// - `k == 1`: hides redundant quote on assistant replies visually adjacent across
///   `turn_trace` / `session_handoff`; otherwise returns a single [MessageQuoteCard].
/// - `k >= 2`: returns aggregated [multiQuotes] (with `'历史消息 #id'` placeholders for
///   unloaded history IDs) for [MultiQuoteCard].
({
  ResolvedMessageQuote? singleQuote,
  List<ResolvedMessageQuote> multiQuotes,
  String displayBody,
}) resolveMessageQuoteGroup(
  ChatMessage message,
  List<ChatMessage> conversationMessages, {
  ChatMessage? prevSemanticMsg,
}) {
  final List<int> candidateIds = <int>[];
  final Set<int> seen = <int>{};
  if (message.fedMsgIds.isNotEmpty) {
    for (final int id in message.fedMsgIds) {
      if (id > 0 && seen.add(id)) {
        candidateIds.add(id);
      }
    }
  } else if (message.replyToMsgId != null && message.replyToMsgId! > 0) {
    candidateIds.add(message.replyToMsgId!);
  }

  if (candidateIds.isEmpty) {
    final ({ResolvedMessageQuote? quote, String displayBody}) single =
        resolveMessageQuote(message, conversationMessages);
    final ResolvedMessageQuote? q = single.quote;
    if (q != null &&
        !message.isUser &&
        prevSemanticMsg != null &&
        ((q.msgId != null && q.msgId! > 0 && q.msgId == prevSemanticMsg.msgId) ||
            (q.convSeq != null &&
                q.convSeq! > 0 &&
                q.convSeq == prevSemanticMsg.convSeq))) {
      return (
        singleQuote: null,
        multiQuotes: const <ResolvedMessageQuote>[],
        displayBody: single.displayBody,
      );
    }
    return (
      singleQuote: q,
      multiQuotes: const <ResolvedMessageQuote>[],
      displayBody: single.displayBody,
    );
  }

  final Map<int, ChatMessage> byMsgId = <int, ChatMessage>{
    for (final ChatMessage m in conversationMessages)
      if (m.msgId > 0) m.msgId: m,
  };
  final List<ResolvedMessageQuote> resolved = <ResolvedMessageQuote>[];
  for (final int targetId in candidateIds) {
    final ChatMessage? refMsg = byMsgId[targetId];
    if (refMsg != null) {
      if (refMsg.queueState == 'WITHDRAWN') {
        continue;
      }
      final String sender = refMsg.isUser ? '我' : refMsg.senderName;
      final String snippet = formatQuoteSnippet(
        refMsg.content.isNotEmpty
            ? refMsg.content
            : (refMsg.attachments.isNotEmpty
                ? '[附件 ${refMsg.attachments.first.fileName}]'
                : '消息 #${refMsg.convSeq}'),
      );
      resolved.add(
        ResolvedMessageQuote(
          msgId: refMsg.msgId > 0 ? refMsg.msgId : targetId,
          convSeq: refMsg.convSeq > 0 ? refMsg.convSeq : null,
          sender: sender,
          snippet: snippet,
        ),
      );
    } else {
      resolved.add(
        ResolvedMessageQuote(
          msgId: targetId,
          sender: '历史消息 #$targetId',
          snippet: '',
        ),
      );
    }
  }

  if (resolved.isEmpty) {
    return (
      singleQuote: null,
      multiQuotes: const <ResolvedMessageQuote>[],
      displayBody: message.content,
    );
  }
  if (resolved.length == 1) {
    final ResolvedMessageQuote only = resolved.first;
    final bool visuallyAdjacent = !message.isUser &&
        prevSemanticMsg != null &&
        ((only.msgId != null &&
                only.msgId! > 0 &&
                only.msgId == prevSemanticMsg.msgId) ||
            (only.convSeq != null &&
                only.convSeq! > 0 &&
                only.convSeq == prevSemanticMsg.convSeq));
    return (
      singleQuote: visuallyAdjacent ? null : only,
      multiQuotes: const <ResolvedMessageQuote>[],
      displayBody: message.content,
    );
  }
  return (
    singleQuote: null,
    multiQuotes: List<ResolvedMessageQuote>.unmodifiable(resolved),
    displayBody: message.content,
  );
}

/// Shared quote slot renderer selecting [MultiQuoteCard] (`>= 2` items) or
/// single [MessageQuoteCard] (`1` item) for both Phone and Tablet chat rows.
Widget? buildChatQuoteSlot({
  required String msgKeyId,
  required ResolvedMessageQuote? singleQuote,
  required List<ResolvedMessageQuote> multiQuotes,
  VoidCallback? onJumpToQuote,
  ValueChanged<ResolvedMessageQuote>? onJumpToQuoteItem,
}) {
  if (multiQuotes.length >= 2) {
    return MultiQuoteCard(
      quotes: multiQuotes,
      msgKeyId: msgKeyId,
      onJumpToQuote: onJumpToQuoteItem,
    );
  }
  if (singleQuote != null) {
    return MessageQuoteCard(
      quote: singleQuote,
      msgKeyId: msgKeyId,
      onJump: onJumpToQuote ??
          (onJumpToQuoteItem != null ? () => onJumpToQuoteItem(singleQuote) : null),
    );
  }
  return null;
}

/// Structured quote card rendered inside user/bot chat bubbles (`BF-479`).
class MessageQuoteCard extends StatelessWidget {
  const MessageQuoteCard({
    super.key,
    required this.quote,
    required this.msgKeyId,
    this.onJump,
  });

  final ResolvedMessageQuote quote;
  final String msgKeyId;
  final VoidCallback? onJump;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final bool clickable = onJump != null && quote.canJump;

    final Widget card = Container(
      key: Key('msg_quote_card_$msgKeyId'),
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
          padding: const EdgeInsets.fromLTRB(9, 5, 10, 5),
          decoration: BoxDecoration(
            color: BfPalette.cardSubtle(isDark)
                .withValues(alpha: isDark ? 0.9 : 0.85),
            border: const Border(
              left: BorderSide(color: BfPalette.sky, width: 2.5),
            ),
          ),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            mainAxisSize: MainAxisSize.min,
            children: <Widget>[
              if (quote.sender.isNotEmpty)
                Text(
                  quote.sender,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 11.5,
                    fontWeight: FontWeight.w600,
                    color: secondaryFg,
                  ),
                ),
              if (quote.snippet.isNotEmpty) ...<Widget>[
                const SizedBox(height: 1),
                Text(
                  quote.snippet,
                  maxLines: 2,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 11.5,
                    height: 1.35,
                    color: mutedFg,
                  ),
                ),
              ],
            ],
          ),
        ),
      ),
    );

    if (!clickable) {
      return card;
    }
    return Tooltip(
      message: '跳转到原消息',
      child: GestureDetector(
        key: Key('msg_quote_jump_$msgKeyId'),
        behavior: HitTestBehavior.opaque,
        onTap: onJump,
        child: card,
      ),
    );
  }
}

/// Top quote reply bar above [ChatComposerBar] (`BF-479`).
class ComposerQuoteBar extends StatelessWidget {
  const ComposerQuoteBar({
    super.key,
    required this.replyTarget,
    required this.onClear,
  });

  final ChatMessage replyTarget;
  final VoidCallback onClear;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final String sender =
        replyTarget.isUser ? '我' : replyTarget.senderName;
    final String snippet = formatQuoteSnippet(
      replyTarget.content.isNotEmpty
          ? replyTarget.content
          : '消息 #${replyTarget.convSeq}',
    );

    return Container(
      key: const Key('composer_reply_banner'),
      margin: const EdgeInsets.only(bottom: 6),
      decoration: BoxDecoration(
        color: BfPalette.card(isDark),
        borderRadius: BorderRadius.circular(10),
        border: Border.all(color: BfPalette.border(isDark)),
      ),
      clipBehavior: Clip.antiAlias,
      child: Container(
        padding: const EdgeInsets.fromLTRB(10, 6, 8, 6),
        decoration: const BoxDecoration(
          border: Border(
            left: BorderSide(color: BfPalette.sky, width: 3),
          ),
        ),
        child: Row(
          children: <Widget>[
            const BfLinearIcon(
              BfIconKind.quote,
              size: 13,
              color: BfPalette.sky,
            ),
            const SizedBox(width: 6),
            ConstrainedBox(
              constraints: const BoxConstraints(maxWidth: 112),
              child: Text(
                sender,
                maxLines: 1,
                overflow: TextOverflow.ellipsis,
                style: TextStyle(
                  fontSize: 12,
                  fontWeight: FontWeight.w600,
                  color: primaryFg,
                ),
              ),
            ),
            if (snippet.isNotEmpty) ...<Widget>[
              const SizedBox(width: 6),
              Expanded(
                child: Text(
                  snippet,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(fontSize: 11.5, color: mutedFg),
                ),
              ),
            ] else
              const Spacer(),
            const SizedBox(width: 4),
            Tooltip(
              message: '取消引用',
              child: GestureDetector(
                key: const Key('composer_clear_reply_btn'),
                behavior: HitTestBehavior.opaque,
                onTap: onClear,
                child: Padding(
                  padding: const EdgeInsets.all(4),
                  child: BfLinearIcon(
                    BfIconKind.close,
                    size: 13,
                    color: mutedFg,
                  ),
                ),
              ),
            ),
          ],
        ),
      ),
    );
  }
}

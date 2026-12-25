// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../state/chat_models.dart';
import '../theme/bf_ui_primitives.dart';

/// Pure 3-part Desktop-parity eligibility guard for `"点击继续"` (`BF-639-D`):
/// Returns `true` ONLY when:
/// 1. [isLatestAssistantMsg] is `true` (never shown on historical aborted turns);
/// 2. [message] is a non-user, non-streaming turn aborted by a genuine crash/timeout
///    (`isCrashOrTimeoutAbort`: NEVER `'user_stop'`, `'preempt_human'`, `'superseded'`);
/// 3. [isBotBusy] is `false` (hidden while the bot is actively running).
bool shouldShowContinueButton({
  required ChatMessage message,
  required bool isLatestAssistantMsg,
  required bool isBotBusy,
}) {
  return isLatestAssistantMsg &&
      !message.isUser &&
      !message.isStreamingStatus &&
      message.isCrashOrTimeoutAbort &&
      !isBotBusy;
}

/// Resolves localized status chip label for error/aborted/interrupted messages (`BF-639-D`).
String abortedStatusPillLabel(ChatMessage message) {
  if (message.isErrorStatus) {
    return '执行失败';
  }
  return switch (message.abortReason.trim().toLowerCase()) {
    'user_stop' => '已停止',
    'preempt_human' || 'superseded' => '已切换新请求',
    _ => message.msgStatus == 'interrupted' ? '已中断' : '已中止',
  };
}

/// Resolves semantic status chip color for error/aborted/interrupted messages (`BF-639-D`).
Color abortedStatusPillColor(ChatMessage message, bool isDark) {
  if (message.isErrorStatus) {
    return BfPalette.rose;
  }
  final String reason = message.abortReason.trim().toLowerCase();
  if (reason == 'user_stop' ||
      reason == 'preempt_human' ||
      reason == 'superseded') {
    return BfPalette.textMuted(isDark);
  }
  return BfPalette.amber;
}

/// Resolves trailing `pendingReviewIndex` (`BF-497`) and `latestAssistantIndex`
/// (`BF-639-D`) in a single reverse pass over [messages].
({int? pendingReviewIndex, int? latestAssistantIndex})
    resolveTrailingMessageIndices(
  List<ChatMessage> messages, {
  required bool showLiveStream,
}) {
  int? pendingReviewIndex;
  int? latestAssistantIndex;
  bool sawNonMetaTail = false;
  for (int i = messages.length - 1; i >= 0; i -= 1) {
    final ChatMessage tail = messages[i];
    if (tail.isSessionHandoff || tail.isTurnTrace || tail.isSystemMessage) {
      continue;
    }
    if (!sawNonMetaTail) {
      sawNonMetaTail = true;
      if (!showLiveStream &&
          !tail.isUser &&
          !tail.isStreamingStatus &&
          !tail.isErrorStatus &&
          !tail.isAbortedOrInterrupted &&
          tail.status != 'error' &&
          tail.status != 'cancelled') {
        pendingReviewIndex = i;
      }
    }
    if (!tail.isUser) {
      latestAssistantIndex = i;
      break;
    }
  }
  return (
    pendingReviewIndex: pendingReviewIndex,
    latestAssistantIndex: latestAssistantIndex,
  );
}

/// Combined status pill + optional scoped `"点击继续"` action for error/aborted
/// assistant turns (`BF-639-D`).
class ChatAbortedStatusRow extends StatelessWidget {
  const ChatAbortedStatusRow({
    super.key,
    required this.message,
    this.onContinue,
  });

  final ChatMessage message;
  final VoidCallback? onContinue;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    return Padding(
      padding: const EdgeInsets.only(top: 6),
      child: Wrap(
        spacing: 8,
        runSpacing: 6,
        crossAxisAlignment: WrapCrossAlignment.center,
        children: <Widget>[
          BfStatusPill(
            label: abortedStatusPillLabel(message),
            color: abortedStatusPillColor(message, isDark),
          ),
          if (onContinue != null)
            ChatContinueTurnButton(
              msgKeyId: message.clientMsgId,
              onPressed: onContinue!,
            ),
        ],
      ),
    );
  }
}

/// Compact hairline action pill triggering `5913 chat.msg.continue` on crashed/timed-out
/// assistant turns (`BF-639-D`, zero emoji).
class ChatContinueTurnButton extends StatelessWidget {
  const ChatContinueTurnButton({
    super.key,
    required this.msgKeyId,
    required this.onPressed,
  });

  final String msgKeyId;
  final VoidCallback onPressed;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    return Material(
      color: BfPalette.cardSubtle(isDark),
      shape: RoundedRectangleBorder(
        borderRadius: BorderRadius.circular(999),
        side: BorderSide(color: BfPalette.borderStrong(isDark)),
      ),
      clipBehavior: Clip.antiAlias,
      child: InkWell(
        key: Key('chat_continue_turn_btn_$msgKeyId'),
        onTap: onPressed,
        child: Padding(
          padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 4),
          child: Row(
            mainAxisSize: MainAxisSize.min,
            children: <Widget>[
              BfLinearIcon(
                BfIconKind.refresh,
                size: 12,
                color: primaryFg,
              ),
              const SizedBox(width: 4),
              Text(
                '点击继续',
                style: TextStyle(
                  fontSize: 11.5,
                  fontWeight: FontWeight.w600,
                  color: primaryFg,
                ),
              ),
            ],
          ),
        ),
      ),
    );
  }
}

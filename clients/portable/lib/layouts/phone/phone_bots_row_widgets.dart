// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/chat_state.dart';
import '../../shared/state/presence_state.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/theme/ui_text_sanitizer.dart';
import '../../shared/widgets/group_chat_widgets.dart';
import '../../shared/widgets/plush_avatar.dart';
import '../../shared/widgets/plush_status_badge.dart';

const Set<String> _genericRolePlaceholders = <String>{
  '协作成员',
  '专项协作成员',
  '项目管理助手',
  '一级项目管理',
  '二级管理',
  '工头',
  '岗位成员',
  '成员',
  '弹性临时工',
};

String formatBotListMsgTime(int createdAtMs) {
  if (createdAtMs <= 0) {
    return '';
  }
  final DateTime dt = DateTime.fromMillisecondsSinceEpoch(createdAtMs);
  final DateTime now = DateTime.now();
  final bool sameDay =
      dt.year == now.year && dt.month == now.month && dt.day == now.day;
  final String hh = dt.hour.toString().padLeft(2, '0');
  final String mm = dt.minute.toString().padLeft(2, '0');
  if (sameDay) {
    return '$hh:$mm';
  }
  return '${dt.month}/${dt.day}';
}

String latestBotListPreview(List<ChatMessage> msgs, String fallback) {
  if (msgs.isEmpty) {
    return fallback;
  }
  final ChatMessage last = msgs.last;
  final String clean = last.content.replaceAll(RegExp(r'\s+'), ' ').trim();
  if (clean.isNotEmpty) {
    return clean;
  }
  if (last.attachments.isNotEmpty) {
    return '[附件] ${last.attachments.first.fileName}';
  }
  return fallback;
}

/// Value-equal per-conversation latest message summary for Riverpod `.select(...)`
/// so streaming deltas in unrelated conversations cause 0 Bot-list row rebuilds (`J2`).
({String preview, int createdAtMs}) resolveBotListPreviewSummary(
  ChatState chat,
  int convId, {
  String fallback = '',
}) {
  if (convId <= 0) {
    return (preview: fallback, createdAtMs: 0);
  }
  final List<ChatMessage> msgs = chat.messagesFor(convId);
  if (msgs.isEmpty) {
    return (preview: fallback, createdAtMs: 0);
  }
  return (
    preview: latestBotListPreview(msgs, fallback),
    createdAtMs: msgs.last.createdAtMs,
  );
}

/// Petite inline badge (`一级管理` / `工头` / `临时`) matching Desktop sidebar elegance.
class BotTierMiniBadge extends StatelessWidget {
  const BotTierMiniBadge({
    super.key,
    required this.label,
    required this.color,
    required this.isDark,
  });

  final String label;
  final Color color;
  final bool isDark;

  @override
  Widget build(BuildContext context) {
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 5, vertical: 1.5),
      decoration: BoxDecoration(
        color: color.withValues(alpha: isDark ? 0.18 : 0.11),
        borderRadius: BorderRadius.circular(5),
      ),
      child: Text(
        label,
        maxLines: 1,
        style: TextStyle(
          fontSize: 10,
          height: 1.15,
          fontWeight: FontWeight.w600,
          color: color,
        ),
      ),
    );
  }
}

/// Compact group conversation row rendered inside [PhoneBotsTab].
class PhoneGroupConvRow extends ConsumerWidget {
  const PhoneGroupConvRow({
    super.key,
    required this.conv,
    required this.workspace,
    this.chat,
    required this.onOpenGroupChat,
  });

  final ConversationItem conv;
  final WorkspaceState workspace;
  final ChatState? chat;
  final ValueChanged<ConversationItem> onOpenGroupChat;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final String fallback = '${conv.memberBotIds.length} 位成员';
    final ({String preview, int createdAtMs}) summary = chat != null
        ? resolveBotListPreviewSummary(chat!, conv.id, fallback: fallback)
        : ref.watch(
            chatProvider.select(
              (ChatState s) =>
                  resolveBotListPreviewSummary(s, conv.id, fallback: fallback),
            ),
          );
    final String preview = summary.preview;
    final String timeLabel =
        summary.createdAtMs > 0 ? formatBotListMsgTime(summary.createdAtMs) : '';

    return RepaintBoundary(
      child: Row(
      children: <Widget>[
        Expanded(
          child: InkWell(
            key: Key('conv_row_${conv.id}'),
            borderRadius: BorderRadius.circular(12),
            onTap: () => onOpenGroupChat(conv),
            onLongPress: () => GroupMembersSheet.show(context, conv.id),
            child: Padding(
              padding: const EdgeInsets.fromLTRB(10, 6.5, 4, 6.5),
              child: Row(
                children: <Widget>[
                  GroupAvatar(
                    members: conv.memberBotIds
                        .map(workspace.botById)
                        .whereType<BotItem>()
                        .toList(),
                    size: 32,
                  ),
                  const SizedBox(width: 10),
                  Expanded(
                    child: Column(
                      mainAxisSize: MainAxisSize.min,
                      crossAxisAlignment: CrossAxisAlignment.start,
                      children: <Widget>[
                        Row(
                          children: <Widget>[
                            Flexible(
                              child: Text(
                                conv.title,
                                maxLines: 1,
                                overflow: TextOverflow.ellipsis,
                                style: TextStyle(
                                  fontSize: 13.5,
                                  fontWeight: FontWeight.w600,
                                  color: primaryFg,
                                ),
                              ),
                            ),
                            const Spacer(),
                            if (timeLabel.isNotEmpty)
                              Text(
                                timeLabel,
                                style: TextStyle(
                                  fontSize: 10.5,
                                  color: secondaryFg,
                                ),
                              ),
                          ],
                        ),
                        const SizedBox(height: 1.5),
                        Text(
                          preview,
                          maxLines: 1,
                          overflow: TextOverflow.ellipsis,
                          style: TextStyle(fontSize: 11.5, color: secondaryFg),
                        ),
                      ],
                    ),
                  ),
                ],
              ),
            ),
          ),
        ),
        GestureDetector(
          key: Key('conv_more_${conv.id}'),
          behavior: HitTestBehavior.opaque,
          onTap: () => GroupMembersSheet.show(context, conv.id),
          child: SizedBox(
            width: 44,
            height: 44,
            child: Center(
              child: BfLinearIcon(
                BfIconKind.more,
                size: 14.5,
                color: secondaryFg.withValues(alpha: 0.72),
              ),
            ),
          ),
        ),
      ],
    ),
    );
  }
}

/// Petite, refined 3-tier Bot row (`46–48pt` height, `32pt` avatar, zero idle clutter):
/// - Tier-1 (`isDirector: true`): star badge on 32pt avatar, petite `一级管理` badge,
///   ALWAYS a leaf (0 expand/collapse chevron).
/// - Tier-2 (`isForeman: true`): manager-style subtle row weight, NO star badge,
///   petite `工头` badge, retains `44x44` expand/collapse chevron for children.
/// - Tier-3 worker: clean compact row; inline status only appears when busy/paused/error.
class PhoneBotDirectoryRow extends ConsumerWidget {
  const PhoneBotDirectoryRow({
    super.key,
    required this.bot,
    this.isBusy = false,
    this.msgs,
    this.convId,
    required this.onTap,
    required this.onMore,
    this.isDirector = false,
    this.isForeman = false,
    this.busySubCount = 0,
    this.hasUnread = false,
    this.hasCollapsibleChildren = false,
    this.childrenExpanded = true,
    this.onToggleChildren,
  });

  final BotItem bot;
  final bool isBusy;
  final List<ChatMessage>? msgs;
  final int? convId;
  final VoidCallback onTap;
  final ValueChanged<Rect?> onMore;
  final bool isDirector;
  final bool isForeman;
  final int busySubCount;
  final bool hasUnread;
  final bool hasCollapsibleChildren;
  final bool childrenExpanded;
  final VoidCallback? onToggleChildren;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final BotStatusDisplay statusInfo = ref.watch(botStatusDisplayProvider(bot.id));
    final BotDisplayStatus status = statusInfo.status;
    final bool showInlineStatus =
        status != BotDisplayStatus.idle && status != BotDisplayStatus.probing;
    final Color statusColor = plushStatusColor(status, isDark);

    final String latestMsg;
    final String timeLabel;
    if (msgs != null) {
      latestMsg = msgs!.isNotEmpty ? latestBotListPreview(msgs!, '') : '';
      timeLabel =
          msgs!.isNotEmpty ? formatBotListMsgTime(msgs!.last.createdAtMs) : '';
    } else if (convId != null && convId! > 0) {
      final ({String preview, int createdAtMs}) summary = ref.watch(
        chatProvider.select(
          (ChatState s) => resolveBotListPreviewSummary(s, convId!),
        ),
      );
      latestMsg = summary.preview;
      timeLabel = summary.createdAtMs > 0
          ? formatBotListMsgTime(summary.createdAtMs)
          : '';
    } else {
      latestMsg = '';
      timeLabel = '';
    }

    final String customRole = bot.roleTitle.trim();
    final String meaningfulRole =
        customRole.isNotEmpty && !_genericRolePlaceholders.contains(customRole)
            ? customRole
            : '';
    final String rawSubtitleText =
        latestMsg.isNotEmpty ? latestMsg : meaningfulRole;
    final ({String text, bool hasWarningPrefix}) sanitizedPreview =
        sanitizeBotPreviewText(rawSubtitleText);
    final String subtitleText = sanitizedPreview.text;
    final bool hasWarnPrefix = sanitizedPreview.hasWarningPrefix;

    // Tier-1 「一级项目管理」 is ALWAYS a strict leaf node (0 chevron).
    final bool showChevron =
        !isDirector && hasCollapsibleChildren && onToggleChildren != null;
    final String? badgeLabel =
        isDirector ? '一级管理' : (isForeman ? '二级管理' : null);
    final Color badgeColor = isDirector
        ? BfPalette.amber
        : (isDark ? const Color(0xFF93C5FD) : const Color(0xFF4F46E5));

    final Widget rowContent = Row(
      children: <Widget>[
        if (showChevron)
          GestureDetector(
            key: Key('phone_tree_foreman_toggle_${bot.id}'),
            behavior: HitTestBehavior.opaque,
            onTap: onToggleChildren,
            child: SizedBox(
              width: 44,
              height: 44,
              child: Center(
                child: AnimatedRotation(
                  duration: const Duration(milliseconds: 140),
                  turns: childrenExpanded ? 0 : -0.25,
                  child: BfLinearIcon(
                    BfIconKind.chevronDown,
                    size: 14,
                    color: secondaryFg.withValues(alpha: 0.78),
                  ),
                ),
              ),
            ),
          ),
        Expanded(
          child: Builder(
            builder: (BuildContext rowCtx) => InkWell(
              key: Key('bot_row_${bot.id}'),
              borderRadius: BorderRadius.circular(12),
              onTap: onTap,
              onLongPress: () => onMore(_globalRectOfContext(rowCtx)),
              child: ConstrainedBox(
              constraints: const BoxConstraints(minHeight: 46),
              child: Padding(
                padding: EdgeInsets.fromLTRB(
                  isDirector
                      ? 6
                      : (showChevron ? 0 : (isForeman ? 8 : 18)),
                  6.5,
                  4,
                  6.5,
                ),
                child: Row(
                  children: <Widget>[
                    PlushAvatar(
                      accentColor: Color(bot.accentColorValue),
                      label: bot.name,
                      avatarJson: bot.avatarJson,
                      bot: bot,
                      isBusy: isBusy,
                      isManager: isDirector,
                      showManagerStar: isDirector,
                      interactive: true,
                      size: 32,
                    ),
                    const SizedBox(width: 10),
                    Expanded(
                      child: LayoutBuilder(
                        builder: (BuildContext _, BoxConstraints textBox) {
                          final bool narrowReflow = textBox.maxWidth < 210.0;
                          final Widget nameText = Text(
                            bot.name,
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(
                              fontSize: 13.5,
                              fontWeight: (isDirector || isForeman)
                                  ? FontWeight.w700
                                  : FontWeight.w600,
                              color: primaryFg,
                            ),
                          );
                          final Widget? indicators =
                              (busySubCount > 0 || hasUnread)
                                  ? Padding(
                                      padding: EdgeInsets.only(
                                        right: timeLabel.isNotEmpty ? 6 : 0,
                                      ),
                                      child: Row(
                                        key: Key('bot_indicators_${bot.id}'),
                                        mainAxisSize: MainAxisSize.min,
                                        children: <Widget>[
                                          if (busySubCount > 0)
                                            Container(
                                              key: Key(
                                                'foreman_busy_count_${bot.id}',
                                              ),
                                              padding:
                                                  const EdgeInsets.symmetric(
                                                horizontal: 5,
                                                vertical: 1,
                                              ),
                                              decoration: BoxDecoration(
                                                color: BfPalette.sky.withValues(
                                                  alpha: isDark ? 0.22 : 0.14,
                                                ),
                                                borderRadius:
                                                    BorderRadius.circular(999),
                                              ),
                                              child: Text(
                                                '$busySubCount',
                                                style: const TextStyle(
                                                  fontSize: 10.5,
                                                  fontWeight: FontWeight.w700,
                                                  color: BfPalette.sky,
                                                  fontFeatures: <FontFeature>[
                                                    FontFeature.tabularFigures(),
                                                  ],
                                                ),
                                              ),
                                            ),
                                          if (busySubCount > 0 && hasUnread)
                                            const SizedBox(width: 4),
                                          if (hasUnread)
                                            Container(
                                              key: Key(
                                                'bot_unread_dot_${bot.id}',
                                              ),
                                              width: 7,
                                              height: 7,
                                              decoration: const BoxDecoration(
                                                color: BfPalette.sky,
                                                shape: BoxShape.circle,
                                              ),
                                            ),
                                        ],
                                      ),
                                    )
                                  : null;
                          final Widget? timeWidget = timeLabel.isNotEmpty
                              ? Text(
                                  timeLabel,
                                  style: TextStyle(
                                    fontSize: 10,
                                    color: secondaryFg.withValues(alpha: 0.78),
                                  ),
                                )
                              : null;
                          final Widget? previewLine =
                              (subtitleText.isNotEmpty || hasWarnPrefix)
                                  ? Row(
                                      children: <Widget>[
                                        if (hasWarnPrefix) ...<Widget>[
                                          BfLinearIcon(
                                            BfIconKind.alertCircle,
                                            key: Key(
                                              'bot_preview_warn_icon_${bot.id}',
                                            ),
                                            size: 12,
                                            color: BfPalette.amber,
                                          ),
                                          const SizedBox(width: 4),
                                        ],
                                        Expanded(
                                          child: Text(
                                            subtitleText,
                                            maxLines: 1,
                                            overflow: TextOverflow.ellipsis,
                                            style: TextStyle(
                                              fontSize: 11.5,
                                              color: secondaryFg,
                                            ),
                                          ),
                                        ),
                                      ],
                                    )
                                  : null;

                          if (narrowReflow) {
                            final bool hasMetaRow = badgeLabel != null ||
                                showInlineStatus ||
                                indicators != null ||
                                timeWidget != null;
                            return Column(
                              mainAxisSize: MainAxisSize.min,
                              crossAxisAlignment: CrossAxisAlignment.start,
                              children: <Widget>[
                                SizedBox(width: double.infinity, child: nameText),
                                if (hasMetaRow) ...<Widget>[
                                  const SizedBox(height: 2),
                                  Row(
                                    children: <Widget>[
                                      Expanded(
                                        child: Row(
                                          children: <Widget>[
                                            if (badgeLabel != null)
                                              Flexible(
                                                child: BotTierMiniBadge(
                                                  key: Key(
                                                    'bot_role_badge_${bot.id}',
                                                  ),
                                                  label: badgeLabel,
                                                  color: badgeColor,
                                                  isDark: isDark,
                                                ),
                                              ),
                                            if (badgeLabel != null &&
                                                showInlineStatus)
                                              const SizedBox(width: 4),
                                            if (showInlineStatus)
                                              Flexible(
                                                child: Text(
                                                  status.label,
                                                  key: Key(
                                                    'bot_active_status_${bot.id}',
                                                  ),
                                                  maxLines: 1,
                                                  overflow:
                                                      TextOverflow.ellipsis,
                                                  style: TextStyle(
                                                    fontSize: 10.5,
                                                    fontWeight: FontWeight.w600,
                                                    color: statusColor,
                                                  ),
                                                ),
                                              ),
                                          ],
                                        ),
                                      ),
                                      if (indicators != null) ...<Widget>[
                                        const SizedBox(width: 4),
                                        indicators,
                                      ],
                                      if (timeWidget != null) ...<Widget>[
                                        if (indicators == null)
                                          const SizedBox(width: 4),
                                        timeWidget,
                                      ],
                                    ],
                                  ),
                                ],
                                if (previewLine != null) ...<Widget>[
                                  const SizedBox(height: 1.5),
                                  previewLine,
                                ],
                              ],
                            );
                          }

                          final bool hasLine2 = badgeLabel != null ||
                              showInlineStatus ||
                              previewLine != null;
                          return Column(
                            mainAxisSize: MainAxisSize.min,
                            crossAxisAlignment: CrossAxisAlignment.start,
                            children: <Widget>[
                              Row(
                                children: <Widget>[
                                  Expanded(child: nameText),
                                  if (indicators != null) ...<Widget>[
                                    const SizedBox(width: 6),
                                    indicators,
                                  ],
                                  if (timeWidget != null) ...<Widget>[
                                    if (indicators == null)
                                      const SizedBox(width: 6),
                                    timeWidget,
                                  ],
                                ],
                              ),
                              if (hasLine2) ...<Widget>[
                                const SizedBox(height: 2),
                                Row(
                                  children: <Widget>[
                                    if (badgeLabel != null) ...<Widget>[
                                      BotTierMiniBadge(
                                        key: Key('bot_role_badge_${bot.id}'),
                                        label: badgeLabel,
                                        color: badgeColor,
                                        isDark: isDark,
                                      ),
                                      const SizedBox(width: 5),
                                    ],
                                    if (showInlineStatus) ...<Widget>[
                                      Text(
                                        status.label,
                                        key: Key('bot_active_status_${bot.id}'),
                                        style: TextStyle(
                                          fontSize: 10.5,
                                          fontWeight: FontWeight.w600,
                                          color: statusColor,
                                        ),
                                      ),
                                      const SizedBox(width: 5),
                                    ],
                                    if (previewLine != null)
                                      Expanded(child: previewLine),
                                  ],
                                ),
                              ],
                            ],
                          );
                        },
                      ),
                    ),
                  ],
                ),
              ),
            ),
          ),
        ),
        ),
        Builder(
          builder: (BuildContext btnCtx) => GestureDetector(
            key: Key('bot_more_${bot.id}'),
            behavior: HitTestBehavior.opaque,
            onTap: () => onMore(_globalRectOfContext(btnCtx)),
            child: SizedBox(
              width: 44,
              height: 44,
              child: Center(
                child: BfLinearIcon(
                  BfIconKind.more,
                  size: 14.5,
                  color: secondaryFg.withValues(alpha: 0.72),
                ),
              ),
            ),
          ),
        ),
      ],
    );

    if (isForeman) {
      return RepaintBoundary(
        child: Container(
          key: Key('foreman_row_container_${bot.id}'),
          margin: const EdgeInsets.only(top: 2),
          decoration: BoxDecoration(
            border: Border(
              top: BorderSide(
                color: BfPalette.borderSubtle(isDark),
                width: 0.6,
              ),
            ),
          ),
          child: rowContent,
        ),
      );
    }
    return RepaintBoundary(child: rowContent);
  }
}

Rect? _globalRectOfContext(BuildContext ctx) {
  final RenderObject? ro = ctx.findRenderObject();
  if (ro is RenderBox && ro.hasSize) {
    final Offset topLeft = ro.localToGlobal(Offset.zero);
    return topLeft & ro.size;
  }
  return null;
}

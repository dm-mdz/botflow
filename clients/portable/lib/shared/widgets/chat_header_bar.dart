import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/vendors.gen.dart';
import '../state/app_providers.dart';
import '../state/chat_state.dart';
import '../state/presence_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'chat_popovers_and_sheets.dart';
import 'group_chat_widgets.dart';
import 'plush_avatar.dart';

/// Chat top header showing active Bot or Group conversation, 3-perspective switcher,
/// M2 presence status, context ring, and collapsible message search bar.
class ChatHeaderBar extends ConsumerWidget {
  const ChatHeaderBar({
    super.key,
    required this.bot,
    required this.convId,
    this.conversation,
    this.onTapBotSpace,
    this.onSelectConversation,
    this.showBackButton = false,
    this.onBack,
  });

  final BotItem bot;
  final int convId;
  final ConversationItem? conversation;
  final VoidCallback? onTapBotSpace;
  final ValueChanged<ConversationItem>? onSelectConversation;
  final bool showBackButton;
  final VoidCallback? onBack;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);

    final WorkspaceState ws = ref.watch(workspaceProvider);
    final ConversationItem? resolvedConv = conversation ?? ws.conversationById(convId);
    final bool isGroup = resolvedConv?.isGroup ?? false;
    final List<BotItem> groupMembers = isGroup
        ? resolvedConv!.memberBotIds.map(ws.botById).whereType<BotItem>().toList()
        : const <BotItem>[];

    final BotPresenceEntry? presence = ref.watch(presenceProvider.select((PresenceState s) => s.forBot(bot.id)));
    final ContextUsage usage = ref.watch(chatProvider.select((ChatState s) => s.usageFor(convId)));
    final bool searchOpen = ref.watch(searchBarVisibleProvider);
    final bool isBusy = presence?.isBusy ?? false;
    final List<VendorSpec> catalogVendors = ref.watch(liveCatalogVendorsProvider);
    final VendorSpec liveVendor = ModelTierSelectionHelper.vendorSpecFor(bot.vendorId, catalogVendors: catalogVendors);

    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 8),
      decoration: BoxDecoration(
        color: BfPalette.card(isDark),
        border: Border(bottom: BorderSide(color: BfPalette.border(isDark))),
      ),
      child: Column(
        children: <Widget>[
          Row(
            children: <Widget>[
              if (showBackButton) ...<Widget>[
                BfGlassCircleButton(
                  size: 32,
                  tooltip: '返回',
                  onTap: onBack ?? () {},
                  child: BfLinearIcon(BfIconKind.chevronLeft, size: 16, color: primaryFg),
                ),
                const SizedBox(width: 8),
              ],
              Expanded(
                child: InkWell(
                  onTap: isGroup ? () => GroupMembersSheet.show(context, convId) : onTapBotSpace,
                  borderRadius: BorderRadius.circular(10),
                  child: Row(
                    children: <Widget>[
                      if (isGroup)
                        GroupAvatar(members: groupMembers, size: 40)
                      else
                        PlushAvatar(
                          accentColor: Color(bot.accentColorValue), label: bot.name,
                          avatarJson: bot.avatarJson, size: 40, isBusy: isBusy, isManager: bot.isManager,
                        ),
                      const SizedBox(width: 8),
                      Expanded(
                        child: Column(
                          crossAxisAlignment: CrossAxisAlignment.start,
                          children: <Widget>[
                            Text(
                              isGroup ? resolvedConv!.title : bot.name,
                              maxLines: 1, overflow: TextOverflow.ellipsis,
                              style: TextStyle(fontSize: 14, fontWeight: FontWeight.w700, color: primaryFg),
                            ),
                            Text(
                              isGroup
                                  ? '群聊 · ${groupMembers.length} 位 Bot · ${ws.perspective.label}'
                                  : '${liveVendor.shortLabel} · ${formatComposerModelPill(bot.vendorId, bot.modelId, bot.reasoningTier, catalogVendors: catalogVendors, serviceTier: bot.serviceTier)} · ${isBusy ? '运行中' : '空闲'}',
                              maxLines: 1, overflow: TextOverflow.ellipsis,
                              style: TextStyle(fontSize: 11.5, color: secondaryFg),
                            ),
                          ],
                        ),
                      ),
                    ],
                  ),
                ),
              ),
              IconButton(
                key: const Key('chat_perspective_btn'),
                onPressed: () {
                  ChatPerspectivePopover.show(
                    context,
                    activeConvId: convId,
                    onSelectConversation: (ConversationItem next) {
                      ref.read(workspaceProvider.notifier).selectConversation(next.id);
                      ref.read(chatProvider.notifier).selectConversation(next.id);
                      onSelectConversation?.call(next);
                    },
                  );
                },
                icon: BfLinearIcon(BfIconKind.layers, size: 18, color: primaryFg),
                tooltip: '视角与会话切换（${ws.perspective.label}）',
              ),
              ContextRingIndicator(
                ratio: usage.ratio,
                usage: usage,
                onCompact: () => ref.read(chatProvider.notifier).executeSlashCommand(
                  projId: bot.projId, convId: convId, botId: bot.id, rawCommand: '/compact',
                ),
              ),
              IconButton(
                key: const Key('chat_search_toggle_btn'),
                onPressed: () => ref.read(searchBarVisibleProvider.notifier).state = !searchOpen,
                icon: BfLinearIcon(BfIconKind.search, size: 18, color: primaryFg),
                tooltip: '搜索历史消息',
              ),
            ],
          ),
          if (searchOpen)
            Padding(
              padding: const EdgeInsets.only(top: 6),
              child: Container(
                height: 38,
                padding: const EdgeInsets.symmetric(horizontal: 12),
                decoration: BoxDecoration(
                  color: BfPalette.cardSubtle(isDark),
                  borderRadius: BorderRadius.circular(999),
                  border: Border.all(color: BfPalette.border(isDark)),
                ),
                child: Row(
                  children: <Widget>[
                    BfLinearIcon(BfIconKind.search, size: 14, color: secondaryFg),
                    const SizedBox(width: 8),
                    Expanded(
                      child: TextField(
                        key: const Key('chat_search_field'),
                        style: TextStyle(fontSize: 13, color: primaryFg),
                        decoration: InputDecoration(
                          filled: false, isDense: true, hintText: '搜索当前对话消息…',
                          hintStyle: TextStyle(fontSize: 13, color: secondaryFg),
                          border: InputBorder.none, enabledBorder: InputBorder.none,
                          focusedBorder: InputBorder.none, contentPadding: EdgeInsets.zero,
                        ),
                        onChanged: (String v) => ref.read(chatProvider.notifier).setSearchQuery(v),
                      ),
                    ),
                    GestureDetector(
                      onTap: () {
                        ref.read(chatProvider.notifier).setSearchQuery('');
                        ref.read(searchBarVisibleProvider.notifier).state = false;
                      },
                      child: BfLinearIcon(BfIconKind.close, size: 14, color: secondaryFg),
                    ),
                  ],
                ),
              ),
            ),
        ],
      ),
    );
  }
}

/// Circular 36dp downward-arrow scroll-to-bottom button (`BF-494`).
class ChatScrollToBottomButton extends StatelessWidget {
  const ChatScrollToBottomButton({super.key, required this.isStreaming, required this.onTap});
  final bool isStreaming;
  final VoidCallback onTap;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    return Tooltip(
      message: '回到底部',
      child: GestureDetector(
        key: const Key('chat_scroll_to_bottom_btn'),
        behavior: HitTestBehavior.opaque,
        onTap: onTap,
        child: Stack(clipBehavior: Clip.none, children: <Widget>[
          Container(
            width: 36, height: 36, alignment: Alignment.center,
            decoration: BoxDecoration(
              color: BfPalette.card(isDark), shape: BoxShape.circle,
              border: Border.all(color: BfPalette.border(isDark)),
              boxShadow: <BoxShadow>[
                BoxShadow(color: Colors.black.withValues(alpha: isDark ? 0.36 : 0.12), blurRadius: 12, offset: const Offset(0, 4)),
              ],
            ),
            child: Transform.rotate(
              angle: math.pi,
              child: BfLinearIcon(BfIconKind.arrowUp, size: 16, color: BfPalette.textPrimary(isDark), strokeWidth: 1.9),
            ),
          ),
          if (isStreaming)
            Positioned(
              top: -1, right: -1,
              child: Container(
                key: const Key('chat_scroll_to_bottom_stream_dot'),
                width: 9, height: 9,
                decoration: BoxDecoration(
                  color: BfPalette.sky, shape: BoxShape.circle,
                  border: Border.all(color: BfPalette.card(isDark), width: 1.5),
                ),
              ),
            ),
        ]),
      ),
    );
  }
}

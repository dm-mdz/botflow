// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/chat_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';
import 'chat_free_select_sheet.dart';
import 'desktop_modal_frame.dart';
import 'group_chat_widgets.dart';
import 'plush_avatar.dart';

export '../../layouts/bot_dynamic_memory_view.dart';
export 'chat_free_select_sheet.dart';
export 'composer_add_context_popover.dart';
export 'composer_floating_popover.dart';
export 'composer_model_popover.dart';
export 'composer_perm_popover.dart';
export 'model_tier_selector.dart';

/// 3-perspective switcher (`会话 / Bot / Session`) + historical conversation list
/// (`ChatPerspectivePopover`).
class ChatPerspectivePopover extends ConsumerWidget {
  const ChatPerspectivePopover({
    super.key,
    required this.activeConvId,
    required this.onSelectConversation,
    this.onToggleSearch,
  });

  final int activeConvId;
  final ValueChanged<ConversationItem> onSelectConversation;
  final VoidCallback? onToggleSearch;

  static Future<void> show(
    BuildContext context, {
    required int activeConvId,
    required ValueChanged<ConversationItem> onSelectConversation,
    VoidCallback? onToggleSearch,
  }) =>
      showBfAdaptiveModal<void>(
        context: context,
        maxWidth: 380,
        maxHeightFactor: 0.72,
        builder: (_) => ChatPerspectivePopover(
          activeConvId: activeConvId,
          onSelectConversation: onSelectConversation,
          onToggleSearch: onToggleSearch,
        ),
      );

  /// Top-right anchored floating `r=18` popover (instead of bottom sheet).
  static Future<void> showAnchored(
    BuildContext context, {
    required int activeConvId,
    required ValueChanged<ConversationItem> onSelectConversation,
    VoidCallback? onToggleSearch,
  }) {
    final bool isDark = BfPalette.isDark(context);
    final double topOffset = MediaQuery.paddingOf(context).top + 56;
    return showGeneralDialog<void>(
      context: context,
      barrierDismissible: true,
      barrierLabel: '关闭视角弹窗',
      barrierColor: Colors.black.withValues(alpha: 0.14),
      transitionDuration: const Duration(milliseconds: 140),
      pageBuilder: (BuildContext dialogCtx, _, __) => Stack(
        children: <Widget>[
          Positioned(
            top: topOffset,
            right: 14,
            child: ConstrainedBox(
              constraints: const BoxConstraints(maxWidth: 300, maxHeight: 420),
              child: DecoratedBox(
                key: const Key('chat_perspective_anchored_card'),
                decoration: BoxDecoration(
                  borderRadius: BorderRadius.circular(18),
                  boxShadow: <BoxShadow>[
                    BoxShadow(
                      color: Colors.black.withValues(alpha: isDark ? 0.55 : 0.16),
                      blurRadius: 24,
                      offset: const Offset(0, 12),
                    ),
                  ],
                ),
                child: Material(
                  color: BfPalette.card(isDark),
                  shape: RoundedRectangleBorder(
                    borderRadius: BorderRadius.circular(18),
                    side: BorderSide(color: BfPalette.border(isDark)),
                  ),
                  clipBehavior: Clip.antiAlias,
                  child: ChatPerspectivePopover(
                    activeConvId: activeConvId,
                    onSelectConversation: onSelectConversation,
                    onToggleSearch: onToggleSearch,
                  ),
                ),
              ),
            ),
          ),
        ],
      ),
    );
  }

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final WorkspaceState ws = ref.watch(workspaceProvider);
    final int currentConvId = (ws.selectedConvId != null &&
            ws.selectedConvId! > 0 &&
            ws.conversationById(ws.selectedConvId!) != null &&
            resolveAnchorBotForConv(ws, ws.selectedConvId!)?.id ==
                resolveAnchorBotForConv(ws, activeConvId)?.id)
        ? ws.selectedConvId!
        : activeConvId;
    final BotItem? anchorBot = resolveAnchorBotForConv(ws, currentConvId);
    final List<ConversationItem> convs = listBotOwnedConvs(
      ws, ws.selectedProjectId, anchorBot?.id,
    );
    final List<BotItem> peerBots = anchorBot != null
        ? listPeerBotsForDm(ws, ws.selectedProjectId, anchorBot.id)
        : const <BotItem>[];

    Future<void> startPeerDm(BotItem peer) async {
      if (anchorBot == null) return;
      final ConversationItem? created = await openOrCreatePeerBotDm(
        ref.read(workspaceProvider.notifier),
        projId: ws.selectedProjectId > 0 ? ws.selectedProjectId : anchorBot.projId,
        anchorBot: anchorBot,
        peerBot: peer,
      );
      if (created == null) return;
      ref.read(workspaceProvider.notifier).setPerspective(ChatPerspective.session);
      onSelectConversation(created);
    }

    return Padding(
      key: const Key('chat_perspective_popover'),
      padding: const EdgeInsets.all(14),
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            children: <Widget>[
              Text(
                '切换观察视角',
                style: TextStyle(fontSize: 13, fontWeight: FontWeight.w700, color: primaryFg),
              ),
              const Spacer(),
              if (onToggleSearch != null)
                GestureDetector(
                  key: const Key('popover_search_toggle_btn'),
                  onTap: () {
                    Navigator.of(context).pop();
                    onToggleSearch!();
                  },
                  child: Padding(
                    padding: const EdgeInsets.all(4),
                    child: Row(
                      mainAxisSize: MainAxisSize.min,
                      children: <Widget>[
                        BfLinearIcon(BfIconKind.search, size: 13.5, color: secondaryFg),
                        const SizedBox(width: 4),
                        Text('搜消息', style: TextStyle(fontSize: 11.5, color: secondaryFg)),
                      ],
                    ),
                  ),
                ),
            ],
          ),
          const SizedBox(height: 8),
          BfPillSegmentedControl<ChatPerspective>(
            key: const Key('perspective_segmented_btn'),
            invertedActive: true,
            selected: ws.perspective,
            segments: const <BfPillSegment<ChatPerspective>>[
              BfPillSegment<ChatPerspective>(value: ChatPerspective.dialog, label: '会话'),
              BfPillSegment<ChatPerspective>(value: ChatPerspective.bot, label: 'Bot'),
              BfPillSegment<ChatPerspective>(value: ChatPerspective.session, label: 'Session'),
            ],
            onChanged: (ChatPerspective next) {
              ref.read(workspaceProvider.notifier).setPerspective(next);
              final ConversationItem? switched =
                  resolveConversationForPerspectiveSwitch(
                next: next,
                ws: ws,
                activeConvId: currentConvId,
                anchorBot: anchorBot,
                ownedConvs: convs,
                presenceActiveConvId: anchorBot != null
                    ? ref
                        .read(presenceProvider)
                        .forBot(anchorBot.id)
                        ?.activeConvId
                    : null,
                chatState: ref.read(chatProvider),
              );
              final int targetConvId = switched?.id ?? currentConvId;
              if (switched != null && switched.id != currentConvId) {
                onSelectConversation(switched);
              }
              final ChatVisibilityGate gate =
                  ref.read(chatVisibilityGateProvider);
              if (!gate.isChatForegroundVisible ||
                  gate.visibleConvId != targetConvId ||
                  gate.perspective != next) {
                syncForegroundPerspectiveVisibilityAndResume(
                  ref,
                  activeConvId: targetConvId,
                  perspectiveOverride: next,
                );
              }
            },
          ),
          Divider(color: BfPalette.border(isDark), height: 20),
          Wrap(
            spacing: 6, runSpacing: 4, alignment: WrapAlignment.spaceBetween, crossAxisAlignment: WrapCrossAlignment.center,
            children: <Widget>[
              Text('归属会话（${convs.length}）', style: Theme.of(context).textTheme.titleSmall?.copyWith(fontWeight: FontWeight.w700)),
              Builder(builder: (_) {
                final ButtonStyle compactBtn = TextButton.styleFrom(
                  visualDensity: VisualDensity.compact, padding: const EdgeInsets.symmetric(horizontal: 6),
                  minimumSize: Size.zero, tapTargetSize: MaterialTapTargetSize.shrinkWrap,
                );
                return Row(mainAxisSize: MainAxisSize.min, children: <Widget>[
                  if (peerBots.isNotEmpty)
                    TextButton(
                      key: const Key('popover_new_dm_btn'), style: compactBtn,
                      onPressed: () async {
                        final BotItem? picked = await showBfAdaptiveModal<BotItem>(
                          context: context, maxWidth: 320, maxHeightFactor: 0.55,
                          builder: (BuildContext pickerCtx) => Padding(
                            key: const Key('popover_peer_dm_picker'), padding: const EdgeInsets.all(14),
                            child: Column(mainAxisSize: MainAxisSize.min, children: <Widget>[
                              Text('发起 Bot 单聊', style: TextStyle(fontSize: 14, fontWeight: FontWeight.w700, color: primaryFg)),
                              const SizedBox(height: 8),
                              for (final BotItem peer in peerBots)
                                Material(
                                  type: MaterialType.transparency,
                                  child: ListTile(
                                    key: Key('popover_peer_dm_${peer.id}'), dense: true,
                                    leading: PlushAvatar(accentColor: Color(peer.accentColorValue), label: peer.name, avatarJson: peer.avatarJson, bot: peer, size: 28),
                                    title: Text(peer.name, maxLines: 1, overflow: TextOverflow.ellipsis),
                                    onTap: () => Navigator.of(pickerCtx).pop(peer),
                                  ),
                                ),
                            ]),
                          ),
                        );
                        if (picked != null) {
                          if (context.mounted) Navigator.of(context).pop();
                          await startPeerDm(picked);
                        }
                      },
                      child: const Text('+ 发起单聊'),
                    ),
                  TextButton.icon(
                    key: const Key('popover_new_group_btn'), style: compactBtn,
                    onPressed: () async {
                      Navigator.of(context).pop();
                      final ConversationItem? created = await CreateGroupConvSheet.show(context);
                      if (created != null) {
                        ref.read(workspaceProvider.notifier).setPerspective(ChatPerspective.session);
                        onSelectConversation(created);
                      }
                    },
                    icon: const Icon(Icons.group_add_outlined, size: 15),
                    label: const Text('新建群聊'),
                  ),
                ]);
              }),
            ],
          ),
          const SizedBox(height: 4),
          Flexible(
            child: ListView.builder(
              shrinkWrap: true,
              itemCount: convs.length,
              itemBuilder: (BuildContext context, int idx) {
                final ConversationItem conv = convs[idx];
                final List<BotItem> members = conv.memberBotIds.map(ws.botById).whereType<BotItem>().toList();
                final BotItem? displayBot = isBotToBotConv(conv) && anchorBot != null
                    ? members.cast<BotItem?>().firstWhere((BotItem? b) => b != null && b.id != anchorBot.id,
                        orElse: () => members.isNotEmpty ? members.first : null)
                    : (members.isNotEmpty ? members.first : null);
                final String title = formatConvDisplayName(conv, ws, anchorBot);
                return ListTile(
                  key: Key('popover_conv_${conv.id}'),
                  dense: true,
                  selected: conv.id == currentConvId,
                  leading: conv.isGroup
                      ? GroupAvatar(members: members, size: 34)
                      : (displayBot != null
                          ? PlushAvatar(
                              accentColor: Color(displayBot.accentColorValue),
                              label: displayBot.name,
                              avatarJson: displayBot.avatarJson,
                              bot: displayBot,
                              size: 32,
                            )
                          : const Icon(Icons.chat_outlined)),
                  title: Text(conv.dissolved ? '$title（已解散）' : title, maxLines: 1, overflow: TextOverflow.ellipsis),
                  subtitle: Text(
                    conv.lastSnippet.isEmpty ? formatConvKindSubtitle(conv, members) : conv.lastSnippet,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                  ),
                  onTap: () {
                    Navigator.of(context).pop();
                    if (isBotToBotConv(conv) || conv.isGroup) {
                      ref.read(workspaceProvider.notifier).setPerspective(ChatPerspective.session);
                    }
                    onSelectConversation(conv);
                  },
                );
              },
            ),
          ),
        ],
      ),
    );
  }
}

/// Long-press message action sheet for Phone & Tablet chat rows:
/// Copy full text, free-select text, quote reply, and retry assistant turn.
Future<void> showChatMessageActionSheet(
  BuildContext context,
  WidgetRef ref,
  ChatMessage msg, {
  VoidCallback? onRetry,
  VoidCallback? onContinue,
}) async {
  await showModalBottomSheet<void>(
    context: context,
    useSafeArea: true,
    builder: (BuildContext sheetContext) => SafeArea(
      child: Column(
        key: const Key('message_action_sheet'),
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          ListTile(
            key: const Key('msg_action_copy'),
            leading: const Icon(Icons.copy_all_outlined),
            title: const Text('复制全文'),
            onTap: () async {
              Navigator.of(sheetContext).pop();
              await Clipboard.setData(ClipboardData(text: msg.content));
              if (context.mounted) {
                showBfTopToast(context, '已复制到剪贴板', kind: BfToastKind.success);
              }
            },
          ),
          ListTile(
            key: const Key('msg_action_select_text'),
            leading: const Icon(Icons.text_fields_outlined),
            title: const Text('自由选字'),
            onTap: () {
              Navigator.of(sheetContext).pop();
              showFreeSelectTextSheet(context, msg);
            },
          ),
          ListTile(
            key: const Key('msg_action_reply'),
            leading: const Icon(Icons.reply_outlined),
            title: const Text('引用回复'),
            onTap: () {
              Navigator.of(sheetContext).pop();
              ref.read(chatProvider.notifier).setReplyTarget(msg.convId, msg);
              if (context.mounted) {
                showBfTopToast(context, '已引用到输入框', kind: BfToastKind.success);
              }
            },
          ),
          if (!msg.isUser && onContinue != null)
            ListTile(
              key: const Key('msg_action_continue'),
              leading: const Icon(Icons.play_arrow_outlined),
              title: const Text('点击继续'),
              onTap: () {
                Navigator.of(sheetContext).pop();
                onContinue();
              },
            ),
          if (!msg.isUser && onRetry != null)
            ListTile(
              key: const Key('msg_action_retry'),
              leading: const Icon(Icons.refresh_outlined),
              title: const Text('重试本轮回复'),
              onTap: () {
                Navigator.of(sheetContext).pop();
                onRetry();
              },
            ),
        ],
      ),
    ),
  );
}

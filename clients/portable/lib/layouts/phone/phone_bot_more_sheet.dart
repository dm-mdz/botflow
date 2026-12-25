// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/bf_top_toast.dart';
import '../../shared/widgets/desktop_modal_frame.dart';
import '../../shared/widgets/group_chat_widgets.dart';
import '../../shared/widgets/plush_editor_sheet.dart';
import 'phone_bots_worker_widgets.dart';
import 'phone_popover_primitives.dart';
import 'phone_sheets.dart';

const double _kPopoverWidth = 216.0;

/// Desktop-identical anchored floating popover menu for Bot `...` actions
/// (1:1 parity with `ContextMenu.svelte` + `sidebar-menu-builder.ts`):
/// - Compact top header strip (`bot.name` + subtle `Muse空间 >` pill)
/// - Group 1: `置顶`/`取消置顶` (`pin`), `移至` (`layers`, non-Director),
///            `标为已读` (`check`), `新建群聊` (`users`)
/// - Group 2: `修改 Bot` (`pencil`), `更换 Session` (`refresh`),
///            `分叉 Bot` (`copy`), `派生临时分身` (`bot`, non-ephemeral),
///            `暂停…`/`恢复` (`pause`/`sparkles`),
///            `设为二级管理`/`取消二级管理` (`shield`, non-Director & non-ephemeral),
///            `复制对话ID` (`copy`)
/// - Group 3 (non-Director only): `归档收缩` (`archive`, ephemeral) or
///            `从侧栏隐藏` (`eyeOff`, normal) + `删除` (`trash`, danger red).
Future<void> showBotCrudActionSheet(
  BuildContext context,
  WidgetRef ref, {
  required BotItem bot,
  required ValueChanged<BotItem> onOpenBotSpace,
  ValueChanged<BotItem>? onSpawnedWorker,
  ValueChanged<ConversationItem>? onOpenGroupChat,
  Rect? anchorRect,
}) {
  final bool isDark = BfPalette.isDark(context);
  final WorkspaceState ws = ref.read(workspaceProvider);
  ProjectItem? ownerProj;
  for (final ProjectItem p in ws.projects) {
    if (p.id == bot.projId) {
      ownerProj = p;
      break;
    }
  }
  final bool isDirector =
      bot.isManager || (ownerProj != null && bot.isProjectDirector(ownerProj));
  final List<BotGroupItem> projGroups = ws.groups
      .where((BotGroupItem g) => g.projId == bot.projId)
      .toList();
  final bool isPermanentTier3 = !isDirector && !bot.isForeman && !bot.ephemeral;
  final List<BotItem> projForemen = isPermanentTier3
      ? (ws.bots
            .where(
              (BotItem b) =>
                  b.projId == bot.projId &&
                  !b.hidden &&
                  !b.ephemeral &&
                  !(b.isManager ||
                      (ownerProj != null && b.isProjectDirector(ownerProj))) &&
                  b.isForeman,
            )
            .toList()
          ..sort((BotItem a, BotItem b) {
            final int orderCmp = a.sortOrder.compareTo(b.sortOrder);
            return orderCmp != 0 ? orderCmp : a.id.compareTo(b.id);
          }))
      : const <BotItem>[];

  return showGeneralDialog<void>(
    context: context,
    barrierDismissible: true,
    barrierLabel: '关闭菜单',
    barrierColor: Colors.black.withValues(alpha: isDark ? 0.16 : 0.04),
    transitionDuration: const Duration(milliseconds: 140),
    pageBuilder: (
      BuildContext dialogCtx,
      Animation<double> anim,
      Animation<double> secondaryAnim,
    ) {
      final MediaQueryData mq = MediaQuery.of(dialogCtx);
      final double estHeight = isDirector ? 380.0 : 470.0;
      final bool openUpward = anchorRect != null &&
          (anchorRect.bottom + kPhonePopoverAnchorGap + estHeight) >
              (mq.size.height - mq.padding.bottom - kPhonePopoverEdgePad) &&
          (anchorRect.top - mq.padding.top) >
              (mq.size.height - mq.padding.bottom - anchorRect.bottom);
      final Alignment scaleOrigin =
          openUpward ? Alignment.bottomRight : Alignment.topRight;

      return CustomSingleChildLayout(
        delegate: AnchoredPopoverLayoutDelegate(
          anchorRect: anchorRect,
          viewPadding: mq.padding,
          menuWidth: _kPopoverWidth,
        ),
        child: FadeTransition(
          opacity: CurvedAnimation(parent: anim, curve: Curves.easeOutCubic),
          child: ScaleTransition(
            scale: Tween<double>(begin: 0.94, end: 1.0).animate(
              CurvedAnimation(parent: anim, curve: Curves.easeOutCubic),
            ),
            alignment: scaleOrigin,
            child: _BotMorePopoverCard(
              hostContext: context,
              dialogContext: dialogCtx,
              ref: ref,
              bot: bot,
              isDark: isDark,
              isDirector: isDirector,
              projGroups: projGroups,
              projForemen: projForemen,
              onOpenBotSpace: onOpenBotSpace,
              onSpawnedWorker: onSpawnedWorker,
              onOpenGroupChat: onOpenGroupChat,
            ),
          ),
        ),
      );
    },
  );
}

class _BotMorePopoverCard extends StatefulWidget {
  const _BotMorePopoverCard({
    required this.hostContext,
    required this.dialogContext,
    required this.ref,
    required this.bot,
    required this.isDark,
    required this.isDirector,
    required this.projGroups,
    required this.projForemen,
    required this.onOpenBotSpace,
    this.onSpawnedWorker,
    this.onOpenGroupChat,
  });

  final BuildContext hostContext;
  final BuildContext dialogContext;
  final WidgetRef ref;
  final BotItem bot;
  final bool isDark;
  final bool isDirector;
  final List<BotGroupItem> projGroups;
  final List<BotItem> projForemen;
  final ValueChanged<BotItem> onOpenBotSpace;
  final ValueChanged<BotItem>? onSpawnedWorker;
  final ValueChanged<ConversationItem>? onOpenGroupChat;

  @override
  State<_BotMorePopoverCard> createState() => _BotMorePopoverCardState();
}

class _BotMorePopoverCardState extends State<_BotMorePopoverCard> {
  bool _showingMoveGroups = false;

  void _close() => Navigator.of(widget.dialogContext).pop();

  void _showToast(String msg) {
    if (!widget.hostContext.mounted) {
      return;
    }
    showBfTopToast(
      widget.hostContext,
      msg,
      kind: msg.contains('失败') ? BfToastKind.error : BfToastKind.success,
    );
  }

  Future<void> _handleForkBot() async {
    _close();
    final BotItem bot = widget.bot;
    final BotItem? created =
        await widget.ref.read(workspaceProvider.notifier).createBot(
              projId: bot.projId,
              groupId: bot.groupId,
              name: '${bot.name}（分叉）',
              roleTitle: bot.roleTitle,
              vendorId: bot.vendorId,
              modelId: bot.modelId,
              permMode: bot.permMode,
              execDeviceId: bot.execDeviceId,
              accentColorValue: bot.accentColorValue,
              avatarJson: bot.avatarJson,
              reasoningTier: bot.reasoningTier,
              serviceTier: bot.serviceTier,
              roleId: 0,
              forkFromBotId: bot.id,
            );
    _showToast(created != null ? '已分叉 Bot「${created.name}」' : '分叉 Bot 失败');
  }

  Future<void> _handleToggleForeman() async {
    _close();
    final BotItem bot = widget.bot;
    final String nextRole =
        bot.isForeman ? BotItem.orgRoleWorker : BotItem.orgRoleForeman;
    final bool ok = await widget.ref
        .read(workspaceProvider.notifier)
        .setBotOrgRole(bot.id, nextRole);
    _showToast(
      ok
          ? (nextRole == BotItem.orgRoleForeman
              ? '已将 ${bot.name} 设为二级管理'
              : '已取消 ${bot.name} 的二级管理身份')
          : '更新二级管理状态失败',
    );
  }

  Future<void> _handleCopyConvId() async {
    _close();
    final int cid =
        widget.ref.read(workspaceProvider).resolveDirectConvId(widget.bot);
    await Clipboard.setData(ClipboardData(text: '$cid'));
    _showToast('已复制对话 ID：$cid');
  }

  Future<void> _handleRetireWorker() async {
    _close();
    final WorkerOpResult<BotItem> res = await widget.ref
        .read(workspaceProvider.notifier)
        .retireWorker(botId: widget.bot.id);
    _showToast(
      res.ok
          ? '已归档收缩 ${widget.bot.name}'
          : (res.message.isNotEmpty ? res.message : '归档收缩失败'),
    );
  }

  Future<void> _handleDeleteBot() async {
    _close();
    final BotItem bot = widget.bot;
    final bool? ok = await showBfDesktopDialog<bool>(
      context: widget.hostContext,
      builder: (BuildContext dlgCtx) => BfDesktopModalFrame(
        key: Key('bot_delete_confirm_dialog_${bot.id}'),
        title: '删除 Bot「${bot.name}」？',
        maxWidth: 420,
        actions: <Widget>[
          BfModalButton.secondary(
            label: '取消',
            onPressed: () => Navigator.of(dlgCtx).pop(false),
          ),
          BfModalButton.danger(
            label: '确认删除',
            onPressed: () => Navigator.of(dlgCtx).pop(true),
          ),
        ],
        child: const Text('删除后该 Bot 将从当前项目移除，历史聊天记录会保留。'),
      ),
    );
    if (ok == true) {
      await widget.ref.read(workspaceProvider.notifier).deleteBot(bot.id);
    }
  }

  Widget _buildMainMenu() {
    final BotItem bot = widget.bot;
    final bool isDark = widget.isDark;
    final bool isDirector = widget.isDirector;
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);

    return Column(
      mainAxisSize: MainAxisSize.min,
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        // Compact header strip matching Desktop `.bf-menu-header` + subtle `Muse空间 >` pill
        Padding(
          padding: const EdgeInsets.fromLTRB(9, 4, 5, 5),
          child: Row(
            children: <Widget>[
              Expanded(
                child: Text(
                  bot.name,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 11.5,
                    fontWeight: FontWeight.w600,
                    color: mutedFg,
                  ),
                ),
              ),
              const SizedBox(width: 6),
              InkWell(
                key: Key('bot_crud_detail_${bot.id}'),
                borderRadius: BorderRadius.circular(6),
                onTap: () {
                  _close();
                  widget.onOpenBotSpace(bot);
                },
                child: Padding(
                  padding:
                      const EdgeInsets.symmetric(horizontal: 5, vertical: 2),
                  child: Row(
                    mainAxisSize: MainAxisSize.min,
                    children: <Widget>[
                      Text(
                        'Muse空间',
                        style: TextStyle(
                          fontSize: 11,
                          fontWeight: FontWeight.w500,
                          color: secondaryFg,
                        ),
                      ),
                      const SizedBox(width: 1),
                      BfLinearIcon(
                        BfIconKind.chevronRight,
                        size: 11,
                        color: mutedFg,
                      ),
                    ],
                  ),
                ),
              ),
            ],
          ),
        ),
        PopoverGroupDivider(isDark: isDark),
        // Group 1: 置顶, 移至, 标为已读, 新建群聊
        PopoverMenuItemRow(
          key: Key('bot_crud_pin_${bot.id}'),
          icon: BfIconKind.pin,
          label: bot.pinned ? '取消置顶' : '置顶',
          isDark: isDark,
          onTap: () {
            _close();
            widget.ref.read(workspaceProvider.notifier).updateBot(
                  botId: bot.id,
                  pinned: !bot.pinned,
                );
          },
        ),
        if (!isDirector)
          PopoverMenuItemRow(
            key: Key('bot_crud_move_group_${bot.id}'),
            icon: BfIconKind.layers,
            label: '移至',
            isDark: isDark,
            trailing: BfLinearIcon(
              BfIconKind.chevronRight,
              size: 12,
              color: mutedFg,
            ),
            onTap: () => setState(() => _showingMoveGroups = true),
          ),
        PopoverMenuItemRow(
          key: Key('bot_crud_mark_read_${bot.id}'),
          icon: BfIconKind.check,
          label: '标为已读',
          isDark: isDark,
          onTap: () {
            _close();
            _showToast('已将 ${bot.name} 标为已读');
          },
        ),
        PopoverMenuItemRow(
          key: Key('bot_crud_new_group_${bot.id}'),
          icon: BfIconKind.users,
          label: '新建群聊',
          isDark: isDark,
          onTap: () async {
            _close();
            final ConversationItem? created =
                await CreateGroupConvSheet.show(widget.hostContext);
            if (created != null) {
              widget.onOpenGroupChat?.call(created);
            }
          },
        ),
        PopoverGroupDivider(isDark: isDark),
        // Group 2: 修改 Bot, 更换 Session, 分叉 Bot, 派生临时分身, 暂停…/恢复, 二级管理, 复制对话ID
        PopoverMenuItemRow(
          key: Key('bot_crud_edit_${bot.id}'),
          icon: BfIconKind.pencil,
          label: '修改 Bot',
          isDark: isDark,
          onTap: () {
            _close();
            PlushEditorSheet.show(widget.hostContext, existingBot: bot);
          },
        ),
        if (!bot.isRetiredWorker)
          PopoverMenuItemRow(
            key: Key('bot_crud_switch_session_${bot.id}'),
            icon: BfIconKind.refresh,
            label: '更换 Session',
            isDark: isDark,
            onTap: () {
              _close();
              showSessionSwitchSheet(widget.hostContext, widget.ref, bot: bot);
            },
          ),
        PopoverMenuItemRow(
          key: Key('bot_crud_fork_${bot.id}'),
          icon: BfIconKind.copy,
          label: '分叉 Bot',
          isDark: isDark,
          onTap: _handleForkBot,
        ),
        if (!bot.ephemeral)
          PopoverMenuItemRow(
            key: Key('bot_crud_spawn_worker_${bot.id}'),
            icon: BfIconKind.bot,
            label: '派生临时分身',
            isDark: isDark,
            onTap: () {
              _close();
              PlushEditorSheet.show(
                widget.hostContext,
                initialTemporaryWorker: true,
                initialParentBot: bot,
                onSpawned: widget.onSpawnedWorker,
              );
            },
          ),
        PopoverMenuItemRow(
          key: Key('bot_crud_pause_${bot.id}'),
          icon: bot.paused ? BfIconKind.sparkles : BfIconKind.pause,
          label: bot.paused ? '恢复' : '暂停…',
          isDark: isDark,
          onTap: () async {
            _close();
            await widget.ref.read(workspaceProvider.notifier).setBotPaused(
                  botId: bot.id,
                  paused: !bot.paused,
                );
          },
        ),
        if (!bot.ephemeral && !isDirector)
          PopoverMenuItemRow(
            key: Key('bot_crud_toggle_foreman_${bot.id}'),
            icon: BfIconKind.shield,
            iconColor: bot.isForeman ? BfPalette.emeraldBright : null,
            label: bot.isForeman ? '取消二级管理' : '设为二级管理',
            isDark: isDark,
            trailing: bot.isForeman
                ? const BfLinearIcon(
                    BfIconKind.check,
                    size: 13.5,
                    color: BfPalette.emeraldBright,
                  )
                : null,
            onTap: _handleToggleForeman,
          ),
        PopoverMenuItemRow(
          key: const Key('bot_vault_fill_term_toggle'),
          icon: BfIconKind.shield,
          iconColor: bot.vaultFillTerm ? BfPalette.emeraldBright : null,
          label: '终端代填',
          isDark: isDark,
          trailing: bot.vaultFillTerm
              ? const BfLinearIcon(
                  BfIconKind.check,
                  size: 13.5,
                  color: BfPalette.emeraldBright,
                )
              : null,
          onTap: () async {
            _close();
            final bool next = !bot.vaultFillTerm;
            final bool ok = await widget.ref
                .read(workspaceProvider.notifier)
                .updateBot(botId: bot.id, vaultFillTerm: next);
            _showToast(
              ok ? (next ? '已开启终端无明文代填' : '已关闭终端无明文代填') : '更新终端代填权限失败',
            );
          },
        ),
        PopoverMenuItemRow(
          key: const Key('bot_vault_fill_browser_toggle'),
          icon: BfIconKind.lock,
          iconColor: bot.vaultFillBrowser ? BfPalette.emeraldBright : null,
          label: '浏览器代填',
          isDark: isDark,
          trailing: bot.vaultFillBrowser
              ? const BfLinearIcon(
                  BfIconKind.check,
                  size: 13.5,
                  color: BfPalette.emeraldBright,
                )
              : null,
          onTap: () async {
            _close();
            final bool next = !bot.vaultFillBrowser;
            final bool ok = await widget.ref
                .read(workspaceProvider.notifier)
                .updateBot(botId: bot.id, vaultFillBrowser: next);
            _showToast(
              ok
                  ? (next ? '已开启浏览器无明文代填' : '已关闭浏览器无明文代填')
                  : '更新浏览器代填权限失败',
            );
          },
        ),
        PopoverMenuItemRow(
          key: Key('bot_crud_copy_conv_id_${bot.id}'),
          icon: BfIconKind.copy,
          label: '复制对话ID',
          isDark: isDark,
          onTap: _handleCopyConvId,
        ),
        // Group 3 (non-Director only — Tier-1 Director has zero tail items matching Desktop)
        if (!isDirector) ...<Widget>[
          PopoverGroupDivider(isDark: isDark),
          if (bot.ephemeral)
            PopoverMenuItemRow(
              key: Key('bot_crud_retire_worker_${bot.id}'),
              icon: BfIconKind.archive,
              label: '归档收缩',
              isDark: isDark,
              onTap: _handleRetireWorker,
            )
          else
            PopoverMenuItemRow(
              key: Key('bot_crud_hide_${bot.id}'),
              icon: BfIconKind.eyeOff,
              label: '从侧栏隐藏',
              isDark: isDark,
              onTap: () async {
                _close();
                await widget.ref.read(workspaceProvider.notifier).updateBot(
                      botId: bot.id,
                      hidden: true,
                    );
              },
            ),
          PopoverMenuItemRow(
            key: Key('bot_crud_delete_${bot.id}'),
            icon: BfIconKind.trash,
            label: '删除',
            danger: true,
            isDark: isDark,
            onTap: _handleDeleteBot,
          ),
        ],
      ],
    );
  }

  Widget _buildMoveGroupMenu() {
    final BotItem bot = widget.bot;
    final bool isDark = widget.isDark;
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final List<BotItem> projForemen = widget.projForemen;
    final BotItem? currentParentForeman = projForemen.isEmpty
        ? null
        : ProjectBotHierarchy.resolveParentForeman(bot, projForemen);

    return Column(
      key: Key('bot_move_group_sheet_${bot.id}'),
      mainAxisSize: MainAxisSize.min,
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        InkWell(
          key: Key('bot_move_group_back_${bot.id}'),
          borderRadius: BorderRadius.circular(8),
          onTap: () => setState(() => _showingMoveGroups = false),
          child: Padding(
            padding: const EdgeInsets.fromLTRB(6, 5, 8, 5),
            child: Row(
              children: <Widget>[
                BfLinearIcon(
                  BfIconKind.chevronLeft,
                  size: 13,
                  color: mutedFg,
                ),
                const SizedBox(width: 4),
                Expanded(
                  child: Text(
                    '移至',
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: TextStyle(
                      fontSize: 12,
                      fontWeight: FontWeight.w600,
                      color: primaryFg,
                    ),
                  ),
                ),
              ],
            ),
          ),
        ),
        PopoverGroupDivider(isDark: isDark),
        if (projForemen.isNotEmpty) ...<Widget>[
          for (final BotItem f in projForemen)
            PopoverMenuItemRow(
              key: Key('move_to_foreman_${f.id}'),
              icon: BfIconKind.shield,
              label: '归属：${f.name}',
              isDark: isDark,
              trailing: currentParentForeman?.id == f.id
                  ? const BfLinearIcon(
                      BfIconKind.check,
                      size: 13.5,
                      color: BfPalette.emeraldBright,
                    )
                  : null,
              onTap: () {
                final String uid = f.botUid.trim();
                _close();
                if (uid.isEmpty) {
                  return;
                }
                widget.ref.read(workspaceProvider.notifier).updateBot(
                      botId: bot.id,
                      parentBotUid: uid,
                    );
              },
            ),
          PopoverMenuItemRow(
            key: const Key('move_to_project_direct'),
            icon: BfIconKind.bot,
            label: '项目直属',
            isDark: isDark,
            trailing: currentParentForeman == null
                ? const BfLinearIcon(
                    BfIconKind.check,
                    size: 13.5,
                    color: BfPalette.emeraldBright,
                  )
                : null,
            onTap: () {
              _close();
              widget.ref.read(workspaceProvider.notifier).updateBot(
                    botId: bot.id,
                    parentBotUid: '',
                    groupId: bot.groupId > 0 ? 0 : null,
                  );
            },
          ),
          PopoverGroupDivider(isDark: isDark),
        ],
        PopoverMenuItemRow(
          key: const Key('move_to_group_0'),
          icon: BfIconKind.layers,
          label: '默认',
          isDark: isDark,
          trailing: bot.groupId == 0
              ? const BfLinearIcon(
                  BfIconKind.check,
                  size: 13.5,
                  color: BfPalette.emeraldBright,
                )
              : null,
          onTap: () {
            _close();
            widget.ref.read(workspaceProvider.notifier).updateBot(
                  botId: bot.id,
                  groupId: 0,
                );
          },
        ),
        for (final BotGroupItem g in widget.projGroups)
          PopoverMenuItemRow(
            key: Key('move_to_group_${g.id}'),
            icon: BfIconKind.layers,
            label: g.name,
            isDark: isDark,
            trailing: g.id == bot.groupId
                ? const BfLinearIcon(
                    BfIconKind.check,
                    size: 13.5,
                    color: BfPalette.emeraldBright,
                  )
                : null,
            onTap: () {
              _close();
              widget.ref.read(workspaceProvider.notifier).updateBot(
                    botId: bot.id,
                    groupId: g.id,
                  );
            },
          ),
        PopoverGroupDivider(isDark: isDark),
        PopoverMenuItemRow(
          key: Key('bot_crud_move_new_group_${bot.id}'),
          icon: BfIconKind.plus,
          label: '新建分组…',
          isDark: isDark,
          onTap: () async {
            _close();
            final BotGroupItem? created =
                await showBotGroupDialog(widget.hostContext, widget.ref);
            if (created != null) {
              await widget.ref.read(workspaceProvider.notifier).updateBot(
                    botId: bot.id,
                    groupId: created.id,
                  );
            }
          },
        ),
      ],
    );
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = widget.isDark;
    return Container(
      key: Key('bot_crud_sheet_${widget.bot.id}'),
      decoration: BoxDecoration(
        color: BfPalette.card(isDark),
        borderRadius: BorderRadius.circular(12),
        border: Border.all(
          color: BfPalette.border(isDark),
          width: 0.75,
        ),
        boxShadow: <BoxShadow>[
          BoxShadow(
            color: Colors.black.withValues(alpha: isDark ? 0.44 : 0.12),
            blurRadius: 20,
            offset: const Offset(0, 8),
          ),
          BoxShadow(
            color: Colors.black.withValues(alpha: isDark ? 0.22 : 0.05),
            blurRadius: 4,
            offset: const Offset(0, 1),
          ),
        ],
      ),
      clipBehavior: Clip.antiAlias,
      child: Material(
        type: MaterialType.transparency,
        child: SingleChildScrollView(
          padding: const EdgeInsets.all(5),
          child: _showingMoveGroups ? _buildMoveGroupMenu() : _buildMainMenu(),
        ),
      ),
    );
  }
}

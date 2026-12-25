// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/account_state.dart';
import '../../shared/state/app_providers.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/command_board_cards.dart';
import '../../shared/widgets/group_chat_widgets.dart';
import '../../shared/widgets/plush_editor_sheet.dart';
import 'phone_metrics.dart';
import 'phone_sheets.dart';

export 'phone_bottom_dock.dart';
export 'phone_drawer.dart';
export 'phone_sheets.dart';

/// Active floating popover kind anchored to [PhoneTopBar].
enum PhoneTopPopoverKind { none, project, quickAdd }

/// 52pt floating fused topbar (v2.1 shell + pure solid opaque surface, 0 BackdropFilter):
/// - Tabs 0/2/3/4: Left fused `[抽屉 | ● project ▾]` pill capsule (`h=36, r=999`) +
///   Right dual circular buttons (`bell` with red dot + quick-add `+`).
/// - Tab 1 (Approvals): Left drawer circle (or cancel), centered title `审批 (N)`,
///   Right batch multi-select / green batch-approve button.
class PhoneTopBar extends ConsumerWidget {
  const PhoneTopBar({
    super.key,
    required this.tabIndex,
    required this.projectTitle,
    required this.todoCount,
    required this.selectedTodoCount,
    this.approvalMultiSelect = false,
    required this.onOpenDrawer,
    required this.onToggleProjectPopover,
    required this.onTapBell,
    required this.onToggleQuickAddPopover,
    required this.onBatchApprove,
    this.onToggleApprovalMultiSelect,
    this.onCancelApprovalMultiSelect,
    this.onTapPrimaryStatus,
  });

  final int tabIndex;
  final String projectTitle;
  final int todoCount;
  final int selectedTodoCount;
  final bool approvalMultiSelect;
  final VoidCallback onOpenDrawer;
  final VoidCallback onToggleProjectPopover;
  final VoidCallback onTapBell;
  final VoidCallback onToggleQuickAddPopover;
  final VoidCallback onBatchApprove;
  final VoidCallback? onToggleApprovalMultiSelect;
  final VoidCallback? onCancelApprovalMultiSelect;
  final VoidCallback? onTapPrimaryStatus;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final AccountState acct = ref.watch(accountProvider);
    final bool isCompactOuter =
        isCompactOuterPhone(MediaQuery.sizeOf(context));
    final bool isApprovalTab = tabIndex == 1;

    return SafeArea(
      bottom: false,
      child: Container(
        key: const Key('phone_fused_topbar'),
        height: isCompactOuter ? 46 : 52,
        padding: const EdgeInsets.symmetric(horizontal: 14),
        child: isApprovalTab
              ? Stack(
                  alignment: Alignment.center,
                  children: <Widget>[
                    Align(
                      alignment: Alignment.centerLeft,
                      child: approvalMultiSelect
                          ? BfGlassPillButton(
                              key: const Key('approval_cancel_multi_btn'),
                              darkMode: isDark,
                              onTap: onCancelApprovalMultiSelect ?? () {},
                              child: Text(
                                '取消',
                                style: TextStyle(
                                  fontSize: 13,
                                  fontWeight: FontWeight.w600,
                                  color: primaryFg,
                                ),
                              ),
                            )
                          : BfGlassCircleButton(
                              key: const Key('topbar_drawer_btn'),
                              size: isCompactOuter ? 34 : 36,
                              darkMode: isDark,
                              tooltip: '菜单与设置',
                              onTap: onOpenDrawer,
                              child: BfLinearIcon(
                                BfIconKind.menu,
                                size: 16.5,
                                color: primaryFg,
                              ),
                            ),
                    ),
                    Align(
                      alignment: Alignment.center,
                      child: Text(
                        approvalMultiSelect
                            ? '已选 $selectedTodoCount 项'
                            : (todoCount > 0 ? '审批 ($todoCount)' : '审批'),
                        key: const Key('approval_center_title'),
                        style: TextStyle(
                          fontSize: 15.5,
                          fontWeight: FontWeight.w700,
                          color: primaryFg,
                        ),
                      ),
                    ),
                    Align(
                      alignment: Alignment.centerRight,
                      child: approvalMultiSelect
                          ? GestureDetector(
                              key: const Key('approval_batch_ok_btn'),
                              onTap:
                                  selectedTodoCount > 0 ? onBatchApprove : null,
                              child: Container(
                                width: 36,
                                height: 36,
                                decoration: BoxDecoration(
                                  color: selectedTodoCount > 0
                                      ? BfPalette.emerald
                                      : BfPalette.cardSubtle(isDark),
                                  shape: BoxShape.circle,
                                  border: Border.all(
                                    color: selectedTodoCount > 0
                                        ? const Color(0xFF4ADE80)
                                        : BfPalette.border(isDark),
                                  ),
                                ),
                                alignment: Alignment.center,
                                child: BfLinearIcon(
                                  BfIconKind.check,
                                  size: 18,
                                  color: selectedTodoCount > 0
                                      ? const Color(0xFF052E16)
                                      : secondaryFg,
                                  strokeWidth: 2.2,
                                ),
                              ),
                            )
                          : BfGlassCircleButton(
                              key: const Key('approval_multiselect_btn'),
                              size: isCompactOuter ? 34 : 36,
                              darkMode: isDark,
                              tooltip: '批量多选审批',
                              onTap: onToggleApprovalMultiSelect ?? () {},
                              child: BfLinearIcon(
                                BfIconKind.list,
                                size: 16.5,
                                color: primaryFg,
                              ),
                            ),
                    ),
                  ],
                )
              : Row(
                  mainAxisAlignment: MainAxisAlignment.spaceBetween,
                  children: <Widget>[
                    Flexible(
                      child: _buildFusedDrawerProjectCapsule(
                        isDark: isDark,
                        primaryFg: primaryFg,
                        secondaryFg: secondaryFg,
                        enrolled: acct.enrolled,
                        compact: isCompactOuter,
                      ),
                    ),
                    const SizedBox(width: 10),
                    Row(
                      mainAxisSize: MainAxisSize.min,
                      children: <Widget>[
                        BfGlassCircleButton(
                          key: const Key('topbar_bell_btn'),
                          size: isCompactOuter ? 34 : 36,
                          darkMode: isDark,
                          tooltip: '审批与提醒',
                          onTap: onTapBell,
                          child: Stack(
                            clipBehavior: Clip.none,
                            children: <Widget>[
                              BfLinearIcon(
                                BfIconKind.bell,
                                size: 16,
                                color: primaryFg,
                              ),
                              if (todoCount > 0)
                                Positioned(
                                  right: -2,
                                  top: -2,
                                  child: Container(
                                    key: const Key('topbar_bell_dot'),
                                    width: 7,
                                    height: 7,
                                    decoration: const BoxDecoration(
                                      color: BfPalette.rose,
                                      shape: BoxShape.circle,
                                    ),
                                  ),
                                ),
                            ],
                          ),
                        ),
                        const SizedBox(width: 8),
                        BfGlassCircleButton(
                          key: const Key('topbar_quick_add_btn'),
                          size: isCompactOuter ? 34 : 36,
                          darkMode: isDark,
                          tooltip: '快捷新建',
                          onTap: onToggleQuickAddPopover,
                          child: BfLinearIcon(
                            BfIconKind.plus,
                            size: 17,
                            color: primaryFg,
                          ),
                        ),
                      ],
                    ),
                  ],
                ),
      ),
    );
  }

  Widget _buildFusedDrawerProjectCapsule({
    required bool isDark,
    required Color primaryFg,
    required Color secondaryFg,
    required bool enrolled,
    bool compact = false,
  }) {
    return Container(
      key: const Key('topbar_fused_capsule'),
      height: 36,
      decoration: BoxDecoration(
        color: BfPalette.card(isDark),
        borderRadius: BorderRadius.circular(999),
        border: Border.all(color: BfPalette.border(isDark)),
        boxShadow: <BoxShadow>[
          BoxShadow(
            color: Colors.black.withValues(alpha: isDark ? 0.30 : 0.06),
            blurRadius: 10,
            offset: const Offset(0, 3),
          ),
        ],
      ),
      child: Row(
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          GestureDetector(
            key: const Key('topbar_drawer_btn'),
            behavior: HitTestBehavior.opaque,
            onTap: onOpenDrawer,
            child: Padding(
              padding: const EdgeInsets.symmetric(horizontal: 11, vertical: 8),
              child: BfLinearIcon(
                BfIconKind.menu,
                size: 16.5,
                color: primaryFg,
              ),
            ),
          ),
          Container(width: 1, height: 16, color: BfPalette.border(isDark)),
          Flexible(
            child: GestureDetector(
              key: const Key('topbar_project_btn'),
              behavior: HitTestBehavior.opaque,
              onTap: onToggleProjectPopover,
              child: Padding(
                padding: const EdgeInsets.fromLTRB(9, 6, 11, 6),
                child: Row(
                  mainAxisSize: MainAxisSize.min,
                  children: <Widget>[
                    Container(
                      key: const Key('topbar_primary_online_dot'),
                      width: 7.5,
                      height: 7.5,
                      decoration: BoxDecoration(
                        color:
                            enrolled ? BfPalette.emeraldBright : BfPalette.amber,
                        shape: BoxShape.circle,
                      ),
                    ),
                    const SizedBox(width: 6),
                    Flexible(
                      child: ConstrainedBox(
                        constraints:
                            BoxConstraints(maxWidth: compact ? 132 : 168),
                        child: Text(
                          projectTitle,
                          maxLines: 1,
                          overflow: TextOverflow.ellipsis,
                          style: TextStyle(
                            fontSize: 13,
                            fontWeight: FontWeight.w600,
                            color: primaryFg,
                          ),
                        ),
                      ),
                    ),
                    const SizedBox(width: 4),
                    BfLinearIcon(
                      BfIconKind.chevronDown,
                      size: 13,
                      color: secondaryFg,
                    ),
                  ],
                ),
              ),
            ),
          ),
        ],
      ),
    );
  }
}

/// Solid 18pt rounded floating popover overlay anchored below [PhoneTopBar].
class PhoneTopPopoverOverlay extends ConsumerWidget {
  const PhoneTopPopoverOverlay({
    super.key,
    required this.kind,
    required this.onDismiss,
    required this.onOpenGroupChat,
    required this.onOpenEnroll,
  });

  final PhoneTopPopoverKind kind;
  final VoidCallback onDismiss;
  final ValueChanged<ConversationItem> onOpenGroupChat;
  final VoidCallback onOpenEnroll;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    if (kind == PhoneTopPopoverKind.none) {
      return const SizedBox.shrink();
    }
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final WorkspaceState workspace = ref.watch(workspaceProvider);
    final double topPad = MediaQuery.paddingOf(context).top + 56;
    final bool isProject = kind == PhoneTopPopoverKind.project;

    return Stack(
      children: <Widget>[
        Positioned.fill(
          child: GestureDetector(
            behavior: HitTestBehavior.opaque,
            onTap: onDismiss,
            child: const ColoredBox(color: Colors.transparent),
          ),
        ),
        Positioned(
          top: topPad,
          left: isProject ? 14 : null,
          right: isProject ? null : 14,
          child: Material(
            type: MaterialType.transparency,
            child: Container(
              key: Key(
                isProject ? 'phone_project_popover' : 'phone_quick_add_popover',
              ),
              width: isProject ? 242 : 196,
              padding: const EdgeInsets.all(6),
              decoration: BoxDecoration(
                color: BfPalette.card(isDark),
                borderRadius: BorderRadius.circular(18),
                border: Border.all(color: BfPalette.border(isDark)),
                boxShadow: <BoxShadow>[
                  BoxShadow(
                    color: Colors.black.withValues(alpha: 0.06),
                    blurRadius: 6,
                    offset: const Offset(0, 3),
                  ),
                ],
              ),
              child: isProject
                  ? _buildProjectMenu(
                      context,
                      ref,
                      workspace,
                      isDark,
                      primaryFg,
                      secondaryFg,
                    )
                  : _buildQuickAddMenu(context, ref, isDark, primaryFg),
            ),
          ),
        ),
      ],
    );
  }

  Widget _buildProjectMenu(
    BuildContext context,
    WidgetRef ref,
    WorkspaceState workspace,
    bool isDark,
    Color primaryFg,
    Color secondaryFg,
  ) {
    return Column(
      mainAxisSize: MainAxisSize.min,
      crossAxisAlignment: CrossAxisAlignment.start,
      children: <Widget>[
        Padding(
          padding: const EdgeInsets.fromLTRB(10, 6, 10, 4),
          child: Text(
            '切换项目',
            style: TextStyle(fontSize: 11, color: secondaryFg),
          ),
        ),
        for (final ProjectItem p in workspace.projects)
          InkWell(
            key: Key('proj_chip_${p.id}'),
            borderRadius: BorderRadius.circular(11),
            onTap: () {
              ref.read(workspaceProvider.notifier).selectProject(p.id);
              onDismiss();
            },
            child: Padding(
              padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 8),
              child: Row(
                children: <Widget>[
                  Expanded(
                    child: Text(
                      p.archived ? '${p.name}（已归档）' : p.name,
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      style: TextStyle(
                        fontSize: 13.5,
                        fontWeight: p.id == workspace.selectedProjectId
                            ? FontWeight.w700
                            : FontWeight.w500,
                        color: primaryFg,
                      ),
                    ),
                  ),
                  if (p.id == workspace.selectedProjectId)
                    const Padding(
                      padding: EdgeInsets.only(right: 6),
                      child: BfLinearIcon(
                        BfIconKind.check,
                        size: 14,
                        color: BfPalette.emeraldBright,
                      ),
                    ),
                  GestureDetector(
                    key: Key('proj_edit_btn_${p.id}'),
                    onTap: () {
                      onDismiss();
                      ProjectEditDialog.show(context, existingProject: p);
                    },
                    child: Padding(
                      padding: const EdgeInsets.all(4),
                      child: BfLinearIcon(
                        BfIconKind.pencil,
                        size: 13,
                        color: secondaryFg,
                      ),
                    ),
                  ),
                ],
              ),
            ),
          ),
        Divider(color: BfPalette.border(isDark), height: 8),
        _PopoverOptionTile(
          key: const Key('phone_new_project_btn'),
          icon: BfIconKind.plus,
          label: '新建项目',
          color: primaryFg,
          onTap: () {
            onDismiss();
            ProjectEditDialog.show(context);
          },
        ),
      ],
    );
  }

  Widget _buildQuickAddMenu(
    BuildContext context,
    WidgetRef ref,
    bool isDark,
    Color primaryFg,
  ) {
    return Column(
      mainAxisSize: MainAxisSize.min,
      children: <Widget>[
        _PopoverOptionTile(
          key: const Key('quick_add_bot'),
          icon: BfIconKind.bot,
          label: '新建 Bot',
          color: primaryFg,
          onTap: () {
            onDismiss();
            PlushEditorSheet.show(context);
          },
        ),
        _PopoverOptionTile(
          key: const Key('quick_add_bot_group'),
          icon: BfIconKind.layers,
          label: '创建 Bot 分组',
          color: primaryFg,
          onTap: () {
            onDismiss();
            showBotGroupDialog(context, ref);
          },
        ),
        _PopoverOptionTile(
          key: const Key('quick_add_group_conv'),
          icon: BfIconKind.users,
          label: '发起群聊',
          color: primaryFg,
          onTap: () async {
            onDismiss();
            final ConversationItem? created =
                await CreateGroupConvSheet.show(context);
            if (created != null) {
              onOpenGroupChat(created);
            }
          },
        ),
        _PopoverOptionTile(
          key: const Key('quick_add_project'),
          icon: BfIconKind.folder,
          label: '新建项目',
          color: primaryFg,
          onTap: () {
            onDismiss();
            ProjectEditDialog.show(context);
          },
        ),
        Divider(color: BfPalette.border(isDark), height: 8),
        _PopoverOptionTile(
          key: const Key('phone_scan_qr_btn'),
          icon: BfIconKind.qrCode,
          label: '扫码连接电脑',
          color: primaryFg,
          onTap: () {
            onDismiss();
            onOpenEnroll();
          },
        ),
      ],
    );
  }
}

class _PopoverOptionTile extends StatelessWidget {
  const _PopoverOptionTile({
    super.key,
    required this.icon,
    required this.label,
    required this.color,
    required this.onTap,
  });

  final BfIconKind icon;
  final String label;
  final Color color;
  final VoidCallback onTap;

  @override
  Widget build(BuildContext context) {
    return InkWell(
      borderRadius: BorderRadius.circular(11),
      onTap: onTap,
      child: Padding(
        padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 9),
        child: Row(
          children: <Widget>[
            BfLinearIcon(icon, size: 15.5, color: color),
            const SizedBox(width: 9),
            Expanded(
              child: Text(
                label,
                style: TextStyle(
                  fontSize: 13.5,
                  fontWeight: FontWeight.w500,
                  color: color,
                ),
              ),
            ),
          ],
        ),
      ),
    );
  }
}

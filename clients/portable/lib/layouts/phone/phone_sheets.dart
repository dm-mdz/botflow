// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/todos_tasks_state.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/desktop_modal_frame.dart';
import '../../shared/widgets/plush_avatar.dart';

export 'phone_bot_more_sheet.dart';
export 'phone_session_switch_sheet.dart';
export 'phone_worker_sheets.dart';

/// Topbar bell reminders BottomSheet (1:1 aligned with Mobile v2.1):
/// previews pending approvals & upcoming scheduled tasks instead of jumping tabs abruptly.
Future<void> showPhoneRemindersSheet(
  BuildContext context,
  WidgetRef ref, {
  required ValueChanged<int> onSwitchTab,
}) {
  final List<ApprovalTodoItem> todos = ref.read(approvalsProvider).todos;
  final List<PortableScheduleItem> schedules =
      ref.read(tasksScheduleProvider).schedules;
  final bool isDark = BfPalette.isDark(context);
  final Color primaryFg = BfPalette.textPrimary(isDark);
  final Color secondaryFg = BfPalette.textSecondary(isDark);

  return showModalBottomSheet<void>(
    context: context,
    backgroundColor: BfPalette.card(isDark),
    shape: const RoundedRectangleBorder(
      borderRadius: BorderRadius.vertical(top: Radius.circular(24)),
    ),
    builder: (BuildContext sheetCtx) {
      return SafeArea(
        key: const Key('phone_reminders_sheet'),
        top: false,
        child: Padding(
          padding: const EdgeInsets.fromLTRB(18, 12, 18, 18),
          child: Column(
            mainAxisSize: MainAxisSize.min,
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: <Widget>[
              Center(
                child: Container(
                  width: 36,
                  height: 4,
                  decoration: BoxDecoration(
                    color: BfPalette.border(isDark),
                    borderRadius: BorderRadius.circular(999),
                  ),
                ),
              ),
              const SizedBox(height: 14),
              Row(
                children: <Widget>[
                  BfLinearIcon(BfIconKind.bell, size: 17, color: primaryFg),
                  const SizedBox(width: 8),
                  Expanded(
                    child: Text(
                      '提醒与待处理',
                      style: TextStyle(
                        fontSize: 16,
                        fontWeight: FontWeight.w700,
                        color: primaryFg,
                      ),
                    ),
                  ),
                  if (todos.isNotEmpty)
                    BfStatusPill(
                      label: '${todos.length} 项审批',
                      color: BfPalette.rose,
                    ),
                ],
              ),
              const SizedBox(height: 12),
              if (todos.isEmpty && schedules.isEmpty)
                Padding(
                  padding: const EdgeInsets.symmetric(vertical: 24),
                  child: Column(
                    children: <Widget>[
                      const BfLinearIcon(
                        BfIconKind.check,
                        size: 28,
                        color: BfPalette.emeraldBright,
                      ),
                      const SizedBox(height: 8),
                      Text(
                        '当前没有待处理审批或提醒',
                        style: TextStyle(fontSize: 13.5, color: secondaryFg),
                      ),
                    ],
                  ),
                )
              else ...<Widget>[
                for (final ApprovalTodoItem todo in todos.take(3))
                  Padding(
                    padding: const EdgeInsets.only(bottom: 8),
                    child: BfSurfaceCard(
                      darkMode: isDark,
                      borderRadius: 14,
                      padding: const EdgeInsets.symmetric(
                        horizontal: 12,
                        vertical: 10,
                      ),
                      onTap: () {
                        Navigator.of(sheetCtx).pop();
                        onSwitchTab(1);
                      },
                      child: Row(
                        children: <Widget>[
                          BfLinearIcon(
                            todo.isHighRisk
                                ? BfIconKind.shieldAlert
                                : BfIconKind.shield,
                            size: 16,
                            color: todo.isHighRisk
                                ? BfPalette.rose
                                : BfPalette.amber,
                          ),
                          const SizedBox(width: 10),
                          Expanded(
                            child: Column(
                              crossAxisAlignment: CrossAxisAlignment.start,
                              children: <Widget>[
                                Text(
                                  todo.title,
                                  maxLines: 1,
                                  overflow: TextOverflow.ellipsis,
                                  style: TextStyle(
                                    fontSize: 13,
                                    fontWeight: FontWeight.w600,
                                    color: primaryFg,
                                  ),
                                ),
                                Text(
                                  '${todo.botName} · ${todo.isHighRisk ? '高风险审批' : (todo.isSecureStore ? '安全录入' : '待审批')}',
                                  style: TextStyle(
                                    fontSize: 11.5,
                                    color: secondaryFg,
                                  ),
                                ),
                              ],
                            ),
                          ),
                          BfLinearIcon(
                            BfIconKind.chevronRight,
                            size: 14,
                            color: secondaryFg,
                          ),
                        ],
                      ),
                    ),
                  ),
                if (schedules.isNotEmpty) ...<Widget>[
                  const SizedBox(height: 4),
                  Text(
                    '定时计划 (${schedules.length})',
                    style: TextStyle(
                      fontSize: 11.5,
                      fontWeight: FontWeight.w600,
                      color: secondaryFg,
                    ),
                  ),
                  const SizedBox(height: 6),
                  for (final PortableScheduleItem s in schedules.take(2))
                    Padding(
                      padding: const EdgeInsets.only(bottom: 6),
                      child: Row(
                        children: <Widget>[
                          BfLinearIcon(
                            BfIconKind.clock,
                            size: 14,
                            color: secondaryFg,
                          ),
                          const SizedBox(width: 8),
                          Expanded(
                            child: Text(
                              '${s.name} · ${s.cronExpr}',
                              maxLines: 1,
                              overflow: TextOverflow.ellipsis,
                              style: TextStyle(fontSize: 12.5, color: primaryFg),
                            ),
                          ),
                        ],
                      ),
                    ),
                ],
                const SizedBox(height: 8),
                SizedBox(
                  height: 44,
                  child: FilledButton(
                    key: const Key('reminders_go_approvals_btn'),
                    onPressed: () {
                      Navigator.of(sheetCtx).pop();
                      onSwitchTab(1);
                    },
                    child: Text(
                      todos.isNotEmpty
                          ? '前往审批中心 (${todos.length})'
                          : '查看审批中心',
                    ),
                  ),
                ),
              ],
            ],
          ),
        ),
      );
    },
  );
}

/// Center raised Manager Bot long-press quick panel (1:1 aligned with Mobile v2.1).
Future<void> showManagerQuickSheet(
  BuildContext context,
  WidgetRef ref, {
  required VoidCallback onOpenManagerChat,
  required VoidCallback onGoOverview,
  required ValueChanged<int> onSwitchProject,
}) {
  final WorkspaceState ws = ref.read(workspaceProvider);
  final BotItem? mgr = ws.activeManagerBot;
  final bool isDark = BfPalette.isDark(context);
  final Color primaryFg = BfPalette.textPrimary(isDark);
  final Color secondaryFg = BfPalette.textSecondary(isDark);

  return showModalBottomSheet<void>(
    context: context,
    backgroundColor: BfPalette.card(isDark),
    shape: const RoundedRectangleBorder(
      borderRadius: BorderRadius.vertical(top: Radius.circular(24)),
    ),
    builder: (BuildContext sheetCtx) {
      return SafeArea(
        key: const Key('manager_quick_sheet'),
        top: false,
        child: Padding(
          padding: const EdgeInsets.fromLTRB(18, 12, 18, 18),
          child: Column(
            mainAxisSize: MainAxisSize.min,
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: <Widget>[
              Center(
                child: Container(
                  width: 36,
                  height: 4,
                  decoration: BoxDecoration(
                    color: BfPalette.border(isDark),
                    borderRadius: BorderRadius.circular(999),
                  ),
                ),
              ),
              const SizedBox(height: 14),
              Row(
                children: <Widget>[
                  PlushAvatar(
                    accentColor: mgr != null
                        ? Color(mgr.accentColorValue)
                        : BfPalette.brandOrange,
                    label: mgr?.name ?? '管理 Bot',
                    avatarJson: mgr?.avatarJson ?? '',
                    isManager: true,
                    size: 40,
                  ),
                  const SizedBox(width: 12),
                  Expanded(
                    child: Column(
                      crossAxisAlignment: CrossAxisAlignment.start,
                      children: <Widget>[
                        Text(
                          mgr?.name ?? '管理 Bot',
                          style: TextStyle(
                            fontSize: 15.5,
                            fontWeight: FontWeight.w700,
                            color: primaryFg,
                          ),
                        ),
                        Text(
                          ws.activeProject?.name ?? '当前项目总控',
                          style: TextStyle(fontSize: 12, color: secondaryFg),
                        ),
                      ],
                    ),
                  ),
                ],
              ),
              const SizedBox(height: 14),
              SizedBox(
                height: 44,
                child: FilledButton(
                  key: const Key('manager_quick_chat_btn'),
                  onPressed: () {
                    Navigator.of(sheetCtx).pop();
                    onOpenManagerChat();
                  },
                  child: const Text('与管理 Bot 对话'),
                ),
              ),
              const SizedBox(height: 8),
              SizedBox(
                height: 42,
                child: OutlinedButton(
                  key: const Key('manager_quick_overview_btn'),
                  onPressed: () {
                    Navigator.of(sheetCtx).pop();
                    onGoOverview();
                  },
                  child: const Text('返回项目总览'),
                ),
              ),
              if (ws.projects.length > 1) ...<Widget>[
                const SizedBox(height: 14),
                Text(
                  '快速切换项目',
                  style: TextStyle(
                    fontSize: 11.5,
                    fontWeight: FontWeight.w600,
                    color: secondaryFg,
                  ),
                ),
                const SizedBox(height: 8),
                Wrap(
                  spacing: 6,
                  runSpacing: 6,
                  children: ws.projects.map((ProjectItem p) {
                    return BfSelectPill(
                      label: p.name,
                      selected: p.id == ws.selectedProjectId,
                      onTap: () {
                        Navigator.of(sheetCtx).pop();
                        onSwitchProject(p.id);
                      },
                    );
                  }).toList(),
                ),
              ],
            ],
          ),
        ),
      );
    },
  );
}

/// Dialog for creating or renaming a Bot group (`chat.group.upsert(5904)`).
Future<BotGroupItem?> showBotGroupDialog(
  BuildContext context,
  WidgetRef ref, {
  BotGroupItem? existing,
}) async {
  final TextEditingController ctrl =
      TextEditingController(text: existing?.name ?? '');
  final String? entered = await showBfDesktopDialog<String>(
    context: context,
    builder: (BuildContext dlgCtx) {
      return BfDesktopModalFrame(
        key: const Key('bot_group_edit_dialog'),
        title: existing == null ? '创建 Bot 分组' : '重命名 Bot 分组',
        maxWidth: 420,
        actions: <Widget>[
          BfModalButton.secondary(
            label: '取消',
            onPressed: () => Navigator.of(dlgCtx).pop(),
          ),
          BfModalButton.primary(
            key: const Key('bot_group_save_btn'),
            label: existing == null ? '创建' : '保存',
            onPressed: () => Navigator.of(dlgCtx).pop(ctrl.text.trim()),
          ),
        ],
        child: TextField(
          key: const Key('bot_group_name_input'),
          controller: ctrl,
          autofocus: true,
          decoration: const InputDecoration(
            labelText: '分组名称',
            hintText: '例如：前端研发组 / 质检团队',
            border: OutlineInputBorder(),
            isDense: true,
          ),
          onSubmitted: (String v) => Navigator.of(dlgCtx).pop(v.trim()),
        ),
      );
    },
  );
  ctrl.dispose();
  if (entered == null || entered.isEmpty) {
    return null;
  }
  final int projId =
      existing?.projId ?? ref.read(workspaceProvider).selectedProjectId;
  return ref.read(workspaceProvider.notifier).upsertBotGroup(
        projId: projId,
        groupId: existing?.id,
        name: entered,
      );
}

/// Bottom sheet for renaming or deleting a Bot group from Tab 1 (`PhoneBotsTab`).
Future<void> showBotGroupManageSheet(
  BuildContext context,
  WidgetRef ref,
  BotGroupItem group,
) {
  final bool isDark = BfPalette.isDark(context);
  final Color primaryFg = BfPalette.textPrimary(isDark);
  return showModalBottomSheet<void>(
    context: context,
    backgroundColor: BfPalette.card(isDark),
    shape: const RoundedRectangleBorder(
      borderRadius: BorderRadius.vertical(top: Radius.circular(24)),
    ),
    builder: (BuildContext ctx) => SafeArea(
      key: Key('group_manage_sheet_${group.id}'),
      top: false,
      child: Padding(
        padding: const EdgeInsets.fromLTRB(18, 10, 18, 18),
        child: Column(
          mainAxisSize: MainAxisSize.min,
          children: <Widget>[
            Container(
              width: 36,
              height: 4,
              decoration: BoxDecoration(
                color: BfPalette.border(isDark),
                borderRadius: BorderRadius.circular(999),
              ),
            ),
            const SizedBox(height: 12),
            Text(
              '管理分组「${group.name}」',
              style: TextStyle(
                fontSize: 15.5,
                fontWeight: FontWeight.w700,
                color: primaryFg,
              ),
            ),
            const SizedBox(height: 8),
            Divider(color: BfPalette.border(isDark), height: 1),
            ListTile(
              key: Key('group_rename_${group.id}'),
              leading: BfLinearIcon(
                BfIconKind.pencil,
                size: 17,
                color: primaryFg,
              ),
              title: const Text('重命名分组'),
              onTap: () {
                Navigator.of(ctx).pop();
                showBotGroupDialog(context, ref, existing: group);
              },
            ),
            ListTile(
              key: Key('group_delete_${group.id}'),
              leading: const BfLinearIcon(
                BfIconKind.trash,
                size: 17,
                color: BfPalette.rose,
              ),
              title: const Text(
                '删除分组',
                style: TextStyle(
                  color: BfPalette.rose,
                  fontWeight: FontWeight.w600,
                ),
              ),
              onTap: () async {
                Navigator.of(ctx).pop();
                await ref
                    .read(workspaceProvider.notifier)
                    .deleteBotGroup(group.id);
              },
            ),
          ],
        ),
      ),
    ),
  );
}

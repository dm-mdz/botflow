import 'dart:convert';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/todos_tasks_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';
import 'command_board_cards.dart';
import 'desktop_modal_frame.dart';

export 'approval_overlays.dart';
export 'library_vault_views.dart';

/// Unified approval inbox featuring neutral `BfSurfaceCard` styling, semantic risk
/// badges, per-card inline note inputs, multi-select emerald checkmarks, and
/// mandatory non-empty reject reason enforcement (P3-REQ-024).
class ApprovalInboxList extends ConsumerStatefulWidget {
  const ApprovalInboxList({
    super.key,
    this.onEnterTakeover,
    this.bottomPadding = 16,
  });

  final void Function(ApprovalTodoItem todo)? onEnterTakeover;
  final double bottomPadding;

  @override
  ConsumerState<ApprovalInboxList> createState() => _ApprovalInboxListState();
}

class _ApprovalInboxListState extends ConsumerState<ApprovalInboxList> {
  final Map<String, TextEditingController> _noteControllers =
      <String, TextEditingController>{};

  @override
  void dispose() {
    for (final TextEditingController c in _noteControllers.values) {
      c.dispose();
    }
    super.dispose();
  }

  TextEditingController _noteCtrlFor(String todoId) {
    return _noteControllers.putIfAbsent(todoId, TextEditingController.new);
  }

  static ({String label, Color color}) _riskBadge(ApprovalTodoItem todo) {
    if (todo.isSecureStore) {
      return (label: '安全录入', color: BfPalette.skyLight);
    }
    if (todo.kind == 'takeover') {
      return (label: '远程协助', color: BfPalette.brandOrange);
    }
    if (todo.kind == 'decision' || todo.kind == 'task_decision') {
      return (label: '待决策', color: BfPalette.brandOrange);
    }
    if (todo.isRiskLocked) {
      return (label: '高风险', color: BfPalette.rose);
    }
    final String lower = todo.title.toLowerCase();
    if (lower.contains('exec') ||
        lower.contains('bash') ||
        lower.contains('write') ||
        lower.contains('push')) {
      return (label: '中风险', color: BfPalette.amber);
    }
    return (label: '低风险', color: BfPalette.emeraldBright);
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final ApprovalsState state = ref.watch(approvalsProvider);
    final bool multiSelect = ref.watch(approvalMultiSelectProvider);
    final List<ApprovalTodoItem> todos = state.todos;
    final Set<String> selected = state.selectedTodoIds;
    final int batchableCount = todos
        .where((ApprovalTodoItem t) => !t.isRiskLocked && !t.isSecureStore)
        .length;
    final bool allBatchableSelected =
        batchableCount > 0 && selected.length >= batchableCount;

    Widget buildVaultEntryCard() {
      return BfSurfaceCard(
        key: const Key('vault_6420_card'),
        darkMode: isDark,
        borderRadius: 18,
        padding: const EdgeInsets.all(14),
        child: Row(
          children: <Widget>[
            Container(
              width: 38,
              height: 38,
              decoration: BoxDecoration(
                color: BfPalette.sky.withValues(alpha: isDark ? 0.18 : 0.12),
                borderRadius: BorderRadius.circular(12),
              ),
              alignment: Alignment.center,
              child: const BfLinearIcon(
                BfIconKind.lock,
                size: 18,
                color: BfPalette.sky,
              ),
            ),
            const SizedBox(width: 11),
            Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  Text(
                    '加密发送敏感信息',
                    style: TextStyle(
                      fontSize: 13.5,
                      fontWeight: FontWeight.w700,
                      color: primaryFg,
                    ),
                  ),
                  const SizedBox(height: 2),
                  Text(
                    '通过 0x04 加密通道直达主电脑保险箱，提交后立即擦除明文',
                    style: TextStyle(fontSize: 11.5, color: secondaryFg),
                  ),
                ],
              ),
            ),
            const SizedBox(width: 8),
            FilledButton(
              key: const Key('vault_manual_open_btn'),
              style: FilledButton.styleFrom(
                backgroundColor: BfPalette.ctaBg(isDark),
                foregroundColor: BfPalette.ctaFg(isDark),
                shape: const StadiumBorder(),
                padding: const EdgeInsets.symmetric(
                  horizontal: 13,
                  vertical: 8,
                ),
              ),
              onPressed: () => _openManualVaultDialog(context, ref),
              child: const Text('安全录入'),
            ),
          ],
        ),
      );
    }

    if (todos.isEmpty) {
      return ListView(
        key: const Key('approval_tab_list'),
        padding: EdgeInsets.fromLTRB(16, 16, 16, widget.bottomPadding + 16),
        children: <Widget>[
          BfSurfaceCard(
            darkMode: isDark,
            borderRadius: 20,
            padding: const EdgeInsets.symmetric(horizontal: 20, vertical: 30),
            child: Column(
              mainAxisSize: MainAxisSize.min,
              children: <Widget>[
                const BfLinearIcon(
                  BfIconKind.shield,
                  size: 32,
                  color: BfPalette.emeraldBright,
                ),
                const SizedBox(height: 10),
                Text(
                  '当前没有待处理的审批请求',
                  style: TextStyle(
                    fontSize: 15,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
                const SizedBox(height: 4),
                Text(
                  '有新的高风险操作或接管请求时会第一时间通知你',
                  textAlign: TextAlign.center,
                  style: TextStyle(fontSize: 12.5, color: secondaryFg),
                ),
              ],
            ),
          ),
          const SizedBox(height: 14),
          buildVaultEntryCard(),
        ],
      );
    }

    return Column(
      children: <Widget>[
        Padding(
          key: const Key('approval_header_bar'),
          padding: const EdgeInsets.fromLTRB(16, 6, 16, 4),
          child: Row(
            children: <Widget>[
              Text(
                multiSelect
                    ? '已选 ${selected.length} / $batchableCount 条可批量审批'
                    : '待处理审批 (${todos.length})',
                style: TextStyle(
                  fontSize: 12.5,
                  fontWeight: FontWeight.w600,
                  color: primaryFg,
                ),
              ),
              const Spacer(),
              if (multiSelect)
                BfSelectPill(
                  key: const Key('approval_select_all_btn'),
                  label: allBatchableSelected ? '取消全选' : '一键全选',
                  selected: allBatchableSelected,
                  compact: true,
                  accentColor: BfPalette.emerald,
                  onTap: () {
                    if (allBatchableSelected) {
                      ref.read(approvalsProvider.notifier).clearSelectedTodos();
                    } else {
                      ref
                          .read(approvalsProvider.notifier)
                          .selectAllBatchableTodos();
                    }
                  },
                )
              else if (batchableCount > 0)
                Text(
                  '长按卡片可批量勾选',
                  style: TextStyle(fontSize: 11.5, color: secondaryFg),
                ),
            ],
          ),
        ),
        if (selected.isNotEmpty)
          Container(
            margin: const EdgeInsets.fromLTRB(14, 4, 14, 4),
            padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 8),
            decoration: BoxDecoration(
              color: BfPalette.emerald.withValues(alpha: isDark ? 0.18 : 0.12),
              borderRadius: BorderRadius.circular(14),
              border: Border.all(
                color: BfPalette.emerald.withValues(alpha: 0.35),
              ),
            ),
            child: Row(
              children: <Widget>[
                const BfLinearIcon(
                  BfIconKind.check,
                  size: 16,
                  color: BfPalette.emeraldBright,
                ),
                const SizedBox(width: 6),
                Text(
                  '已选 ${selected.length} 项',
                  style: TextStyle(
                    fontSize: 13,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
                const Spacer(),
                FilledButton.icon(
                  key: const Key('batch_approve_btn'),
                  style: FilledButton.styleFrom(
                    backgroundColor: BfPalette.emerald,
                    foregroundColor: const Color(0xFF052E16),
                  ),
                  onPressed: () async {
                    final int count = await ref
                        .read(approvalsProvider.notifier)
                        .batchApproveSelected();
                    ref.read(approvalMultiSelectProvider.notifier).state = false;
                    if (context.mounted) {
                      showBfTopToast(context, '已批量批准 $count 项常规审批', kind: BfToastKind.success);
                    }
                  },
                  icon: const BfLinearIcon(
                    BfIconKind.check,
                    size: 15,
                    color: Color(0xFF052E16),
                    strokeWidth: 2.2,
                  ),
                  label: const Text('批量批准'),
                ),
              ],
            ),
          ),
        Expanded(
          child: ListView.builder(
            key: const Key('approval_tab_list'),
            padding: EdgeInsets.fromLTRB(14, 6, 14, widget.bottomPadding),
            itemCount: todos.length + 1,
            itemBuilder: (BuildContext context, int idx) {
              if (idx == todos.length) {
                return Padding(
                  padding: const EdgeInsets.only(top: 4),
                  child: buildVaultEntryCard(),
                );
              }
              final ApprovalTodoItem todo = todos[idx];
              final bool isSel = selected.contains(todo.todoId);
              final bool batchable =
                  !todo.isRiskLocked && !todo.isSecureStore;
              final ({String label, Color color}) risk = _riskBadge(todo);
              final TextEditingController noteCtrl = _noteCtrlFor(todo.todoId);

              return Padding(
                padding: const EdgeInsets.only(bottom: 10),
                child: BfSurfaceCard(
                  darkMode: isDark,
                  borderRadius: 20,
                  padding: const EdgeInsets.all(15),
                  borderColor: isSel
                      ? BfPalette.emerald.withValues(alpha: 0.65)
                      : BfPalette.border(isDark),
                  onLongPress: batchable
                      ? () {
                          ref.read(approvalMultiSelectProvider.notifier).state =
                              true;
                          ref
                              .read(approvalsProvider.notifier)
                              .toggleSelectTodo(todo.todoId);
                        }
                      : null,
                  onTap: multiSelect && batchable
                      ? () => ref
                          .read(approvalsProvider.notifier)
                          .toggleSelectTodo(todo.todoId)
                      : null,
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: <Widget>[
                      Row(
                        children: <Widget>[
                          if (multiSelect && batchable) ...<Widget>[
                            GestureDetector(
                              key: Key('todo_select_check_${todo.todoId}'),
                              onTap: () => ref
                                  .read(approvalsProvider.notifier)
                                  .toggleSelectTodo(todo.todoId),
                              child: AnimatedContainer(
                                duration: const Duration(milliseconds: 140),
                                width: 22,
                                height: 22,
                                decoration: BoxDecoration(
                                  color: isSel
                                      ? BfPalette.emerald
                                      : Colors.transparent,
                                  shape: BoxShape.circle,
                                  border: Border.all(
                                    color: isSel
                                        ? BfPalette.emerald
                                        : BfPalette.textMuted(isDark),
                                    width: 1.6,
                                  ),
                                ),
                                alignment: Alignment.center,
                                child: isSel
                                    ? const BfLinearIcon(
                                        BfIconKind.check,
                                        size: 13,
                                        color: Color(0xFF052E16),
                                        strokeWidth: 2.3,
                                      )
                                    : null,
                              ),
                            ),
                            const SizedBox(width: 8),
                          ],
                          BfStatusPill(
                            label: risk.label,
                            color: risk.color,
                            dot: true,
                          ),
                          const SizedBox(width: 8),
                          Expanded(
                            child: Text(
                              todo.title,
                              maxLines: 1,
                              overflow: TextOverflow.ellipsis,
                              style: TextStyle(
                                fontSize: 14,
                                fontWeight: FontWeight.w700,
                                color: primaryFg,
                              ),
                            ),
                          ),
                          const SizedBox(width: 6),
                          Text(
                            todo.createdAtLabel,
                            style: TextStyle(fontSize: 11, color: secondaryFg),
                          ),
                        ],
                      ),
                      const SizedBox(height: 6),
                      Text(
                        '${todo.botName} · ${todo.detail}',
                        style: TextStyle(
                          fontSize: 12.5,
                          height: 1.4,
                          color: secondaryFg,
                        ),
                      ),
                      if (todo.dangerSummary.isNotEmpty &&
                          todo.dangerSummary != todo.detail)
                        Padding(
                          padding: const EdgeInsets.only(top: 4),
                          child: Text(
                            todo.dangerSummary,
                            key: Key('todo_danger_summary_${todo.todoId}'),
                            style: const TextStyle(fontSize: 11.5, fontWeight: FontWeight.w600, color: BfPalette.rose),
                          ),
                        ),
                      if (!todo.isSecureStore && !multiSelect) ...<Widget>[
                        const SizedBox(height: 9),
                        Container(
                          padding: const EdgeInsets.symmetric(horizontal: 10),
                          decoration: BoxDecoration(
                            color: BfPalette.cardElevated(isDark),
                            borderRadius: BorderRadius.circular(11),
                            border: Border.all(color: BfPalette.border(isDark)),
                          ),
                          child: TextField(
                            key: Key('todo_note_input_${todo.todoId}'),
                            controller: noteCtrl,
                            style: TextStyle(fontSize: 12.5, color: primaryFg),
                            decoration: InputDecoration(
                              filled: false,
                              isDense: true,
                              hintText: '补充审批备注（可选）…',
                              hintStyle: TextStyle(
                                fontSize: 12,
                                color: BfPalette.textMuted(isDark),
                              ),
                              border: InputBorder.none,
                              enabledBorder: InputBorder.none,
                              focusedBorder: InputBorder.none,
                              contentPadding: const EdgeInsets.symmetric(
                                vertical: 8,
                              ),
                            ),
                          ),
                        ),
                      ],
                      if (!multiSelect) ...<Widget>[
                        const SizedBox(height: 11),
                        Row(
                          children: <Widget>[
                            Expanded(
                              flex: 1,
                              child: SizedBox(
                                height: 40,
                                child: OutlinedButton(
                                  key: Key('todo_deny_${todo.todoId}'),
                                  style: OutlinedButton.styleFrom(
                                    shape: const StadiumBorder(),
                                  ),
                                  onPressed: () async {
                                    final String? reason =
                                        await showRejectReasonDialog(
                                      context,
                                      title: '拒绝审批 · ${todo.title}',
                                      hintText: '请输入拒绝原因（必填）',
                                    );
                                    if (reason == null || !context.mounted) {
                                      return;
                                    }
                                    await ref
                                        .read(approvalsProvider.notifier)
                                        .answerTodo(
                                          todoId: todo.todoId,
                                          action: 'deny',
                                          reason: reason,
                                        );
                                  },
                                  child: const Text('拒绝'),
                                ),
                              ),
                            ),
                            const SizedBox(width: 8),
                            Expanded(
                              flex: 2,
                              child: SizedBox(
                                height: 40,
                                child: todo.isSecureStore
                                    ? FilledButton.icon(
                                        key: Key(
                                          'todo_secure_entry_${todo.todoId}',
                                        ),
                                        style: FilledButton.styleFrom(
                                          shape: const StadiumBorder(),
                                        ),
                                        onPressed: () =>
                                            _openSecureStoreDialog(
                                          context,
                                          ref,
                                          todo,
                                        ),
                                        icon: BfLinearIcon(
                                          BfIconKind.lock,
                                          size: 14,
                                          color: BfPalette.ctaFg(isDark),
                                        ),
                                        label: const Text('前往安全录入'),
                                      )
                                    : (todo.kind == 'takeover' &&
                                            widget.onEnterTakeover != null)
                                        ? FilledButton.icon(
                                            key: Key(
                                              'todo_takeover_${todo.todoId}',
                                            ),
                                            style: FilledButton.styleFrom(
                                              shape: const StadiumBorder(),
                                            ),
                                            onPressed: () =>
                                                widget.onEnterTakeover!(todo),
                                            icon: BfLinearIcon(
                                              BfIconKind.remoteScreen,
                                              size: 14,
                                              color: BfPalette.ctaFg(isDark),
                                            ),
                                            label: const Text('进入远控接管'),
                                          )
                                        : FilledButton(
                                            key: Key(
                                              'todo_allow_once_${todo.todoId}',
                                            ),
                                            style: FilledButton.styleFrom(
                                              shape: const StadiumBorder(),
                                            ),
                                            onPressed: () async {
                                              final String note =
                                                  noteCtrl.text.trim();
                                              await ref
                                                  .read(
                                                    approvalsProvider.notifier,
                                                  )
                                                  .answerTodo(
                                                    todoId: todo.todoId,
                                                    action: 'allow_once',
                                                    reason: note,
                                                  );
                                            },
                                            child: const Text('允许一次'),
                                          ),
                              ),
                            ),
                          ],
                        ),
                        if (todo.allowAlwaysGrant)
                          Align(
                            alignment: Alignment.centerRight,
                            child: TextButton(
                              key: Key('todo_allow_always_${todo.todoId}'),
                              onPressed: () async {
                                final String note = noteCtrl.text.trim();
                                await ref
                                    .read(approvalsProvider.notifier)
                                    .answerTodo(
                                      todoId: todo.todoId,
                                      action: 'allow_always',
                                      reason: note,
                                    );
                              },
                              child: const Text('总是允许'),
                            ),
                          )
                        else if (todo.isRiskLocked && !todo.isSecureStore)
                          Padding(
                            padding: const EdgeInsets.only(top: 6),
                            child: Align(
                              alignment: Alignment.centerRight,
                              child: Text('高危操作仅支持单次确认', key: Key('todo_highrisk_hint_${todo.todoId}'), style: TextStyle(fontSize: 11, color: secondaryFg)),
                            ),
                          ),
                      ],
                    ],
                  ),
                ),
              );
            },
          ),
        ),
      ],
    );
  }

  Future<void> _openManualVaultDialog(
    BuildContext context,
    WidgetRef ref,
  ) async {
    final TextEditingController labelCtrl = TextEditingController();
    await showDialog<void>(
      context: context,
      builder: (BuildContext dialogContext) {
        return _SecureStoreEntryDialog(
          title: '自定义敏感凭据',
          labelController: labelCtrl,
          onSubmitBytes: (Uint8List bytes) async {
            final String label = labelCtrl.text.trim().isEmpty
                ? '移动端安全凭据'
                : labelCtrl.text.trim();
            await ref.read(approvalsProvider.notifier).submitVaultSecret(
                  label: label,
                  scope: '全局项目',
                  secretBytes: bytes,
                );
          },
        );
      },
    );
    labelCtrl.dispose();
  }

  Future<void> _openSecureStoreDialog(
    BuildContext context,
    WidgetRef ref,
    ApprovalTodoItem todo,
  ) async {
    await showDialog<void>(
      context: context,
      builder: (BuildContext dialogContext) {
        return _SecureStoreEntryDialog(
          title: todo.title,
          onSubmitBytes: (Uint8List bytes) async {
            await ref.read(approvalsProvider.notifier).submitVaultSecret(
                  label: todo.title,
                  scope: 'todo:${todo.todoId}',
                  secretBytes: bytes,
                  resolveTodoId: todo.todoId,
                );
          },
        );
      },
    );
  }
}

class _SecureStoreEntryDialog extends StatefulWidget {
  const _SecureStoreEntryDialog({
    required this.title,
    required this.onSubmitBytes,
    this.labelController,
  });

  final String title;
  final Future<void> Function(Uint8List secretBytes) onSubmitBytes;
  final TextEditingController? labelController;

  @override
  State<_SecureStoreEntryDialog> createState() =>
      _SecureStoreEntryDialogState();
}

class _SecureStoreEntryDialogState extends State<_SecureStoreEntryDialog> {
  final TextEditingController _secretCtrl = TextEditingController();

  @override
  void dispose() {
    _secretCtrl.clear();
    _secretCtrl.dispose();
    super.dispose();
  }

  Future<void> _submit() async {
    final String raw = _secretCtrl.text;
    _secretCtrl.clear();
    if (raw.isEmpty) {
      return;
    }
    final Uint8List bytes = Uint8List.fromList(utf8.encode(raw));
    await widget.onSubmitBytes(bytes);
    if (mounted) {
      Navigator.of(context).pop();
    }
  }

  @override
  Widget build(BuildContext context) {
    return BfDesktopModalFrame(
      key: const Key('secure_store_entry_dialog'),
      title: '安全凭据录入 · ${widget.title}',
      maxWidth: 440,
      actions: <Widget>[
        BfModalButton.secondary(
          label: '取消',
          onPressed: () {
            _secretCtrl.clear();
            Navigator.of(context).pop();
          },
        ),
        BfModalButton.primary(
          key: const Key('secure_store_dialog_submit_btn'),
          label: '加密提交',
          onPressed: _submit,
        ),
      ],
      child: Column(
        mainAxisSize: MainAxisSize.min,
        children: <Widget>[
          if (widget.labelController != null) ...<Widget>[
            TextField(
              key: const Key('secure_store_dialog_label_input'),
              controller: widget.labelController,
              decoration: const InputDecoration(
                labelText: '凭据名称（例如：API Key / 服务器密码）',
                border: OutlineInputBorder(),
                isDense: true,
              ),
            ),
            const SizedBox(height: 10),
          ],
          TextField(
            key: const Key('secure_store_dialog_secret_input'),
            controller: _secretCtrl,
            obscureText: true,
            enableSuggestions: false,
            autocorrect: false,
            decoration: const InputDecoration(
              labelText: '凭据密文（提交后立即清空并擦零）',
              border: OutlineInputBorder(),
              isDense: true,
            ),
          ),
        ],
      ),
    );
  }
}

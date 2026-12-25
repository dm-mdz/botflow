import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../shared/state/app_providers.dart';
import '../shared/state/chat_state.dart';
import '../shared/state/todos_tasks_state.dart';
import '../shared/state/workspace_state.dart';
import '../shared/theme/bf_ui_primitives.dart';

/// Editable Bot private memory card (`chat.mem.get/set(5915/5916)`, <= 4000 Unicode code points)
/// + real formal task plan `(done/total)` + active turn live steps (`已完成 N 步`, `BF-478`)
/// + handoff summary + read-only extraDirs.
class BotDynamicMemoryView extends ConsumerStatefulWidget {
  const BotDynamicMemoryView({
    super.key,
    required this.bot,
  });

  final BotItem? bot;

  @override
  ConsumerState<BotDynamicMemoryView> createState() =>
      _BotDynamicMemoryViewState();
}

class _BotDynamicMemoryViewState extends ConsumerState<BotDynamicMemoryView> {
  late final TextEditingController _memCtrl;
  String? _errorMsg;
  String? _statusMsg;
  bool _saving = false;

  @override
  void initState() {
    super.initState();
    _memCtrl = TextEditingController(text: widget.bot?.memorySummary ?? '');
    _schedulePerBotPlanFetch();
  }

  @override
  void didUpdateWidget(covariant BotDynamicMemoryView oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.bot?.id != widget.bot?.id ||
        oldWidget.bot?.projId != widget.bot?.projId) {
      _memCtrl.text = widget.bot?.memorySummary ?? '';
      _errorMsg = null;
      _statusMsg = null;
      _schedulePerBotPlanFetch();
    }
  }

  bool _isDirectorBot(BotItem bot, WorkspaceState ws) {
    if (bot.isManager) return true;
    for (final ProjectItem p in ws.projects) {
      if (p.id == bot.projId) {
        return bot.isProjectDirector(p);
      }
    }
    return false;
  }

  void _schedulePerBotPlanFetch({bool force = false}) {
    final BotItem? bot = widget.bot;
    if (bot == null || bot.projId <= 0 || bot.id <= 0) return;
    WidgetsBinding.instance.addPostFrameCallback((_) {
      if (!mounted) return;
      final BotItem? liveBot = widget.bot;
      if (liveBot == null || liveBot.projId <= 0 || liveBot.id <= 0) return;
      final WorkspaceState ws = ref.read(workspaceProvider);
      if (_isDirectorBot(liveBot, ws)) return;
      final Map<int, String> botNames = <int, String>{
        for (final BotItem b in ws.bots) b.id: b.name,
      };
      unawaited(
        ref.read(botPlanProvider.notifier).loadBotTaskPlan(
              projId: liveBot.projId,
              botId: liveBot.id,
              force: force,
              botNamesById: botNames,
            ),
      );
    });
  }

  @override
  void dispose() {
    _memCtrl.dispose();
    super.dispose();
  }

  Future<void> _reloadMemory() async {
    final BotItem? bot = widget.bot;
    if (bot == null) {
      return;
    }
    final String? loaded =
        await ref.read(workspaceProvider.notifier).loadBotMemory(bot.id);
    if (loaded != null && mounted) {
      setState(() {
        _memCtrl.text = loaded;
        _errorMsg = null;
        _statusMsg = '已从主设备同步最新私有记忆';
      });
    }
  }

  Future<void> _saveMemory() async {
    final BotItem? bot = widget.bot;
    if (bot == null) {
      return;
    }
    setState(() {
      _saving = true;
      _errorMsg = null;
      _statusMsg = null;
    });
    final String? err = await ref.read(workspaceProvider.notifier).saveBotMemory(
          botId: bot.id,
          content: _memCtrl.text,
        );
    if (!mounted) {
      return;
    }
    setState(() {
      _saving = false;
      if (err != null) {
        _errorMsg = err;
      } else {
        _statusMsg = '私有记忆已保存同步';
      }
    });
  }

  @override
  Widget build(BuildContext context) {
    final BotItem? current = widget.bot;
    if (current == null) {
      return const Center(child: Text('未选中 Bot'));
    }
    ref.listen<int>(
      tasksScheduleProvider.select((TasksScheduleState s) => s.taskMutationEpoch),
      (int? prev, int next) {
        if (prev != null && prev != next) {
          _schedulePerBotPlanFetch(force: true);
        }
      },
    );
    final int codePoints = _memCtrl.text.runes.length;
    final bool overLimit = codePoints > WorkspaceNotifier.maxMemoryCodePoints;
    final WorkspaceState ws = ref.watch(workspaceProvider);
    final TasksScheduleState tasksState = ref.watch(tasksScheduleProvider);
    final bool isDirector = _isDirectorBot(current, ws);
    final List<PortableTaskItem> projTasks = tasksState.tasks
        .where((PortableTaskItem t) => current.projId <= 0 || t.projId == current.projId)
        .toList();
    final TaskScopeSummary? projSummary =
        tasksState.projectSummaryFor(current.projId);
    final BotFormalTaskPlan? botPlan = isDirector
        ? null
        : ref.watch(
            botPlanProvider.select(
              (BotPlanState s) => s.botTaskPlanFor(current.projId, current.id),
            ),
          );
    final List<PortableTaskItem> localBotTasks = projTasks
        .where(
          (PortableTaskItem t) =>
              t.botId > 0 ? t.botId == current.id : t.assigneeBot == current.name,
        )
        .toList();

    final List<PortableTaskItem> displayTasks;
    final int doneTasks;
    final int totalTasks;
    if (isDirector) {
      displayTasks = projTasks;
      doneTasks = projSummary?.doneTotalCount ??
          projTasks
              .where((PortableTaskItem t) => t.status == PortableTaskStatus.done)
              .length;
      totalTasks = projSummary?.totalCount ?? projTasks.length;
    } else if (botPlan != null) {
      final bool fallbackToProject =
          botPlan.summary.totalCount < 2 &&
          projSummary != null &&
          projSummary.totalCount > botPlan.summary.totalCount;
      if (fallbackToProject) {
        displayTasks = projTasks;
        doneTasks = projSummary.doneTotalCount;
        totalTasks = projSummary.totalCount;
      } else {
        displayTasks = botPlan.items;
        doneTasks = botPlan.summary.doneTotalCount;
        totalTasks = botPlan.summary.totalCount;
      }
    } else {
      final bool fallbackToProject =
          localBotTasks.length < 2 &&
          projSummary != null &&
          projSummary.totalCount > localBotTasks.length;
      if (fallbackToProject) {
        displayTasks = projTasks;
        doneTasks = projSummary.doneTotalCount;
        totalTasks = projSummary.totalCount;
      } else {
        displayTasks = localBotTasks;
        doneTasks = localBotTasks
            .where((PortableTaskItem t) => t.status == PortableTaskStatus.done)
            .length;
        totalTasks = localBotTasks.length;
      }
    }
    final TurnStreamSnapshot? liveStream =
        ref.watch(chatProvider).streamFor(current.id);
    final int liveDoneSteps = liveStream == null
        ? 0
        : liveStream.toolSteps
            .where((TurnToolStep s) => s.status == 'done')
            .length;

    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);

    return ListView(
      key: const Key('bot_dynamic_memory_view'),
      padding: const EdgeInsets.all(14),
      children: <Widget>[
        BfSurfaceCard(
          darkMode: isDark,
          borderRadius: 18,
          padding: const EdgeInsets.all(14),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: <Widget>[
              Row(
                children: <Widget>[
                  BfLinearIcon(BfIconKind.brain, size: 17, color: primaryFg),
                  const SizedBox(width: 7),
                  Text(
                    '私有记忆（可读写）',
                    style: TextStyle(
                      fontSize: 14,
                      fontWeight: FontWeight.w700,
                      color: primaryFg,
                    ),
                  ),
                  const Spacer(),
                  IconButton(
                    key: const Key('bot_memory_refresh_btn'),
                    icon: BfLinearIcon(
                      BfIconKind.refresh,
                      size: 16,
                      color: secondaryFg,
                    ),
                    tooltip: '拉取主设备记忆',
                    onPressed: _reloadMemory,
                  ),
                ],
              ),
              const SizedBox(height: 6),
              TextField(
                key: const Key('bot_memory_editor_input'),
                controller: _memCtrl,
                maxLines: 5,
                decoration: InputDecoration(
                  hintText: '输入该 Bot 长期遵守的工作规则与私有上下文…',
                  border: const OutlineInputBorder(),
                  errorText: _errorMsg,
                  helperText:
                      '$codePoints / ${WorkspaceNotifier.maxMemoryCodePoints} 码点',
                  helperStyle: overLimit
                      ? TextStyle(color: Theme.of(context).colorScheme.error)
                      : null,
                ),
                onChanged: (_) => setState(() {
                  _errorMsg = null;
                  _statusMsg = null;
                }),
              ),
              const SizedBox(height: 8),
              Row(
                children: <Widget>[
                  if (_statusMsg != null)
                    Expanded(
                      child: Text(
                        _statusMsg!,
                        key: const Key('bot_memory_status_text'),
                        style: TextStyle(fontSize: 11.5, color: secondaryFg),
                      ),
                    )
                  else
                    const Spacer(),
                  FilledButton.icon(
                    key: const Key('bot_memory_save_btn'),
                    onPressed: _saving ? null : _saveMemory,
                    icon: BfLinearIcon(
                      BfIconKind.check,
                      size: 14,
                      color: BfPalette.ctaFg(isDark),
                    ),
                    label: const Text('保存记忆'),
                  ),
                ],
              ),
            ],
          ),
        ),
        if (liveStream != null && liveStream.toolSteps.isNotEmpty) ...<Widget>[
          const SizedBox(height: 10),
          BfSurfaceCard(
            key: const Key('bot_live_steps_card'),
            darkMode: isDark,
            borderRadius: 18,
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: <Widget>[
                Text(
                  '本轮执行步骤 · 已完成 $liveDoneSteps 步',
                  style: TextStyle(
                    fontSize: 13.5,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
                const SizedBox(height: 6),
                for (final TurnToolStep s in liveStream.toolSteps)
                  Padding(
                    padding: const EdgeInsets.only(bottom: 4),
                    child: Row(
                      children: <Widget>[
                        BfLinearIcon(
                          s.status == 'done'
                              ? BfIconKind.check
                              : BfIconKind.clock,
                          size: 12,
                          color: secondaryFg,
                        ),
                        const SizedBox(width: 5),
                        Expanded(
                          child: Text(
                            '${s.name}'
                            '${s.detail.isNotEmpty ? ' · ${s.detail}' : ''}',
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(fontSize: 12, color: secondaryFg),
                          ),
                        ),
                      ],
                    ),
                  ),
              ],
            ),
          ),
        ],
        const SizedBox(height: 10),
        BfSurfaceCard(
          key: const Key('bot_task_plan_card'),
          darkMode: isDark,
          borderRadius: 18,
          padding: const EdgeInsets.all(14),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: <Widget>[
              Text(
                '正式任务计划 ($doneTasks/$totalTasks)',
                style: TextStyle(
                  fontSize: 14,
                  fontWeight: FontWeight.w700,
                  color: primaryFg,
                ),
              ),
              const SizedBox(height: 8),
              if (displayTasks.isEmpty)
                Text(
                  '暂无正式任务计划',
                  style: TextStyle(fontSize: 12.5, color: secondaryFg),
                )
              else
                for (final PortableTaskItem task in displayTasks)
                  Padding(
                    padding: const EdgeInsets.only(bottom: 8),
                    child: Row(
                      children: <Widget>[
                        BfLinearIcon(
                          task.status == PortableTaskStatus.done
                              ? BfIconKind.check
                              : BfIconKind.clock,
                          size: 15,
                          color: task.status == PortableTaskStatus.done
                              ? BfPalette.emeraldBright
                              : BfPalette.sky,
                        ),
                        const SizedBox(width: 8),
                        Expanded(
                          child: Text(
                            '${task.title} · ${task.status.name}',
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(fontSize: 12.5, color: primaryFg),
                          ),
                        ),
                      ],
                    ),
                  ),
            ],
          ),
        ),
        const SizedBox(height: 10),
        BfSurfaceCard(
          darkMode: isDark,
          borderRadius: 18,
          padding: const EdgeInsets.all(14),
          child: Row(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: <Widget>[
              BfLinearIcon(BfIconKind.activity, size: 16.5, color: primaryFg),
              const SizedBox(width: 10),
              Expanded(
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: <Widget>[
                    Text(
                      '交接摘要',
                      style: TextStyle(
                        fontSize: 13.5,
                        fontWeight: FontWeight.w700,
                        color: primaryFg,
                      ),
                    ),
                    const SizedBox(height: 4),
                    Text(
                      current.handoffSummary.isEmpty
                          ? '暂无交接记录'
                          : current.handoffSummary,
                      style: TextStyle(fontSize: 12.5, color: secondaryFg),
                    ),
                  ],
                ),
              ),
            ],
          ),
        ),
        if (current.vendorSpec.capExtraDirs) ...<Widget>[
          const SizedBox(height: 10),
          BfSurfaceCard(
            darkMode: isDark,
            borderRadius: 18,
            padding: const EdgeInsets.all(14),
            child: Row(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: <Widget>[
                BfLinearIcon(BfIconKind.folder, size: 16.5, color: primaryFg),
                const SizedBox(width: 10),
                Expanded(
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: <Widget>[
                      Text(
                        '附加工作目录（只读回显）',
                        style: TextStyle(
                          fontSize: 13.5,
                          fontWeight: FontWeight.w700,
                          color: primaryFg,
                        ),
                      ),
                      const SizedBox(height: 4),
                      Text(
                        current.extraDirs.isEmpty
                            ? '未配置附加工作目录'
                            : current.extraDirs.join('\n'),
                        style: TextStyle(fontSize: 12.5, color: secondaryFg),
                      ),
                    ],
                  ),
                ),
              ],
            ),
          ),
        ],
      ],
    );
  }
}

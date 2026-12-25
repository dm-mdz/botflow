// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/presence_state.dart';
import '../state/todos_tasks_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'plush_avatar.dart';
import 'plush_status_badge.dart';

/// Ultra-clean 3-row mobile project card (`BF-489` mobile declutter):
/// 1. Header: 36pt Lead PlushAvatar + bold Project Name + compact status pill (+ optional amber approval badge)
/// 2. Progress: 1-line active task/stage summary + thin progress bar with `done/total · pct%`
/// 3. Footer (only when `subBots.isNotEmpty`): single horizontal row of compact 24pt sub-Bot avatars (up to 5 + `+N`).
class HomeCompactCard extends ConsumerStatefulWidget {
  const HomeCompactCard({
    super.key,
    required this.proj,
    required this.leadBot,
    required this.subBots,
    required this.onTap,
    this.onTapSubBot,
  });

  final ProjectItem proj;
  final BotItem? leadBot;
  final List<BotItem> subBots;
  final VoidCallback onTap;
  final ValueChanged<BotItem>? onTapSubBot;

  static const int _maxVisibleSubs = 5;

  @override
  ConsumerState<HomeCompactCard> createState() => _HomeCompactCardState();
}

class _HomeCompactCardState extends ConsumerState<HomeCompactCard> {
  bool _rosterExpanded = false;

  void _handleTapSubBot(BotItem sub) {
    if (widget.onTapSubBot != null) {
      widget.onTapSubBot!(sub);
      return;
    }
    final int convId = ref.read(workspaceProvider).resolveDirectConvId(sub);
    ref.read(workspaceProvider.notifier).selectProject(widget.proj.id);
    ref.read(workspaceProvider.notifier).selectBot(sub.id);
    ref.read(chatProvider.notifier).selectConversation(convId);
  }

  @override
  Widget build(BuildContext context) {
    final ProjectItem proj = widget.proj;
    final BotItem? leadBot = widget.leadBot;
    final List<BotItem> subBots = widget.subBots;
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);

    final List<PortableTaskItem> projTasks = ref.watch(
      tasksScheduleProvider.select(
        (TasksScheduleState s) =>
            s.tasks.where((PortableTaskItem t) => t.projId == proj.id).toList(),
      ),
    );
    final int pendingTodos = ref.watch(
      approvalsProvider.select(
        (ApprovalsState s) =>
            s.todos.where((ApprovalTodoItem todo) => todo.projId == proj.id).length,
      ),
    );
    final BotStatusDisplay? leadStatus =
        leadBot != null ? ref.watch(botStatusDisplayProvider(leadBot.id)) : null;
    final bool leadBusy = leadStatus?.isBusy ?? false;
    final bool anySubBusy = subBots.any(
      (BotItem b) => ref.watch(botStatusDisplayProvider(b.id)).isBusy,
    );
    final bool anyBusy = leadBusy || anySubBusy;

    final int doneCount = projTasks
        .where((PortableTaskItem t) => t.status == PortableTaskStatus.done)
        .length;

    final ({int done, int total, int percent, bool fromStages}) progress =
        proj.computeProgress(doneTasks: doneCount, totalTasks: projTasks.length);
    final int progDone = progress.done;
    final int progTotal = progress.total;
    final bool hasDenominator = progTotal > 0;
    final int pct = progress.percent;

    String taskSummary = '当前暂无进行中的任务';
    PortableTaskItem? activeTask;
    for (final PortableTaskItem tk in projTasks) {
      if (tk.status == PortableTaskStatus.inProgress) {
        activeTask = tk;
        break;
      }
    }
    activeTask ??= projTasks.cast<PortableTaskItem?>().firstWhere(
          (PortableTaskItem? tk) => tk?.status == PortableTaskStatus.blocked,
          orElse: () => null,
        );
    activeTask ??= projTasks.cast<PortableTaskItem?>().firstWhere(
          (PortableTaskItem? tk) => tk?.status == PortableTaskStatus.pending,
          orElse: () => null,
        );
    if (activeTask != null && activeTask.title.trim().isNotEmpty) {
      taskSummary = activeTask.title.trim();
    } else if (progress.fromStages) {
      final ProjectStage? curStage = proj.stages
          .cast<ProjectStage?>()
          .firstWhere(
            (ProjectStage? s) => s != null && !s.completed,
            orElse: () => proj.stages.last,
          );
      taskSummary = curStage?.title ?? proj.name;
    } else if (leadBusy) {
      taskSummary = '正在推进当前会话任务';
    } else if (leadBot == null) {
      taskSummary = '尚未配置项目主控';
    }

    final List<BotItem> visibleSubs = _rosterExpanded
        ? subBots
        : subBots.take(HomeCompactCard._maxVisibleSubs).toList();
    final int extraSubs = subBots.length > HomeCompactCard._maxVisibleSubs
        ? subBots.length - HomeCompactCard._maxVisibleSubs
        : 0;
    final Color leadStatusColor = leadStatus != null
        ? plushStatusColor(leadStatus.status, isDark)
        : mutedFg;

    return RepaintBoundary(
      child: BfSurfaceCard(
      key: Key(
        leadBot != null
            ? 'home_compact_card_${leadBot.id}'
            : 'home_compact_empty_${proj.id}',
      ),
      darkMode: isDark,
      borderRadius: 16,
      padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 12),
      borderColor: anyBusy
          ? BfPalette.brandOrange.withValues(alpha: isDark ? 0.45 : 0.36)
          : BfPalette.border(isDark),
      onTap: widget.onTap,
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          // Row 1: Lead 36pt avatar + Project Name (bold primary) + single status pill + optional approval badge
          Row(
            crossAxisAlignment: CrossAxisAlignment.center,
            children: <Widget>[
              if (leadBot != null)
                PlushAvatar(
                  accentColor: Color(leadBot.accentColorValue),
                  label: leadBot.name,
                  avatarJson: leadBot.avatarJson,
                  bot: leadBot,
                  isManager: proj.managerBotId > 0
                      ? leadBot.isProjectDirector(proj)
                      : leadBot.isManager,
                  size: 36,
                )
              else
                Container(
                  width: 36,
                  height: 36,
                  decoration: BoxDecoration(
                    color: BfPalette.cardElevated(isDark),
                    shape: BoxShape.circle,
                  ),
                  alignment: Alignment.center,
                  child: BfLinearIcon(BfIconKind.bot, size: 18, color: mutedFg),
                ),
              const SizedBox(width: 10),
              Expanded(
                child: Text(
                  proj.name,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 15,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
              ),
              const SizedBox(width: 8),
              BfStatusPill(
                label: leadStatus?.status.label ?? '待配置',
                color: leadStatusColor,
                dot: true,
              ),
              if (pendingTodos > 0) ...<Widget>[
                const SizedBox(width: 6),
                BfStatusPill(
                  label: '待审 $pendingTodos',
                  color: BfPalette.amber,
                ),
              ],
            ],
          ),
          const SizedBox(height: 10),

          // Row 2: 1-line active summary + thin progress bar with done/total · pct%
          Text(
            taskSummary,
            maxLines: 1,
            overflow: TextOverflow.ellipsis,
            style: TextStyle(fontSize: 12.5, color: secondaryFg),
          ),
          const SizedBox(height: 6),
          Row(
            children: <Widget>[
              Expanded(
                child: hasDenominator
                    ? BfSegmentedProgressBar.percent(
                        percent: pct,
                        trackColor: BfPalette.cardSubtle(isDark),
                        activeColor:
                            pct >= 100 ? BfPalette.emeraldBright : BfPalette.sky,
                      )
                    : (anyBusy
                        ? BfSegmentedProgressBar.indeterminate(
                            status: 'running',
                            trackColor: BfPalette.cardSubtle(isDark),
                          )
                        : BfSegmentedProgressBar.percent(
                            percent: 0,
                            trackColor: BfPalette.cardSubtle(isDark),
                          )),
              ),
              const SizedBox(width: 8),
              Text(
                hasDenominator
                    ? '$progDone/$progTotal · $pct%'
                    : (anyBusy ? '进行中' : '暂无进度'),
                key: Key('home_compact_progress_${proj.id}'),
                style: TextStyle(
                  fontSize: 11,
                  fontFamily: hasDenominator ? 'monospace' : null,
                  color: secondaryFg,
                ),
              ),
            ],
          ),

          // Row 3: Sleek horizontal row of compact 24pt sub-Bot avatars (up to 5 + +N)
          if (visibleSubs.isNotEmpty) ...<Widget>[
            const SizedBox(height: 6),
            SingleChildScrollView(
              key: Key('home_compact_roster_${proj.id}'),
              scrollDirection: Axis.horizontal,
              padding: const EdgeInsets.fromLTRB(5, 5, 5, 3),
              child: Row(
                mainAxisSize: MainAxisSize.min,
                children: <Widget>[
                  for (int i = 0; i < visibleSubs.length; i++)
                    () {
                      final BotItem sub = visibleSubs[i];
                      final BotStatusDisplay subStatus =
                          ref.watch(botStatusDisplayProvider(sub.id));
                      final bool subWorking =
                          subStatus.status == BotDisplayStatus.busy ||
                              subStatus.status == BotDisplayStatus.thinking;
                      return Padding(
                        padding: EdgeInsets.only(right: i == visibleSubs.length - 1 ? 0 : 8),
                        child: Tooltip(
                          message: '${sub.name} · ${subStatus.status.label}',
                          child: GestureDetector(
                            key: Key('home_compact_sub_${sub.id}'),
                            behavior: HitTestBehavior.opaque,
                            onTap: () => _handleTapSubBot(sub),
                            child: Container(
                              width: 26,
                              height: 26,
                              decoration: BoxDecoration(
                                shape: BoxShape.circle,
                                color: BfPalette.cardElevated(isDark),
                                border: Border.all(
                                  color: BfPalette.card(isDark),
                                  width: 1.5,
                                ),
                              ),
                              alignment: Alignment.center,
                              child: PlushAvatar(
                                accentColor: Color(sub.accentColorValue),
                                label: sub.name,
                                avatarJson: sub.avatarJson,
                                bot: sub,
                                size: 24,
                                showProps: subWorking,
                              ),
                            ),
                          ),
                        ),
                      );
                    }(),
                  if (extraSubs > 0) ...<Widget>[
                    const SizedBox(width: 6),
                    GestureDetector(
                      key: Key('home_compact_more_${proj.id}'),
                      behavior: HitTestBehavior.opaque,
                      onTap: () =>
                          setState(() => _rosterExpanded = !_rosterExpanded),
                      child: Container(
                        height: 24,
                        padding: const EdgeInsets.symmetric(horizontal: 7),
                        decoration: BoxDecoration(
                          color: BfPalette.cardSubtle(isDark),
                          borderRadius: BorderRadius.circular(999),
                        ),
                        alignment: Alignment.center,
                        child: Text(
                          _rosterExpanded ? '收起' : '+$extraSubs',
                          style: TextStyle(
                            fontSize: 10.5,
                            fontWeight: FontWeight.w600,
                            color: secondaryFg,
                          ),
                        ),
                      ),
                    ),
                  ],
                ],
              ),
            ),
          ],
        ],
      ),
    ),
    );
  }
}

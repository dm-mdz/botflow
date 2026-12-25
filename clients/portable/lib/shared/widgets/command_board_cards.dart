// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/presence_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'command_board_dialogs.dart';
import 'desktop_modal_frame.dart';
import 'plush_avatar.dart';
import 'plush_editor_sheet.dart';
import 'plush_status_badge.dart';
import 'portable_icons.dart';

export 'command_board_dialogs.dart';

/// Top 3-KPI neutral summary strip on the central Command Board.
class CommandBoardKpiStrip extends StatelessWidget {
  const CommandBoardKpiStrip({
    super.key,
    required this.stagePct,
    required this.busyBotCount,
    required this.totalBotCount,
    required this.todayTokens,
    required this.pendingTodoCount,
  });

  final int stagePct;
  final int busyBotCount;
  final int totalBotCount;
  final int todayTokens;
  final int pendingTodoCount;

  static String formatTokens(int tokens) {
    if (tokens >= 1000000) {
      return '${(tokens / 1000000).toStringAsFixed(1)}M';
    }
    if (tokens >= 1000) {
      return '${(tokens / 1000).toStringAsFixed(1)}k';
    }
    return '$tokens';
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    return Row(
      key: const Key('command_board_kpi_strip'),
      children: <Widget>[
        Expanded(
          child: _KpiTile(
            isDark: isDark,
            label: '阶段进度',
            value: '$stagePct%',
            iconWidget: const BfLinearIcon(
              BfIconKind.layers,
              size: 13.5,
              color: BfPalette.sky,
            ),
          ),
        ),
        const SizedBox(width: 8),
        Expanded(
          child: _KpiTile(
            isDark: isDark,
            label: 'Bot 在忙',
            value: '$busyBotCount / $totalBotCount',
            iconWidget: const BfLinearIcon(
              BfIconKind.bot,
              size: 13.5,
              color: BfPalette.brandOrange,
            ),
          ),
        ),
        const SizedBox(width: 8),
        Expanded(
          child: _KpiTile(
            isDark: isDark,
            label: '今日 Token',
            value: formatTokens(todayTokens),
            subLabel: pendingTodoCount > 0 ? '待审 $pendingTodoCount' : null,
            iconWidget: const PortableZapIcon(
              size: 13.5,
              color: BfPalette.emeraldBright,
            ),
          ),
        ),
      ],
    );
  }
}

class _KpiTile extends StatelessWidget {
  const _KpiTile({
    required this.isDark,
    required this.label,
    required this.value,
    this.iconWidget,
    this.subLabel,
  });

  final bool isDark;
  final String label;
  final String value;
  final Widget? iconWidget;
  final String? subLabel;

  @override
  Widget build(BuildContext context) {
    return BfSurfaceCard(
      darkMode: isDark,
      borderRadius: 16,
      padding: const EdgeInsets.symmetric(horizontal: 11, vertical: 10),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          Row(
            children: <Widget>[
              if (iconWidget != null) ...<Widget>[
                iconWidget!,
                const SizedBox(width: 4),
              ],
              Expanded(
                child: Text(
                  label,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 11,
                    fontWeight: FontWeight.w500,
                    color: BfPalette.textSecondary(isDark),
                  ),
                ),
              ),
            ],
          ),
          const SizedBox(height: 5),
          Text(
            value,
            style: TextStyle(
              fontSize: 16,
              fontWeight: FontWeight.w800,
              color: BfPalette.textPrimary(isDark),
            ),
          ),
          if (subLabel != null)
            Padding(
              padding: const EdgeInsets.only(top: 2),
              child: Text(
                subLabel!,
                style: const TextStyle(
                  fontSize: 10.5,
                  fontWeight: FontWeight.w600,
                  color: BfPalette.brandOrange,
                ),
              ),
            ),
        ],
      ),
    );
  }
}

/// Plush avatar live activity grid showing every Bot in the active project + `+ 新建 Bot` tile.
class BotActivityGrid extends ConsumerWidget {
  const BotActivityGrid({
    super.key,
    required this.bots,
    required this.onTapBot,
    this.onTapBotSpace,
  });

  final List<BotItem> bots;
  final ValueChanged<BotItem> onTapBot;
  final ValueChanged<BotItem>? onTapBotSpace;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);

    return BfSurfaceCard(
      key: const Key('bot_activity_grid'),
      darkMode: isDark,
      borderRadius: 18,
      padding: const EdgeInsets.all(14),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          Row(
            children: <Widget>[
              Text(
                'Bot 态势网格（${bots.length} 位）',
                style: TextStyle(
                  fontSize: 13.5,
                  fontWeight: FontWeight.w700,
                  color: primaryFg,
                ),
              ),
              const Spacer(),
              TextButton.icon(
                key: const Key('grid_add_bot_btn'),
                onPressed: () => PlushEditorSheet.show(context),
                icon: const BfLinearIcon(
                  BfIconKind.plus,
                  size: 14,
                  color: BfPalette.sky,
                ),
                label: const Text(
                  '新建 Bot',
                  style: TextStyle(color: BfPalette.sky, fontSize: 12.5),
                ),
              ),
            ],
          ),
          const SizedBox(height: 8),
          LayoutBuilder(
            builder: (BuildContext context, BoxConstraints constraints) {
              const double gap = 8.0;
              final int cols = constraints.maxWidth >= 460 ? 4 : 3;
              final double tileWidth =
                  ((constraints.maxWidth - gap * (cols - 1)) / cols)
                      .floorToDouble();
              return Wrap(
                spacing: gap,
                runSpacing: gap,
                children: <Widget>[
                  for (final BotItem bot in bots)
                    _BotActivityGridTile(
                      bot: bot,
                      tileWidth: tileWidth,
                      onTap: () => onTapBot(bot),
                      onLongPress: onTapBotSpace != null
                          ? () => onTapBotSpace!(bot)
                          : null,
                    ),
                ],
              );
            },
          ),
        ],
      ),
    );
  }
}

class _BotActivityGridTile extends ConsumerWidget {
  const _BotActivityGridTile({
    required this.bot,
    required this.tileWidth,
    required this.onTap,
    this.onLongPress,
  });

  final BotItem bot;
  final double tileWidth;
  final VoidCallback onTap;
  final VoidCallback? onLongPress;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final BotStatusDisplay statusInfo = ref.watch(botStatusDisplayProvider(bot.id));
    final Color statusColor = plushStatusColor(statusInfo.status, isDark);

    return RepaintBoundary(
      child: SizedBox(
        width: tileWidth,
        child: InkWell(
          key: Key('bot_grid_tile_${bot.id}'),
          borderRadius: BorderRadius.circular(14),
          onTap: onTap,
          onLongPress: onLongPress,
          child: Container(
            padding: const EdgeInsets.symmetric(
              horizontal: 8,
              vertical: 11,
            ),
            decoration: BoxDecoration(
              color: BfPalette.cardElevated(isDark),
              borderRadius: BorderRadius.circular(14),
              border: Border.all(
                color: statusInfo.isBusy
                    ? BfPalette.sky.withValues(alpha: 0.45)
                    : BfPalette.border(isDark),
              ),
            ),
            child: Column(
              mainAxisAlignment: MainAxisAlignment.center,
              crossAxisAlignment: CrossAxisAlignment.center,
              children: <Widget>[
                PlushAvatar(
                  accentColor: Color(bot.accentColorValue),
                  label: bot.name,
                  avatarJson: bot.avatarJson,
                  bot: bot,
                  size: 52,
                  isBusy: statusInfo.isBusy,
                  isManager: bot.isManager,
                  interactive: false,
                ),
                const SizedBox(height: 6),
                Text(
                  bot.name,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  textAlign: TextAlign.center,
                  style: TextStyle(
                    fontSize: 11.5,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
                const SizedBox(height: 3),
                Row(
                  mainAxisSize: MainAxisSize.min,
                  mainAxisAlignment: MainAxisAlignment.center,
                  children: <Widget>[
                    Container(
                      key: Key('bot_grid_status_dot_${bot.id}'),
                      width: 5,
                      height: 5,
                      decoration: BoxDecoration(
                        color: statusColor,
                        shape: BoxShape.circle,
                      ),
                    ),
                    const SizedBox(width: 4),
                    Flexible(
                      child: Text(
                        statusInfo.status.label,
                        maxLines: 1,
                        overflow: TextOverflow.ellipsis,
                        style: TextStyle(
                          fontSize: 10,
                          color: secondaryFg,
                        ),
                      ),
                    ),
                  ],
                ),
              ],
            ),
          ),
        ),
      ),
    );
  }
}

/// Editable project stage progress card wired to `chat.proj.update(5891)`.
class ProjectStageCard extends ConsumerWidget {
  const ProjectStageCard({
    super.key,
    required this.project,
  });

  final ProjectItem project;

  Future<void> _openEditor(BuildContext context, WidgetRef ref) async {
    final List<ProjectStage>? updated =
        await showBfAdaptiveModal<List<ProjectStage>>(
      context: context,
      maxWidth: 480,
      maxHeightFactor: 0.78,
      builder: (_) => ProjectStageEditorSheet(
        projectName: project.name,
        initialStages: project.stages,
      ),
    );
    if (updated != null) {
      await ref.read(workspaceProvider.notifier).updateProject(
            projId: project.id,
            stages: updated,
          );
    }
  }

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final ({int done, int total, int percent, bool fromStages}) progress =
        project.computeProgress();
    final int total = project.stages.length;
    final double ratio = progress.total == 0
        ? 0.0
        : (progress.done / progress.total).clamp(0.0, 1.0);

    return BfSurfaceCard(
      key: const Key('project_stage_card'),
      darkMode: isDark,
      borderRadius: 18,
      padding: const EdgeInsets.all(14),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          Row(
            children: <Widget>[
              Expanded(
                child: Text(
                  '项目阶段进度 · ${project.name}',
                  style: TextStyle(
                    fontSize: 13.5,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
              ),
              TextButton.icon(
                key: const Key('edit_project_stages_btn'),
                onPressed: () => _openEditor(context, ref),
                icon: const BfLinearIcon(
                  BfIconKind.pencil,
                  size: 13.5,
                  color: BfPalette.sky,
                ),
                label: const Text(
                  '编辑阶段',
                  style: TextStyle(color: BfPalette.sky, fontSize: 12.5),
                ),
              ),
            ],
          ),
          const SizedBox(height: 6),
          BfSegmentedProgressBar(
            ratio: ratio,
            segments: total > 0 ? total.clamp(2, 6) : 5,
            height: 5.5,
            activeColor: ratio >= 1.0 ? BfPalette.emerald : BfPalette.sky,
          ),
          const SizedBox(height: 10),
          Column(
            children: <Widget>[
              for (int i = 0; i < project.stages.length; i++)
                () {
                  final ProjectStage s = project.stages[i];
                  final bool done = s.isCompleted;
                  final bool isCurrent = !done &&
                      project.stages
                          .take(i)
                          .every((ProjectStage prev) => prev.isCompleted);
                  final double stageRatio = s.effectiveTotal > 0 && s.done != null
                      ? (s.effectiveDone / s.effectiveTotal).clamp(0.0, 1.0)
                      : (done ? 1.0 : (isCurrent ? 0.45 : 0.0));
                  final Color barColor = done
                      ? BfPalette.emerald
                      : (isCurrent ? BfPalette.sky : BfPalette.border(isDark));
                  return Padding(
                    padding: EdgeInsets.only(
                      bottom: i == project.stages.length - 1 ? 0 : 8,
                    ),
                    child: InkWell(
                      key: Key('stage_chip_${s.id}'),
                      borderRadius: BorderRadius.circular(12),
                      onTap: () async {
                        final List<ProjectStage> nextStages = project.stages
                            .map(
                              (ProjectStage it) => it.id == s.id
                                  ? it.copyWith(completed: !s.completed)
                                  : it,
                            )
                            .toList();
                        await ref
                            .read(workspaceProvider.notifier)
                            .updateProject(
                              projId: project.id,
                              stages: nextStages,
                            );
                      },
                      child: Container(
                        padding: const EdgeInsets.symmetric(
                          horizontal: 10,
                          vertical: 8,
                        ),
                        decoration: BoxDecoration(
                          color: BfPalette.cardElevated(isDark),
                          borderRadius: BorderRadius.circular(12),
                          border: Border.all(
                            color: s.completed
                                ? BfPalette.emerald.withValues(alpha: 0.35)
                                : BfPalette.border(isDark),
                          ),
                        ),
                        child: Column(
                          crossAxisAlignment: CrossAxisAlignment.start,
                          children: <Widget>[
                            Row(
                              children: <Widget>[
                                Container(
                                  width: 18,
                                  height: 18,
                                  decoration: BoxDecoration(
                                    color: s.completed
                                        ? BfPalette.emerald
                                        : Colors.transparent,
                                    shape: BoxShape.circle,
                                    border: Border.all(
                                      color: s.completed
                                          ? BfPalette.emerald
                                          : BfPalette.textMuted(isDark),
                                      width: 1.5,
                                    ),
                                  ),
                                  alignment: Alignment.center,
                                  child: s.completed
                                      ? const BfLinearIcon(
                                          BfIconKind.check,
                                          size: 11,
                                          color: Color(0xFF052E16),
                                          strokeWidth: 2.3,
                                        )
                                      : Text(
                                          '${i + 1}',
                                          style: TextStyle(
                                            fontSize: 10,
                                            fontWeight: FontWeight.w700,
                                            color: BfPalette.textSecondary(isDark),
                                          ),
                                        ),
                                ),
                                const SizedBox(width: 8),
                                Expanded(
                                  child: Text(
                                    s.title,
                                    maxLines: 1,
                                    overflow: TextOverflow.ellipsis,
                                    style: TextStyle(
                                      fontSize: 12.5,
                                      fontWeight: FontWeight.w600,
                                      color: primaryFg,
                                    ),
                                  ),
                                ),
                                Text(
                                  s.completed
                                      ? '100%'
                                      : (isCurrent ? '进行中' : '待开始'),
                                  style: TextStyle(
                                    fontSize: 11,
                                    fontWeight: FontWeight.w600,
                                    color: s.completed
                                        ? BfPalette.emeraldBright
                                        : (isCurrent
                                            ? BfPalette.sky
                                            : BfPalette.textSecondary(isDark)),
                                  ),
                                ),
                              ],
                            ),
                            const SizedBox(height: 6),
                            BfSegmentedProgressBar.percent(
                              percent: (stageRatio * 100).round().clamp(0, 100),
                              height: 5.0,
                              trackColor: BfPalette.cardSubtle(isDark),
                              activeColor: barColor,
                            ),
                          ],
                        ),
                      ),
                    ),
                  );
                }(),
            ],
          ),
        ],
      ),
    );
  }
}

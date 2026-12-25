// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/presence_state.dart';
import '../../shared/state/todos_tasks_state.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/command_board_cards.dart';
import '../../shared/widgets/home_compact_card.dart';

/// Tab 2 (Default Launch Page) — `PhoneMasterStage` (Decluttered Compact Board):
/// - Single slim summary bar (`home_global_kpi_strip`, ~40pt) with inline tappable
///   approval pill when `pendingApprovals > 0`
/// - Breathable 3-row `HomeCompactCard` project list with mini sub-Bot avatar stack.
class PhoneMasterStage extends ConsumerWidget {
  const PhoneMasterStage({
    super.key,
    required this.onOpenBotChat,
    required this.onOpenGroupChat,
    required this.onOpenBotSpace,
    required this.onSwitchTab,
    this.scrollController,
    this.bottomPadding = 96,
  });

  final ValueChanged<BotItem> onOpenBotChat;
  final ValueChanged<ConversationItem> onOpenGroupChat;
  final ValueChanged<BotItem> onOpenBotSpace;
  final ValueChanged<int> onSwitchTab;
  final ScrollController? scrollController;
  final double bottomPadding;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);

    final WorkspaceState workspace = ref.watch(workspaceProvider);
    final int pendingApprovals = ref.watch(
      approvalsProvider.select((ApprovalsState s) => s.pendingApprovalCount),
    );
    final int todayTokensRaw = ref.watch(
      usageProvider.select((UsageState s) => s.totalTodayTokens),
    );
    final List<ProjectItem> activeProjects = workspace.projects
        .where((ProjectItem p) => !p.archived)
        .toList();
    final List<BotItem> allBots = workspace.bots;
    final int busyCount = ref.watch(
      presenceProvider.select(
        (PresenceState s) =>
            allBots.where((BotItem b) => s.isBotBusy(b.id)).length,
      ),
    );
    final String todayTokens = todayTokensRaw > 0
        ? CommandBoardKpiStrip.formatTokens(todayTokensRaw)
        : '—';
    final String summaryLine =
        '${activeProjects.length} 项目 · $busyCount 运行中 · 今日 $todayTokens';

    return ListView(
      key: const Key('phone_master_stage'),
      controller: scrollController,
      padding: EdgeInsets.fromLTRB(16, 10, 16, bottomPadding),
      children: <Widget>[
        // Slim single-line summary bar (~40pt) with optional inline approval pill
        Container(
          key: const Key('home_global_kpi_strip'),
          constraints: const BoxConstraints(minHeight: 40),
          padding: const EdgeInsets.symmetric(horizontal: 13, vertical: 8),
          decoration: BoxDecoration(
            color: BfPalette.card(isDark),
            borderRadius: BorderRadius.circular(14),
            border: Border.all(color: BfPalette.border(isDark)),
          ),
          child: Row(
            children: <Widget>[
              Container(
                width: 7,
                height: 7,
                decoration: BoxDecoration(
                  color: busyCount > 0
                      ? BfPalette.emeraldBright
                      : BfPalette.textMuted(isDark).withValues(alpha: 0.55),
                  shape: BoxShape.circle,
                ),
              ),
              const SizedBox(width: 8),
              Expanded(
                child: Text(
                  summaryLine,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 12.5,
                    fontWeight: FontWeight.w600,
                    color: secondaryFg,
                  ),
                ),
              ),
              if (pendingApprovals > 0) ...<Widget>[
                const SizedBox(width: 8),
                GestureDetector(
                  key: const Key('master_stage_approval_banner'),
                  behavior: HitTestBehavior.opaque,
                  onTap: () => onSwitchTab(1),
                  child: Container(
                    padding: const EdgeInsets.symmetric(
                      horizontal: 8,
                      vertical: 3,
                    ),
                    decoration: BoxDecoration(
                      color: BfPalette.rose.withValues(alpha: isDark ? 0.22 : 0.12),
                      borderRadius: BorderRadius.circular(999),
                    ),
                    child: Row(
                      mainAxisSize: MainAxisSize.min,
                      children: <Widget>[
                        const BfLinearIcon(
                          BfIconKind.shieldAlert,
                          size: 12,
                          color: BfPalette.rose,
                        ),
                        const SizedBox(width: 4),
                        Text(
                          '待审批 $pendingApprovals',
                          style: const TextStyle(
                            fontSize: 11,
                            fontWeight: FontWeight.w700,
                            color: BfPalette.rose,
                          ),
                        ),
                      ],
                    ),
                  ),
                ),
              ],
            ],
          ),
        ),
        const SizedBox(height: 12),

        // Clean 3-row Compact Project Cards
        if (activeProjects.isEmpty)
          BfSurfaceCard(
            key: const Key('phone_home_empty_card'),
            darkMode: isDark,
            borderRadius: 18,
            padding: const EdgeInsets.all(18),
            child: Column(
              children: <Widget>[
                Text(
                  '暂无进行中的项目',
                  style: TextStyle(
                    fontSize: 15,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
                const SizedBox(height: 8),
                FilledButton.icon(
                  onPressed: () => ProjectEditDialog.show(context),
                  icon: BfLinearIcon(
                    BfIconKind.plus,
                    size: 15,
                    color: BfPalette.ctaFg(isDark),
                  ),
                  label: const Text('新建首个项目'),
                ),
              ],
            ),
          )
        else
          Column(
            key: const Key('phone_home_compact_list'),
            children: <Widget>[
              for (final ProjectItem proj in activeProjects)
                () {
                  final List<BotItem> pBots = workspace.bots
                      .where((BotItem b) => b.projId == proj.id && !b.hidden)
                      .toList();
                  BotItem? lead;
                  for (final BotItem b in pBots) {
                    if (b.id == proj.managerBotId) {
                      lead = b;
                      break;
                    }
                  }
                  lead ??= pBots.cast<BotItem?>().firstWhere(
                        (BotItem? b) => b != null && b.isManager,
                        orElse: () => pBots.isNotEmpty ? pBots.first : null,
                      );
                  final List<BotItem> subs = pBots
                      .where((BotItem b) => lead == null || b.id != lead.id)
                      .toList();
                  return Padding(
                    padding: const EdgeInsets.only(bottom: 10),
                    child: HomeCompactCard(
                      proj: proj,
                      leadBot: lead,
                      subBots: subs,
                      onTap: () {
                        ref
                            .read(workspaceProvider.notifier)
                            .selectProject(proj.id);
                        if (lead != null) {
                          onOpenBotChat(lead);
                        }
                      },
                      onTapSubBot: (BotItem sub) {
                        ref
                            .read(workspaceProvider.notifier)
                            .selectProject(proj.id);
                        onOpenBotChat(sub);
                      },
                    ),
                  );
                }(),
            ],
          ),
      ],
    );
  }
}

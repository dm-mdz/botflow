// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/todos_tasks_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/approval_library_widgets.dart';
import '../../shared/widgets/drawer_subpages.dart';
import 'phone_metrics.dart';

/// Tab 1 — Unified Approvals & Activity Center (`BF-619` Option A):
/// 3 sub-tabs in strict order:
/// 0: `待审批 (sec.todo)`
/// 1: `跨机决策 (task.decision)`
/// 2: `定时任务 (task.schedule)`
class PhoneApprovalActivityTab extends ConsumerStatefulWidget {
  const PhoneApprovalActivityTab({
    super.key,
    required this.onEnterTakeover,
    this.bottomPadding = 88,
  });

  final void Function(ApprovalTodoItem todo) onEnterTakeover;
  final double bottomPadding;

  @override
  ConsumerState<PhoneApprovalActivityTab> createState() =>
      _PhoneApprovalActivityTabState();
}

class _PhoneApprovalActivityTabState
    extends ConsumerState<PhoneApprovalActivityTab> {
  int _subTab = 0;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final ApprovalsState approvals = ref.watch(approvalsProvider);
    final int scheduleCount = ref.watch(
      tasksScheduleProvider.select((TasksScheduleState s) => s.schedules.length),
    );
    final int pendingDecisionsCount = approvals.pendingDecisionCount;

    return Column(
      key: const Key('phone_approval_activity_tab'),
      children: <Widget>[
        Padding(
          padding: const EdgeInsets.fromLTRB(14, 10, 14, 6),
          child: BfPillSegmentedControl<int>(
            key: const Key('approval_subtab_control'),
            selected: _subTab,
            segments: <BfPillSegment<int>>[
              BfPillSegment<int>(
                value: 0,
                label: approvals.todos.isNotEmpty
                    ? '待审批 (${approvals.todos.length})'
                    : '待审批',
                itemKey: const Key('approval_subtab_todos'),
              ),
              BfPillSegment<int>(
                value: 1,
                label: pendingDecisionsCount > 0
                    ? '跨机决策 ($pendingDecisionsCount)'
                    : '跨机决策',
                itemKey: const Key('approval_subtab_decisions'),
              ),
              BfPillSegment<int>(
                value: 2,
                label: scheduleCount > 0
                    ? '定时任务 ($scheduleCount)'
                    : '定时任务',
                itemKey: const Key('approval_subtab_schedules'),
              ),
            ],
            onChanged: (int next) => setState(() => _subTab = next),
          ),
        ),
        Expanded(
          child: switch (_subTab) {
            0 => ApprovalInboxList(
                bottomPadding: widget.bottomPadding,
                onEnterTakeover: widget.onEnterTakeover,
              ),
            1 => _buildDecisionsList(
                context: context,
                approvals: approvals,
                isDark: isDark,
                primaryFg: primaryFg,
                secondaryFg: secondaryFg,
              ),
            _ => SchedulesSubView(
                bottomPadding:
                    isAndroidPortablePlatform() ? widget.bottomPadding : 14,
              ),
          },
        ),
      ],
    );
  }

  Widget _buildDecisionsList({
    required BuildContext context,
    required ApprovalsState approvals,
    required bool isDark,
    required Color primaryFg,
    required Color secondaryFg,
  }) {
    if (approvals.decisions.isEmpty) {
      return ListView(
        key: const Key('approval_decisions_empty'),
        padding: EdgeInsets.fromLTRB(16, 16, 16, widget.bottomPadding + 16),
        children: <Widget>[
          BfSurfaceCard(
            darkMode: isDark,
            borderRadius: 18,
            padding: const EdgeInsets.symmetric(horizontal: 20, vertical: 28),
            child: Column(
              mainAxisSize: MainAxisSize.min,
              children: <Widget>[
                const BfLinearIcon(
                  BfIconKind.check,
                  size: 30,
                  color: BfPalette.emeraldBright,
                ),
                const SizedBox(height: 10),
                Text(
                  '当前没有待拍板的跨机决策',
                  style: TextStyle(
                    fontSize: 14.5,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
                const SizedBox(height: 4),
                Text(
                  '远端电脑发起架构/方案拍板时，会通过实时推送直达此处',
                  textAlign: TextAlign.center,
                  style: TextStyle(fontSize: 12, color: secondaryFg),
                ),
              ],
            ),
          ),
        ],
      );
    }

    return ListView.builder(
      key: const Key('approval_decisions_list'),
      padding: EdgeInsets.fromLTRB(14, 6, 14, widget.bottomPadding + 16),
      itemCount: approvals.decisions.length,
      itemBuilder: (BuildContext context, int idx) {
        final PendingDecisionItem item = approvals.decisions[idx];
        final List<String> options = item.options.isNotEmpty
            ? item.options
            : const <String>['A', 'B'];
        return Padding(
          padding: const EdgeInsets.only(bottom: 10),
          child: BfSurfaceCard(
            key: Key('decision_card_${item.id}'),
            darkMode: isDark,
            borderRadius: 18,
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: <Widget>[
                Row(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: <Widget>[
                    BfStatusPill(
                      key: Key('decision_badge_${item.id}'),
                      label: item.isAnswered ? '已拍板' : '待决策',
                      color: item.isAnswered
                          ? BfPalette.emeraldBright
                          : BfPalette.brandOrange,
                    ),
                    const SizedBox(width: 8),
                    Expanded(
                      child: Text(
                        item.title.trim().isNotEmpty
                            ? item.title.trim()
                            : '待确认决策',
                        key: Key('decision_title_${item.id}'),
                        maxLines: 2,
                        overflow: TextOverflow.ellipsis,
                        style: TextStyle(
                          fontSize: 14,
                          fontWeight: FontWeight.w700,
                          color: primaryFg,
                        ),
                      ),
                    ),
                  ],
                ),
                if (item.prompt.isNotEmpty) ...<Widget>[
                  const SizedBox(height: 6),
                  Text(
                    item.prompt,
                    style: TextStyle(fontSize: 12.5, color: secondaryFg),
                  ),
                ],
                const SizedBox(height: 10),
                if (item.isAnswered)
                  BfStatusPill(
                    label:
                        '已拍板：${item.answeredOption}${item.note.isEmpty ? '' : '（${item.note}）'}',
                    color: BfPalette.emeraldBright,
                    dot: true,
                  )
                else
                  Wrap(
                    spacing: 8,
                    runSpacing: 6,
                    children: <Widget>[
                      for (final String opt in options)
                        OutlinedButton(
                          key: Key('decision_${item.id}_opt_$opt'),
                          onPressed: () async {
                            await ref
                                .read(approvalsProvider.notifier)
                                .answerDecision(
                                  decisionId: item.id,
                                  option: opt,
                                );
                          },
                          child: Text(opt),
                        ),
                    ],
                  ),
              ],
            ),
          ),
        );
      },
    );
  }
}

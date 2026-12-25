import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/cupertino.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/conv_unread_state.dart';
import '../../shared/state/presence_state.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import 'phone_bots_row_widgets.dart';
import 'phone_bots_worker_widgets.dart';
import 'phone_sheets.dart';

/// Tab 0 — Bots & Collapsible Groups Directory:
/// - Clean full-width search capsule (`Key('bots_search_input')`) matching Desktop left sidebar
/// - Collapsible `群聊` group + collapsible custom Bot groups / cross-project tree
/// - Clean Bot rows with isolated `48x48` collapse chevron & `...` hit targets
///   (tapping collapse or `...` never accidentally opens chat; `派生临时分身` lives in `...`).
class PhoneBotsTab extends ConsumerStatefulWidget {
  const PhoneBotsTab({
    super.key,
    required this.onOpenBotChat,
    required this.onOpenGroupChat,
    required this.onOpenBotSpace,
    this.bottomPadding = 112,
  });

  final ValueChanged<BotItem> onOpenBotChat;
  final ValueChanged<ConversationItem> onOpenGroupChat;
  final ValueChanged<BotItem> onOpenBotSpace;
  final double bottomPadding;

  @override
  ConsumerState<PhoneBotsTab> createState() => _PhoneBotsTabState();
}

class _PhoneBotsTabState extends ConsumerState<PhoneBotsTab> {
  final TextEditingController _searchCtrl = TextEditingController();
  final Map<String, bool> _groupExpanded = <String, bool>{};
  final Map<String, bool> _searchExpandedOverrides = <String, bool>{};
  String _query = '';

  @override
  void dispose() {
    _searchCtrl.dispose();
    super.dispose();
  }

  bool _isExpanded(String groupKey, BotsTreeExpandState treeExpand) {
    if (_query.trim().isNotEmpty) {
      return _searchExpandedOverrides[groupKey] ?? true;
    }
    if (groupKey.startsWith('foreman_')) {
      final int id = int.tryParse(groupKey.substring('foreman_'.length)) ?? 0;
      if (id > 0) return treeExpand.isForemanExpanded(id);
    } else if (groupKey.startsWith('proj_')) {
      final int id = int.tryParse(groupKey.substring('proj_'.length)) ?? 0;
      if (id > 0) return treeExpand.isProjectExpanded(id);
    } else if (groupKey.startsWith('group_')) {
      final int id = int.tryParse(groupKey.substring('group_'.length)) ?? 0;
      if (id > 0) return treeExpand.isGroupExpanded(id);
    }
    return _groupExpanded[groupKey] ?? true;
  }

  void _toggleExpanded(String stateKey, bool currentlyOpen) {
    if (_query.trim().isNotEmpty) {
      // B4: During active search, fold toggles are strictly ephemeral and NEVER
      // mutate `botsTreeExpandProvider` or `SecureStorageChannel`.
      setState(() => _searchExpandedOverrides[stateKey] = !currentlyOpen);
      return;
    }
    if (stateKey.startsWith('foreman_')) {
      final int id = int.tryParse(stateKey.substring('foreman_'.length)) ?? 0;
      if (id > 0) {
        unawaited(
          ref.read(botsTreeExpandProvider.notifier).setForemanExpanded(id, !currentlyOpen),
        );
        return;
      }
    } else if (stateKey.startsWith('proj_')) {
      final int id = int.tryParse(stateKey.substring('proj_'.length)) ?? 0;
      if (id > 0) {
        unawaited(
          ref.read(botsTreeExpandProvider.notifier).setProjectExpanded(id, !currentlyOpen),
        );
        return;
      }
    } else if (stateKey.startsWith('group_')) {
      final int id = int.tryParse(stateKey.substring('group_'.length)) ?? 0;
      if (id > 0) {
        unawaited(
          ref.read(botsTreeExpandProvider.notifier).setGroupExpanded(id, !currentlyOpen),
        );
        return;
      }
    }
    setState(() => _groupExpanded[stateKey] = !currentlyOpen);
  }

  void _openGroupManageSheet(BotGroupItem group, bool isDark) {
    showBotGroupManageSheet(context, ref, group);
  }

  void _openBotCrudSheet(BotItem bot, bool isDark, {Rect? anchorRect}) {
    showBotCrudActionSheet(
      context,
      ref,
      bot: bot,
      onOpenBotSpace: widget.onOpenBotSpace,
      onSpawnedWorker: widget.onOpenBotChat,
      onOpenGroupChat: widget.onOpenGroupChat,
      anchorRect: anchorRect,
    );
  }

  Future<void> _handlePullRefresh() async {
    unawaited(HapticFeedback.mediumImpact());
    try {
      await ref.read(primarySessionControllerProvider).refreshBotDirectory();
    } on Object {
      // Non-fatal: settle pull-to-refresh control cleanly without wiping cache.
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);

    final WorkspaceState workspace = ref.watch(workspaceProvider);
    final PresenceState presence = ref.watch(presenceProvider);
    final BotsTreeExpandState treeExpand = ref.watch(botsTreeExpandProvider);
    ref.watch(convUnreadProvider);
    final List<BotItem> allBots = workspace.botsForActiveProject;
    final List<BotItem> retiredWorkers = workspace.retiredWorkersForActiveProject;
    final List<BotGroupItem> groups = workspace.groupsForActiveProject;
    final List<ConversationItem> groupConvs =
        workspace.groupConversationsForActiveProject;
    final String q = _query.trim().toLowerCase();

    bool botMatchesQuery(BotItem b, {bool isDirector = false}) {
      if (q.isEmpty) {
        return true;
      }
      if (b.name.toLowerCase().contains(q)) {
        return true;
      }
      if (isDirector && ('一级项目管理'.contains(q) || '一级管理'.contains(q))) {
        return true;
      }
      if (b.isForeman && ('二级管理'.contains(q) || '工头'.contains(q))) {
        return true;
      }
      return false;
    }

    final List<ConversationItem> filteredGroups = q.isEmpty
        ? groupConvs
        : groupConvs
            .where(
              (ConversationItem c) =>
                  c.title.toLowerCase().contains(q) || '群聊'.contains(q),
            )
            .toList();

    final ProjectBotHierarchy singleHierarchy = ProjectBotHierarchy.build(
      proj: workspace.activeProject,
      projBots: allBots,
      groupWorkersUnderForeman: true,
    );
    final Set<int> knownGroupIds =
        groups.map((BotGroupItem g) => g.id).toSet();
    final List<BotItem> ungroupedBots =
        singleHierarchy.tier3PermanentWorkers.where((BotItem b) {
      if (knownGroupIds.contains(b.groupId)) {
        return false;
      }
      if (q.isEmpty) {
        return true;
      }
      return b.name.toLowerCase().contains(q) || '默认分组'.contains(q);
    }).toList();
    final List<BotItem> matchedDirectTemps =
        singleHierarchy.directTempClones.where((BotItem w) {
      if (q.isEmpty) {
        return true;
      }
      return w.name.toLowerCase().contains(q) || '默认分组'.contains(q);
    }).toList();

    Widget buildWorkerRow(BotItem w) => PhoneEphemeralWorkerRow(
          worker: w,
          isBusy: false,
          onTap: () => widget.onOpenBotChat(w),
          onMore: (Rect? rect) =>
              _openBotCrudSheet(w, isDark, anchorRect: rect),
        );

    List<Widget> buildForemanSubtree(
      BotItem foreman, {
      required List<BotItem> groupWorkers,
      required List<BotItem> directClones,
      required Map<int, List<BotItem>> tempsByParent,
    }) {
      final bool hasChildren = groupWorkers.isNotEmpty || directClones.isNotEmpty;
      final String foremanKey = 'foreman_${foreman.id}';
      final bool foremanOpen = _isExpanded(foremanKey, treeExpand);
      final int busySubCount = <BotItem>[
        ...groupWorkers, ...directClones,
        for (final BotItem w in groupWorkers) ...?tempsByParent[w.id],
      ].where((BotItem b) => presence.isBotBusy(b.id)).length;
      return <Widget>[
        _buildBotRow(
          foreman,
          workspace.resolveDirectConvId(foreman),
          isDark,
          primaryFg,
          secondaryFg,
          isForeman: true,
          busySubCount: busySubCount,
          hasCollapsibleChildren: hasChildren,
          childrenExpanded: foremanOpen,
          onToggleChildren: hasChildren
              ? () => _toggleExpanded(foremanKey, foremanOpen)
              : null,
        ),
        if (hasChildren)
          ClipRect(
            child: AnimatedSize(
              duration: const Duration(milliseconds: 180),
              curve: Curves.easeOutCubic,
              alignment: Alignment.topCenter,
              child: foremanOpen
                  ? Container(
                      key: Key('foreman_children_rail_${foreman.id}'),
                      margin: const EdgeInsets.only(left: 22),
                      padding: const EdgeInsets.only(left: 6),
                      decoration: BoxDecoration(
                        border: Border(
                          left: BorderSide(
                            color: BfPalette.borderSubtle(isDark),
                            width: 1.0,
                          ),
                        ),
                      ),
                      child: Column(
                        children: <Widget>[
                          for (final BotItem sub in groupWorkers) ...<Widget>[
                            _buildBotRow(
                              sub,
                              workspace.resolveDirectConvId(sub),
                              isDark,
                              primaryFg,
                              secondaryFg,
                            ),
                            for (final BotItem tc
                                in tempsByParent[sub.id] ?? const <BotItem>[])
                              buildWorkerRow(tc),
                          ],
                          for (final BotItem fc in directClones)
                            buildWorkerRow(fc),
                        ],
                      ),
                    )
                  : const SizedBox.shrink(),
            ),
          ),
      ];
    }

    final List<Widget> listChildren = <Widget>[
      PhoneBotsSearchBar(
          controller: _searchCtrl,
          query: _query,
          onQueryChanged: (String v) => setState(() {
            _query = v;
            if (v.trim().isEmpty) {
              _searchExpandedOverrides.clear();
            }
          }),
          onClearQuery: () {
            _searchCtrl.clear();
            setState(() {
              _query = '';
              _searchExpandedOverrides.clear();
            });
          },
        ),
        // Cross-project 3-tier tree (项目 -> [置顶叶] 一级项目管理 -> [可折] 工头 -> 岗位/分身/群聊)
        if (workspace.projects.length > 1)
          for (final ProjectItem proj
              in workspace.projects.where((ProjectItem p) => !p.archived))
            () {
              final List<BotItem> projBots = workspace.bots
                  .where((BotItem b) => b.projId == proj.id && !b.hidden)
                  .toList();
              final ProjectBotHierarchy h = ProjectBotHierarchy.build(
                proj: proj,
                projBots: projBots,
                groupWorkersUnderForeman: true,
              );
              final List<ConversationItem> projConvs = workspace.conversations
                  .where(
                    (ConversationItem c) =>
                        c.projId == proj.id && c.isGroup && !c.dissolved,
                  )
                  .toList();
              final bool projMatch =
                  q.isEmpty || proj.name.toLowerCase().contains(q);
              final bool showDirector = h.director != null &&
                  (projMatch || botMatchesQuery(h.director!, isDirector: true));
              final List<Widget> projChildren = <Widget>[];
              if (showDirector) {
                // Slot #1: Tier-1 「一级项目管理」 — ALWAYS pinned top, ALWAYS leaf (0 chevron).
                projChildren.add(
                  _buildBotRow(
                    h.director!,
                    workspace.resolveDirectConvId(h.director!),
                    isDark,
                    primaryFg,
                    secondaryFg,
                    isDirector: true,
                  ),
                );
              }
              // Slot #2: Tier-2 「工头」 — directly below Tier-1, retains expand/collapse.
              for (final BotItem foreman in h.foremen) {
                final bool fMatch =
                    projMatch || botMatchesQuery(foreman);
                final List<BotItem> fWorkers =
                    (h.foremanWorkers[foreman.id] ?? const <BotItem>[])
                        .where(
                          (BotItem w) =>
                              fMatch ||
                              botMatchesQuery(w) ||
                              (h.tempClonesByParentId[w.id] ??
                                      const <BotItem>[])
                                  .any(botMatchesQuery),
                        )
                        .toList();
                final List<BotItem> fClones =
                    (h.foremanTempClones[foreman.id] ?? const <BotItem>[])
                        .where((BotItem w) => fMatch || botMatchesQuery(w))
                        .toList();
                if (!fMatch && fWorkers.isEmpty && fClones.isEmpty) {
                  continue;
                }
                projChildren.addAll(
                  buildForemanSubtree(
                    foreman,
                    groupWorkers: fWorkers,
                    directClones: fClones,
                    tempsByParent: h.tempClonesByParentId,
                  ),
                );
              }
              // Slot #3: Tier-3 permanent workers, direct temp clones & group chats.
              for (final BotItem sub in h.tier3PermanentWorkers) {
                final bool subMatch = projMatch || botMatchesQuery(sub);
                final List<BotItem> subTemps =
                    (h.tempClonesByParentId[sub.id] ?? const <BotItem>[])
                        .where((BotItem w) => subMatch || botMatchesQuery(w))
                        .toList();
                if (!subMatch && subTemps.isEmpty) {
                  continue;
                }
                projChildren.add(
                  _buildBotRow(
                    sub,
                    workspace.resolveDirectConvId(sub),
                    isDark,
                    primaryFg,
                    secondaryFg,
                  ),
                );
                for (final BotItem tc in subTemps) {
                  projChildren.add(buildWorkerRow(tc));
                }
              }
              for (final BotItem tc in h.directTempClones) {
                if (projMatch || botMatchesQuery(tc)) {
                  projChildren.add(buildWorkerRow(tc));
                }
              }
              for (final ConversationItem conv in projConvs) {
                if (projMatch || conv.title.toLowerCase().contains(q)) {
                  projChildren.add(
                    _buildGroupRow(
                      conv,
                      workspace,
                      primaryFg,
                      secondaryFg,
                    ),
                  );
                }
              }
              if (q.isNotEmpty && projChildren.isEmpty) {
                return const SizedBox.shrink();
              }
              return _buildCollapsibleSection(
                groupKey: proj.name,
                sectionKey: 'proj_${proj.id}',
                count: projBots.length,
                isDark: isDark,
                children: projChildren,
              );
            }()
        else ...<Widget>[
          // Single-project pinned Tier-1 (leaf) + Tier-2 Foremen card
          () {
            final List<Widget> topHierarchyRows = <Widget>[];
            if (singleHierarchy.director != null &&
                botMatchesQuery(singleHierarchy.director!, isDirector: true)) {
              topHierarchyRows.add(
                _buildBotRow(
                  singleHierarchy.director!,
                  workspace.resolveDirectConvId(singleHierarchy.director!),
                  isDark,
                  primaryFg,
                  secondaryFg,
                  isDirector: true,
                ),
              );
            }
            for (final BotItem foreman in singleHierarchy.foremen) {
              final bool fMatch = botMatchesQuery(foreman);
              final List<BotItem> fWorkers =
                  (singleHierarchy.foremanWorkers[foreman.id] ??
                          const <BotItem>[])
                      .where(
                        (BotItem w) =>
                            fMatch ||
                            botMatchesQuery(w) ||
                            (singleHierarchy.tempClonesByParentId[w.id] ??
                                    const <BotItem>[])
                                .any(botMatchesQuery),
                      )
                      .toList();
              final List<BotItem> fClones =
                  (singleHierarchy.foremanTempClones[foreman.id] ??
                          const <BotItem>[])
                      .where((BotItem w) => fMatch || botMatchesQuery(w))
                      .toList();
              if (!fMatch && fWorkers.isEmpty && fClones.isEmpty) {
                continue;
              }
              topHierarchyRows.addAll(
                buildForemanSubtree(
                  foreman,
                  groupWorkers: fWorkers,
                  directClones: fClones,
                  tempsByParent: singleHierarchy.tempClonesByParentId,
                ),
              );
            }
            if (topHierarchyRows.isEmpty) {
              return const SizedBox.shrink();
            }
            return Padding(
              padding: const EdgeInsets.only(bottom: 10),
              child: BfSurfaceCard(
                key: const Key('phone_single_proj_hierarchy_card'),
                darkMode: isDark,
                borderRadius: 16,
                padding: const EdgeInsets.symmetric(vertical: 2, horizontal: 2),
                child: Column(children: topHierarchyRows),
              ),
            );
          }(),
          if (filteredGroups.isNotEmpty)
            _buildCollapsibleSection(
              groupKey: '群聊',
              count: filteredGroups.length,
              isDark: isDark,
              children: <Widget>[
                for (final ConversationItem conv in filteredGroups)
                  _buildGroupRow(conv, workspace, primaryFg, secondaryFg),
              ],
            ),
          for (final BotGroupItem group in groups)
            () {
              final List<BotItem> members =
                  singleHierarchy.tier3PermanentWorkers.where((BotItem b) {
                if (b.groupId != group.id) {
                  return false;
                }
                if (q.isEmpty) {
                  return true;
                }
                return b.name.toLowerCase().contains(q) ||
                    group.name.toLowerCase().contains(q);
              }).toList();
              if (members.isEmpty) {
                return const SizedBox.shrink();
              }
              return _buildCollapsibleSection(
                groupKey: group.name,
                sectionKey: 'group_${group.id}',
                count: members.length,
                isDark: isDark,
                onManageGroup: () => _openGroupManageSheet(group, isDark),
                children: <Widget>[
                  for (final BotItem bot in members) ...<Widget>[
                    _buildBotRow(
                      bot,
                      workspace.resolveDirectConvId(bot),
                      isDark,
                      primaryFg,
                      secondaryFg,
                    ),
                    for (final BotItem w
                        in singleHierarchy.tempClonesByParentId[bot.id] ??
                            const <BotItem>[])
                      buildWorkerRow(w),
                  ],
                ],
              );
            }(),
          if (ungroupedBots.isNotEmpty || matchedDirectTemps.isNotEmpty)
            _buildCollapsibleSection(
              groupKey: '默认分组',
              count: ungroupedBots.length + matchedDirectTemps.length,
              isDark: isDark,
              children: <Widget>[
                for (final BotItem bot in ungroupedBots) ...<Widget>[
                  _buildBotRow(
                    bot,
                    workspace.resolveDirectConvId(bot),
                    isDark,
                    primaryFg,
                    secondaryFg,
                  ),
                  for (final BotItem w
                      in singleHierarchy.tempClonesByParentId[bot.id] ??
                          const <BotItem>[])
                    buildWorkerRow(w),
                ],
                for (final BotItem w in matchedDirectTemps) buildWorkerRow(w),
              ],
            ),
        ],
        PhoneRetiredWorkersSection(
          retiredWorkers: retiredWorkers,
          onOpenRetiredChat: widget.onOpenBotChat,
        ),
      ];

    final TargetPlatform platform = Theme.of(context).platform;
    final bool useCupertinoRefresh =
        platform == TargetPlatform.iOS || platform == TargetPlatform.macOS;
    final Widget scrollView = CustomScrollView(
      key: const Key('bots_tab_list'),
      physics: const AlwaysScrollableScrollPhysics(
        parent: BouncingScrollPhysics(),
      ),
      slivers: <Widget>[
        if (useCupertinoRefresh)
          CupertinoSliverRefreshControl(
            key: const Key('phone_bots_cupertino_refresh'),
            onRefresh: _handlePullRefresh,
          ),
        SliverPadding(
          padding: EdgeInsets.fromLTRB(16, 10, 16, widget.bottomPadding),
          sliver: SliverList(
            delegate: SliverChildListDelegate(listChildren),
          ),
        ),
      ],
    );
    if (useCupertinoRefresh) {
      return scrollView;
    }
    return RefreshIndicator(
      key: const Key('phone_bots_material_refresh'),
      onRefresh: _handlePullRefresh,
      child: scrollView,
    );
  }

  Widget _buildCollapsibleSection({
    required String groupKey,
    String? sectionKey,
    required int count,
    required bool isDark,
    required List<Widget> children,
    VoidCallback? onManageGroup,
  }) {
    final String stateKey = sectionKey ?? groupKey;
    final bool isOpen = _isExpanded(stateKey, ref.read(botsTreeExpandProvider));
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    return Padding(
      padding: const EdgeInsets.only(bottom: 10),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          Row(
            children: <Widget>[
              Expanded(
                child: GestureDetector(
                  key: Key('group_header_$groupKey'),
                  behavior: HitTestBehavior.opaque,
                  onTap: () => _toggleExpanded(stateKey, isOpen),
                  child: ConstrainedBox(
                    constraints: const BoxConstraints(minHeight: 48),
                    child: Padding(
                      padding: const EdgeInsets.symmetric(horizontal: 4),
                      child: Row(
                        children: <Widget>[
                          SizedBox(
                            width: 28,
                            height: 48,
                            child: Center(
                              child: AnimatedRotation(
                                duration: const Duration(milliseconds: 160),
                                turns: isOpen ? 0 : -0.25,
                                child: BfLinearIcon(
                                  BfIconKind.chevronDown,
                                  size: 14,
                                  color: secondaryFg,
                                ),
                              ),
                            ),
                          ),
                          const SizedBox(width: 2),
                          Flexible(
                            child: Text(
                              groupKey,
                              maxLines: 1,
                              overflow: TextOverflow.ellipsis,
                              style: TextStyle(
                                fontSize: 12.5,
                                fontWeight: FontWeight.w600,
                                color: secondaryFg,
                              ),
                            ),
                          ),
                          const SizedBox(width: 6),
                          Container(
                            padding: const EdgeInsets.symmetric(
                              horizontal: 6.5,
                              vertical: 1.5,
                            ),
                            decoration: BoxDecoration(
                              color: BfPalette.card(isDark),
                              borderRadius: BorderRadius.circular(999),
                              border: Border.all(
                                color: BfPalette.border(isDark),
                              ),
                            ),
                            child: Text(
                              '$count',
                              style: TextStyle(
                                fontSize: 10.5,
                                color: secondaryFg,
                              ),
                            ),
                          ),
                        ],
                      ),
                    ),
                  ),
                ),
              ),
              if (onManageGroup != null)
                GestureDetector(
                  key: Key('group_more_$groupKey'),
                  behavior: HitTestBehavior.opaque,
                  onTap: onManageGroup,
                  child: ConstrainedBox(
                    constraints: const BoxConstraints(
                      minWidth: 48,
                      minHeight: 48,
                    ),
                    child: Padding(
                      padding: const EdgeInsets.symmetric(horizontal: 6),
                      child: Row(
                        mainAxisSize: MainAxisSize.min,
                        mainAxisAlignment: MainAxisAlignment.end,
                        children: <Widget>[
                          Text(
                            isOpen ? '管理' : '已收起',
                            style: TextStyle(
                              fontSize: 11,
                              color: secondaryFg.withValues(alpha: 0.78),
                            ),
                          ),
                          const SizedBox(width: 4),
                          BfLinearIcon(
                            BfIconKind.more,
                            size: 15,
                            color: secondaryFg.withValues(alpha: 0.78),
                          ),
                        ],
                      ),
                    ),
                  ),
                )
              else if (!isOpen)
                Padding(
                  padding: const EdgeInsets.only(right: 6),
                  child: Text(
                    '已收起',
                    style: TextStyle(
                      fontSize: 10.5,
                      color: secondaryFg.withValues(alpha: 0.72),
                    ),
                  ),
                ),
            ],
          ),
          ClipRect(
            child: AnimatedSize(
              duration: const Duration(milliseconds: 180),
              curve: Curves.easeOutCubic,
              alignment: Alignment.topCenter,
              child: isOpen && children.isNotEmpty
                  ? BfSurfaceCard(
                      darkMode: isDark,
                      borderRadius: 16,
                      padding: const EdgeInsets.symmetric(
                        vertical: 2,
                        horizontal: 2,
                      ),
                      child: Column(children: children),
                    )
                  : const SizedBox.shrink(),
            ),
          ),
        ],
      ),
    );
  }

  Widget _buildGroupRow(
    ConversationItem conv,
    WorkspaceState workspace,
    Color primaryFg,
    Color secondaryFg,
  ) {
    return PhoneGroupConvRow(
      conv: conv,
      workspace: workspace,
      onOpenGroupChat: widget.onOpenGroupChat,
    );
  }

  Widget _buildBotRow(
    BotItem bot,
    int convId,
    bool isDark,
    Color primaryFg,
    Color secondaryFg, {
    bool isDirector = false,
    bool isForeman = false,
    int busySubCount = 0,
    bool hasCollapsibleChildren = false,
    bool childrenExpanded = true,
    VoidCallback? onToggleChildren,
  }) {
    final WorkspaceState ws = ref.read(workspaceProvider);
    final ConversationItem? conv = convId > 0 ? ws.conversationById(convId) : null;
    final bool hasUnread = ref.read(convUnreadProvider).hasUnreadForConv(
      conv,
      activeConvId: ref.read(phoneFullScreenConvIdProvider),
    );
    return PhoneBotDirectoryRow(
      bot: bot, convId: convId, isDirector: isDirector, isForeman: isForeman,
      busySubCount: (isForeman && !isDirector) ? busySubCount : 0, hasUnread: hasUnread,
      hasCollapsibleChildren: hasCollapsibleChildren, childrenExpanded: childrenExpanded,
      onToggleChildren: onToggleChildren,
      onTap: () {
        if (convId > 0) ref.read(convUnreadProvider.notifier).markRead(convId, conv?.lastSeq ?? 0);
        widget.onOpenBotChat(bot);
      },
      onMore: (Rect? rect) => _openBotCrudSheet(bot, isDark, anchorRect: rect),
    );
  }
}

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/bf_top_toast.dart';
import '../../shared/widgets/plush_avatar.dart';

/// Pure 3-tier project Bot partition aligned with `dao 0.2.1` & Desktop Slice 2:
/// - Tier-1 (`director`): pinned slot #1, strict leaf (0 nested children, 0 chevron)
/// - Tier-2 (`foremen`): sits directly below Tier-1, retains expand/collapse children
/// - Tier-3 (`tier3PermanentWorkers` + `directTempClones`): permanent workers & clones.
class ProjectBotHierarchy {
  const ProjectBotHierarchy({
    required this.director,
    required this.foremen,
    required this.foremanWorkers,
    required this.foremanTempClones,
    required this.tier3PermanentWorkers,
    required this.directTempClones,
    required this.tempClonesByParentId,
  });

  final BotItem? director;
  final List<BotItem> foremen;
  final Map<int, List<BotItem>> foremanWorkers;
  final Map<int, List<BotItem>> foremanTempClones;
  final List<BotItem> tier3PermanentWorkers;
  final List<BotItem> directTempClones;
  final Map<int, List<BotItem>> tempClonesByParentId;

  static bool _isChildOf(BotItem worker, BotItem parent) =>
      (worker.parentBotId != null && worker.parentBotId == parent.id) ||
      (parent.botUid.isNotEmpty && worker.parentBotUid == parent.botUid);

  /// Resolves the owning Tier-2 Foreman for a permanent Tier-3 [bot],
  /// matching Desktop `sidebar-tree-drag.ts` / `sidebar-menu-builder.ts` 1:1:
  /// 1. Explicit `bot.parentBotUid` matching a Tier-2 Foreman in the same project
  /// 2. Explicit `bot.parentBotId` matching a Tier-2 Foreman in the same project
  /// 3. Legacy `bot.groupId > 0` matching a Tier-2 Foreman's `groupId`
  /// 4. Otherwise `null` (direct permanent Bot under the project).
  static BotItem? resolveParentForeman(
    BotItem bot,
    Iterable<BotItem> foremen,
  ) {
    final String explicitUid = bot.parentBotUid.trim();
    if (explicitUid.isNotEmpty) {
      for (final BotItem f in foremen) {
        if (f.botUid.trim() == explicitUid) {
          return f;
        }
      }
    }
    if (bot.parentBotId != null && bot.parentBotId! > 0) {
      for (final BotItem f in foremen) {
        if (f.id == bot.parentBotId) {
          return f;
        }
      }
    }
    if (bot.groupId > 0) {
      for (final BotItem f in foremen) {
        if (f.groupId == bot.groupId) {
          return f;
        }
      }
    }
    return null;
  }

  factory ProjectBotHierarchy.build({
    required ProjectItem? proj,
    required List<BotItem> projBots,
    bool groupWorkersUnderForeman = true,
  }) {
    BotItem? director;
    if (proj != null && proj.managerBotId > 0) {
      for (final BotItem b in projBots) {
        if (b.isProjectDirector(proj)) {
          director = b;
          break;
        }
      }
    }
    if (director == null) {
      for (final BotItem b in projBots) {
        if (b.isManager) {
          director = b;
          break;
        }
      }
    }

    final List<BotItem> foremen = <BotItem>[];
    final List<BotItem> otherPermanent = <BotItem>[];
    final List<BotItem> activeTemps = <BotItem>[];

    for (final BotItem b in projBots) {
      if (director != null && b.id == director.id) {
        continue;
      }
      if (b.ephemeral) {
        if (!b.isRetiredWorker) {
          activeTemps.add(b);
        }
        continue;
      }
      if (b.isForeman) {
        foremen.add(b);
      } else {
        otherPermanent.add(b);
      }
    }

    foremen.sort((BotItem a, BotItem b) {
      final int orderCmp = a.sortOrder.compareTo(b.sortOrder);
      return orderCmp != 0 ? orderCmp : a.id.compareTo(b.id);
    });

    final Map<int, List<BotItem>> foremanWorkers = <int, List<BotItem>>{
      for (final BotItem f in foremen) f.id: <BotItem>[],
    };
    final List<BotItem> tier3Permanent = <BotItem>[];

    if (groupWorkersUnderForeman && foremen.isNotEmpty) {
      for (final BotItem w in otherPermanent) {
        final BotItem? ownerForeman = resolveParentForeman(w, foremen);
        if (ownerForeman != null) {
          foremanWorkers[ownerForeman.id]!.add(w);
        } else {
          tier3Permanent.add(w);
        }
      }
    } else {
      tier3Permanent.addAll(otherPermanent);
    }

    final Map<int, List<BotItem>> foremanTemps = <int, List<BotItem>>{
      for (final BotItem f in foremen) f.id: <BotItem>[],
    };
    final Map<int, List<BotItem>> workerTemps = <int, List<BotItem>>{};
    final List<BotItem> directTemps = <BotItem>[];

    for (final BotItem t in activeTemps) {
      bool placed = false;
      for (final BotItem f in foremen) {
        if (_isChildOf(t, f)) {
          foremanTemps[f.id]!.add(t);
          placed = true;
          break;
        }
      }
      if (placed) {
        continue;
      }
      for (final BotItem w in otherPermanent) {
        if (_isChildOf(t, w)) {
          workerTemps.putIfAbsent(w.id, () => <BotItem>[]).add(t);
          placed = true;
          break;
        }
      }
      if (!placed) {
        // Temp clones parented to Tier-1 director (or unmatched) stay in Tier-3
        // so Tier-1 「一级项目管理」 always remains a strict leaf node.
        directTemps.add(t);
      }
    }

    return ProjectBotHierarchy(
      director: director,
      foremen: foremen,
      foremanWorkers: foremanWorkers,
      foremanTempClones: foremanTemps,
      tier3PermanentWorkers: tier3Permanent,
      directTempClones: directTemps,
      tempClonesByParentId: workerTemps,
    );
  }
}

/// Clean full-width Bot/group search capsule matching Desktop left sidebar (`BF-613`).
class PhoneBotsSearchBar extends StatelessWidget {
  const PhoneBotsSearchBar({
    super.key,
    required this.controller,
    required this.query,
    required this.onQueryChanged,
    required this.onClearQuery,
  });

  final TextEditingController controller;
  final String query;
  final ValueChanged<String> onQueryChanged;
  final VoidCallback onClearQuery;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    return Padding(
      padding: const EdgeInsets.only(bottom: 12),
      child: Container(
        height: 40,
        padding: const EdgeInsets.symmetric(horizontal: 13),
        decoration: BoxDecoration(
          color: BfPalette.card(isDark),
          borderRadius: BorderRadius.circular(999),
          border: Border.all(color: BfPalette.border(isDark)),
        ),
        child: Row(
          children: <Widget>[
            BfLinearIcon(BfIconKind.search, size: 14.5, color: secondaryFg),
            const SizedBox(width: 8),
            Expanded(
              child: TextField(
                key: const Key('bots_search_input'),
                controller: controller,
                onChanged: onQueryChanged,
                style: TextStyle(fontSize: 13, color: primaryFg),
                decoration: InputDecoration(
                  filled: false,
                  hintText: '搜索 Bot 或群聊…',
                  hintStyle: TextStyle(fontSize: 13, color: secondaryFg),
                  border: InputBorder.none,
                  enabledBorder: InputBorder.none,
                  focusedBorder: InputBorder.none,
                  isDense: true,
                  contentPadding: EdgeInsets.zero,
                ),
              ),
            ),
            if (query.isNotEmpty)
              GestureDetector(
                onTap: onClearQuery,
                child: BfLinearIcon(
                  BfIconKind.close,
                  size: 14,
                  color: secondaryFg,
                ),
              ),
          ],
        ),
      ),
    );
  }
}

/// Indented active ephemeral worker row rendered beneath its parent Bot (`BF-613`).
class PhoneEphemeralWorkerRow extends ConsumerWidget {
  const PhoneEphemeralWorkerRow({
    super.key,
    required this.worker,
    required this.isBusy,
    required this.onTap,
    this.onMore,
  });

  final BotItem worker;
  final bool isBusy;
  final VoidCallback onTap;
  final ValueChanged<Rect?>? onMore;

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);

    return Padding(
      padding: const EdgeInsets.only(left: 16),
      child: Builder(
        builder: (BuildContext rowCtx) => InkWell(
          key: Key('worker_bot_row_${worker.id}'),
          borderRadius: BorderRadius.circular(12),
          onTap: onTap,
          onLongPress: onMore == null
              ? null
              : () => onMore!(_globalRectOfWorkerContext(rowCtx)),
          child: Padding(
          padding: const EdgeInsets.fromLTRB(8, 5, 2, 5),
          child: Row(
            children: <Widget>[
              Container(
                width: 2,
                height: 20,
                margin: const EdgeInsets.only(right: 8),
                decoration: BoxDecoration(
                  color: BfPalette.brandOrange.withValues(alpha: 0.55),
                  borderRadius: BorderRadius.circular(99),
                ),
              ),
              PlushAvatar(
                accentColor: Color(worker.accentColorValue),
                label: worker.name,
                avatarJson: worker.avatarJson,
                bot: worker,
                isBusy: isBusy,
                size: 26,
              ),
              const SizedBox(width: 9),
              Expanded(
                child: Row(
                  children: <Widget>[
                    Flexible(
                      child: Text(
                        worker.name,
                        maxLines: 1,
                        overflow: TextOverflow.ellipsis,
                        style: TextStyle(
                          fontSize: 12.5,
                          fontWeight: FontWeight.w600,
                          color: primaryFg,
                        ),
                      ),
                    ),
                    const SizedBox(width: 5),
                    Container(
                      padding: const EdgeInsets.symmetric(
                        horizontal: 5,
                        vertical: 1.5,
                      ),
                      decoration: BoxDecoration(
                        color: BfPalette.brandOrange
                            .withValues(alpha: isDark ? 0.18 : 0.11),
                        borderRadius: BorderRadius.circular(5),
                      ),
                      child: const Text(
                        '临时',
                        maxLines: 1,
                        style: TextStyle(
                          fontSize: 10,
                          height: 1.15,
                          fontWeight: FontWeight.w600,
                          color: BfPalette.brandOrange,
                        ),
                      ),
                    ),
                  ],
                ),
              ),
              const SizedBox(width: 4),
              TextButton(
                key: Key('worker_retire_btn_${worker.id}'),
                style: TextButton.styleFrom(
                  padding: const EdgeInsets.symmetric(
                    horizontal: 7,
                    vertical: 4,
                  ),
                  minimumSize: Size.zero,
                  tapTargetSize: MaterialTapTargetSize.shrinkWrap,
                ),
                onPressed: () async {
                  final WorkerOpResult<BotItem> res = await ref
                      .read(workspaceProvider.notifier)
                      .retireWorker(botId: worker.id);
                  if (!context.mounted) {
                    return;
                  }
                  showBfTopToast(
                    context,
                    res.ok
                        ? '已收缩归档 ${worker.name}'
                        : (res.message.isNotEmpty ? res.message : '收缩归档失败'),
                    kind: res.ok ? BfToastKind.success : BfToastKind.error,
                  );
                },
                child: Text(
                  '收缩归档',
                  style: TextStyle(
                    fontSize: 11,
                    fontWeight: FontWeight.w600,
                    color: secondaryFg,
                  ),
                ),
              ),
              if (onMore != null)
                Builder(
                  builder: (BuildContext btnCtx) => GestureDetector(
                    key: Key('bot_more_${worker.id}'),
                    behavior: HitTestBehavior.opaque,
                    onTap: () => onMore!(_globalRectOfWorkerContext(btnCtx)),
                    child: SizedBox(
                      width: 44,
                      height: 44,
                      child: Center(
                        child: BfLinearIcon(
                          BfIconKind.more,
                          size: 14.5,
                          color: secondaryFg.withValues(alpha: 0.72),
                        ),
                      ),
                    ),
                  ),
                ),
            ],
          ),
        ),
      ),
      ),
    );
  }
}

Rect? _globalRectOfWorkerContext(BuildContext ctx) {
  final RenderObject? ro = ctx.findRenderObject();
  if (ro is RenderBox && ro.hasSize) {
    final Offset topLeft = ro.localToGlobal(Offset.zero);
    return topLeft & ro.size;
  }
  return null;
}

/// Collapsible retired temporary workers archive section (`BF-613`).
class PhoneRetiredWorkersSection extends ConsumerStatefulWidget {
  const PhoneRetiredWorkersSection({
    super.key,
    required this.retiredWorkers,
    required this.onOpenRetiredChat,
  });

  final List<BotItem> retiredWorkers;
  final ValueChanged<BotItem> onOpenRetiredChat;

  @override
  ConsumerState<PhoneRetiredWorkersSection> createState() =>
      _PhoneRetiredWorkersSectionState();
}

class _PhoneRetiredWorkersSectionState
    extends ConsumerState<PhoneRetiredWorkersSection> {
  bool _expanded = false;

  @override
  Widget build(BuildContext context) {
    if (widget.retiredWorkers.isEmpty) {
      return const SizedBox.shrink();
    }
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);

    return Padding(
      key: const Key('retired_workers_section'),
      padding: const EdgeInsets.only(top: 4, bottom: 12),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: <Widget>[
          GestureDetector(
            key: const Key('retired_workers_toggle'),
            behavior: HitTestBehavior.opaque,
            onTap: () => setState(() => _expanded = !_expanded),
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
                          turns: _expanded ? 0 : -0.25,
                          child: BfLinearIcon(
                            BfIconKind.chevronDown,
                            size: 14,
                            color: secondaryFg,
                          ),
                        ),
                      ),
                    ),
                    const SizedBox(width: 4),
                    Text(
                      '已收缩临时分身 (${widget.retiredWorkers.length})',
                      style: TextStyle(
                        fontSize: 12.5,
                        fontWeight: FontWeight.w600,
                        color: secondaryFg,
                      ),
                    ),
                  ],
                ),
              ),
            ),
          ),
          ClipRect(
            child: AnimatedSize(
              duration: const Duration(milliseconds: 180),
              curve: Curves.easeOutCubic,
              alignment: Alignment.topCenter,
              child: _expanded
                  ? BfSurfaceCard(
                      darkMode: isDark,
                      borderRadius: 16,
                      padding: const EdgeInsets.symmetric(
                        vertical: 4,
                        horizontal: 2,
                      ),
                      child: Column(
                        children: <Widget>[
                          for (final BotItem worker in widget.retiredWorkers)
                            InkWell(
                              key: Key('retired_worker_row_${worker.id}'),
                              borderRadius: BorderRadius.circular(12),
                              onTap: () => widget.onOpenRetiredChat(worker),
                              child: Padding(
                                padding: const EdgeInsets.symmetric(
                                  horizontal: 10,
                                  vertical: 8,
                                ),
                                child: Row(
                                  children: <Widget>[
                                    Opacity(
                                      opacity: 0.65,
                                      child: PlushAvatar(
                                        accentColor:
                                            Color(worker.accentColorValue),
                                        label: worker.name,
                                        avatarJson: worker.avatarJson,
                                        bot: worker,
                                        size: 36,
                                      ),
                                    ),
                                    const SizedBox(width: 10),
                                    Expanded(
                                      child: Column(
                                        crossAxisAlignment:
                                            CrossAxisAlignment.start,
                                        children: <Widget>[
                                          Text(
                                            worker.name,
                                            maxLines: 1,
                                            overflow: TextOverflow.ellipsis,
                                            style: TextStyle(
                                              fontSize: 13,
                                              fontWeight: FontWeight.w600,
                                              color: primaryFg,
                                            ),
                                          ),
                                          Text(
                                            '已收缩归档 · 点击回看历史',
                                            style: TextStyle(
                                              fontSize: 11.5,
                                              color: secondaryFg,
                                            ),
                                          ),
                                        ],
                                      ),
                                    ),
                                    OutlinedButton(
                                      key: Key('worker_wake_btn_${worker.id}'),
                                      style: OutlinedButton.styleFrom(
                                        padding: const EdgeInsets.symmetric(
                                          horizontal: 10,
                                          vertical: 4,
                                        ),
                                        minimumSize: Size.zero,
                                        tapTargetSize:
                                            MaterialTapTargetSize.shrinkWrap,
                                      ),
                                      onPressed: () async {
                                        final WorkerOpResult<BotItem> res =
                                            await ref
                                                .read(
                                                  workspaceProvider.notifier,
                                                )
                                                .wakeWorker(botId: worker.id);
                                        if (!context.mounted) {
                                          return;
                                        }
                                        showBfTopToast(
                                          context,
                                          res.ok
                                              ? '已重新唤醒 ${worker.name}'
                                              : (res.message.isNotEmpty
                                                  ? res.message
                                                  : '唤醒失败'),
                                          kind: res.ok
                                              ? BfToastKind.success
                                              : BfToastKind.error,
                                        );
                                      },
                                      child: const Text(
                                        '唤醒',
                                        style: TextStyle(fontSize: 11.5),
                                      ),
                                    ),
                                  ],
                                ),
                              ),
                            ),
                        ],
                      ),
                    )
                  : const SizedBox.shrink(),
            ),
          ),
        ],
      ),
    );
  }
}

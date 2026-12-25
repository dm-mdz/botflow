// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/vendors.gen.dart';
import '../state/app_providers.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';
import 'composer_floating_popover.dart';

/// Semantic tone for composer permission trigger & rows (1:1 Desktop `ComposerPermPopover`).
enum ComposerPermTone { safe, auto, risk }

/// Resolved permission presentation metadata for composer toolbar trigger pills.
class ComposerPermVisual {
  const ComposerPermVisual({
    required this.icon,
    required this.tone,
    required this.shortLabel,
  });

  final BfIconKind icon;
  final ComposerPermTone tone;
  final String shortLabel;

  Color iconColor(bool isDark) => switch (tone) {
        ComposerPermTone.risk => BfPalette.amber,
        ComposerPermTone.auto => BfPalette.sky,
        ComposerPermTone.safe => BfPalette.emeraldBright,
      };

  Color labelColor(bool isDark) => switch (tone) {
        ComposerPermTone.risk => BfPalette.amber,
        ComposerPermTone.auto => BfPalette.sky,
        ComposerPermTone.safe => BfPalette.textSecondary(isDark),
      };

  Color triggerBg(bool isDark, {bool open = false}) => switch (tone) {
        ComposerPermTone.risk => BfPalette.amber.withValues(
            alpha: open ? (isDark ? 0.22 : 0.16) : (isDark ? 0.14 : 0.10),
          ),
        ComposerPermTone.auto => open
            ? BfPalette.sky.withValues(alpha: isDark ? 0.18 : 0.12)
            : BfPalette.sky.withValues(alpha: isDark ? 0.10 : 0.07),
        ComposerPermTone.safe =>
          open ? BfPalette.cardSubtle(isDark) : BfPalette.surfaceCard(isDark),
      };

  Color triggerBorder(bool isDark, {bool open = false}) => switch (tone) {
        ComposerPermTone.risk =>
          BfPalette.amber.withValues(alpha: open ? 0.45 : 0.30),
        ComposerPermTone.auto =>
          BfPalette.sky.withValues(alpha: open ? 0.45 : 0.26),
        ComposerPermTone.safe => open
            ? BfPalette.borderStrong(isDark)
            : BfPalette.borderSubtle(isDark),
      };
}

final RegExp _kDevPermDescRe = RegExp(
  r'--dangerously-skip-permissions|独立进程槽|严禁回退|bypass-permissions|skip_perms',
  caseSensitive: false,
);

final RegExp _kHasCjkRe = RegExp(r'[\u4e00-\u9fff]');

const Map<String, String> _kPermModeZhLabels = <String, String>{
  'default': '默认',
  'build': '默认',
  'suggest': '审批确认',
  'review': '审批确认',
  'ask': '审批确认',
  'plan': '仅规划',
  'read-only': '仅规划',
  'readonly': '仅规划',
  'read_only': '仅规划',
  'acceptedits': '自动编辑',
  'accept-edits': '自动编辑',
  'accept_edits': '自动编辑',
  'accept edits': '自动编辑',
  'autoedit': '自动编辑',
  'auto-edit': '自动编辑',
  'auto_edit': '自动编辑',
  'auto edit': '自动编辑',
  'edit': '自动编辑',
  'auto': '自动',
  'turbo': '全自动 (Turbo)',
  'fullauto': '全自动',
  'full-auto': '全自动',
  'full_auto': '全自动',
  'full auto': '全自动',
  'bypasspermissions': '全自动',
  'bypass permissions': '全自动',
  'bypass': '全自动',
  'yolo': '全自动',
  '全自动执行': '全自动',
  'dontask': '免确认执行',
  'dont-ask': '免确认执行',
  'dont_ask': '免确认执行',
};

/// Resolves localized Chinese option title matching Desktop `formatPermModeLabel`
/// and trigger pill vocabulary (`默认` / `自动编辑` / `仅规划` / `自动` / `全自动 (Turbo)`).
String formatComposerPermLabel(
  String rawName,
  String modeId, {
  bool skipPerms = false,
}) {
  final String cleanName = rawName.trim();
  final String cleanId = modeId.trim();
  final String? byName = _kPermModeZhLabels[cleanName.toLowerCase()];
  if (byName != null) {
    return byName;
  }
  if (cleanName.isNotEmpty && _kHasCjkRe.hasMatch(cleanName)) {
    return cleanName;
  }
  final String? byId = _kPermModeZhLabels[cleanId.toLowerCase()];
  if (byId != null) {
    return byId;
  }
  if (skipPerms) {
    return '全自动';
  }
  if (cleanName.isNotEmpty) {
    return cleanName;
  }
  return cleanId.isNotEmpty ? cleanId : '默认';
}

/// Returns true if a permission mode represents high-privilege / bypass execution.
bool isRiskPermMode(String modeId, {bool skipPerms = false}) {
  if (skipPerms) {
    return true;
  }
  final String low = modeId.trim().toLowerCase();
  return low.contains('turbo') ||
      low.contains('fullauto') ||
      low.contains('full_auto') ||
      low.contains('full-auto') ||
      low.contains('bypass') ||
      low.contains('yolo');
}

/// Resolves Desktop-aligned icon, tone, and concise Chinese trigger label for [permMode].
ComposerPermVisual resolveComposerPermVisual(
  String permMode, {
  bool skipPerms = false,
}) {
  final String raw = permMode.trim();
  final String low = raw.toLowerCase();
  final bool risk = isRiskPermMode(low, skipPerms: skipPerms);
  final BfIconKind icon;
  final ComposerPermTone tone;
  final String shortLabel;

  if (low.contains('plan') ||
      low.contains('readonly') ||
      low.contains('read_only') ||
      low.contains('read-only')) {
    icon = BfIconKind.eye;
    tone = ComposerPermTone.safe;
    shortLabel = '仅规划';
  } else if (risk) {
    icon = BfIconKind.shieldAlert;
    tone = ComposerPermTone.risk;
    shortLabel = '全自动';
  } else if (low.contains('edit')) {
    icon = BfIconKind.pencil;
    tone = ComposerPermTone.auto;
    shortLabel = '自动编辑';
  } else if (low == 'auto' ||
      low.contains('auto') ||
      low == 'dontask' ||
      low == 'dont_ask' ||
      low == 'dont-ask') {
    icon = BfIconKind.sparkles;
    tone = ComposerPermTone.auto;
    shortLabel = '自动';
  } else {
    icon = BfIconKind.shield;
    tone = ComposerPermTone.safe;
    shortLabel = (low.isEmpty || low == 'default' || low == 'build')
        ? '默认'
        : raw;
  }

  return ComposerPermVisual(
    icon: icon,
    tone: tone,
    shortLabel: shortLabel,
  );
}

/// Sanitizes internal CLI flag wording from permission mode descriptions (1:1 Desktop
/// `formatPermModeDescription`).
String formatComposerPermDescription(String rawDesc, String modeId) {
  final String clean = rawDesc.trim();
  if (clean.isEmpty) {
    return '';
  }
  if (_kDevPermDescRe.hasMatch(clean)) {
    return '全自动执行文件修改与命令，无需逐次确认（仅限受信项目）';
  }
  return clean;
}

/// Dedicated anchored floating popover for permission modes — 1:1 Desktop
/// `ComposerPermPopover.svelte`.
///
/// Completely separated from model selection:
/// - Always floats directly above the permission trigger (`width = 300pt`, never
///   a bottom sheet on phone or tablet).
/// - Header: `{vendorLabel} 权限档位`.
/// - Single tap immediately dispatches `chat.bot.update(5900)` for `permMode`
///   and dismisses the popover (zero "应用" button).
class ComposerPermPopover extends ConsumerStatefulWidget {
  const ComposerPermPopover({
    super.key,
    required this.bot,
  });

  static const double popoverWidth = 300.0;

  final BotItem bot;

  static Future<bool?> show(
    BuildContext triggerContext, {
    required BotItem bot,
  }) {
    return showComposerFloatingPopover<bool>(
      triggerContext: triggerContext,
      width: popoverWidth,
      maxHeight: 420.0,
      align: ComposerPopoverAlign.right,
      cardKey: const Key('composer_perm_popover_card'),
      barrierLabel: '关闭权限档位浮层',
      builder: (_) => ComposerPermPopover(bot: bot),
    );
  }

  @override
  ConsumerState<ComposerPermPopover> createState() =>
      _ComposerPermPopoverState();
}

class _ComposerPermPopoverState extends ConsumerState<ComposerPermPopover> {
  bool _saving = false;

  static const List<BfIconKind> _kFallbackIcons = <BfIconKind>[
    BfIconKind.eye,
    BfIconKind.shield,
    BfIconKind.pencil,
    BfIconKind.sparkles,
    BfIconKind.shieldAlert,
    BfIconKind.sliders,
  ];

  Map<String, BfIconKind> _buildNonRepeatingIcons(List<VendorPermMode> modes) {
    final Set<BfIconKind> used = <BfIconKind>{};
    final Map<String, BfIconKind> out = <String, BfIconKind>{};
    for (final VendorPermMode mode in modes) {
      BfIconKind icon =
          resolveComposerPermVisual(mode.id, skipPerms: mode.skipPerms).icon;
      if (used.contains(icon)) {
        for (final BfIconKind cand in _kFallbackIcons) {
          if (!used.contains(cand)) {
            icon = cand;
            break;
          }
        }
      }
      used.add(icon);
      out[mode.id] = icon;
    }
    return out;
  }

  Future<void> _selectMode(String modeId) async {
    if (_saving) {
      return;
    }
    setState(() => _saving = true);
    final bool ok = await ref.read(workspaceProvider.notifier).updateBot(
          botId: widget.bot.id,
          permMode: modeId,
        );
    if (!mounted) {
      return;
    }
    setState(() => _saving = false);
    if (ok) {
      if (Navigator.of(context).canPop()) {
        Navigator.of(context).pop(true);
      }
    } else {
      showBfTopToast(context, '切换权限档位失败，已保持原配置', kind: BfToastKind.error);
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final BotItem liveBot =
        ref.watch(workspaceProvider).botById(widget.bot.id) ?? widget.bot;
    final List<VendorSpec> catalogVendors =
        ref.watch(liveCatalogVendorsProvider);
    final VendorSpec vendor = ModelTierSelectionHelper.vendorSpecFor(
      liveBot.vendorId,
      catalogVendors: catalogVendors,
    );
    final String activeId = liveBot.permMode.trim().isNotEmpty
        ? liveBot.permMode
        : vendor.defaultPermMode;
    final Map<String, BfIconKind> icons =
        _buildNonRepeatingIcons(vendor.permModes);

    return SingleChildScrollView(
      key: const Key('composer_perm_popover'),
      padding: const EdgeInsets.all(8),
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Padding(
            padding: const EdgeInsets.fromLTRB(10, 4, 10, 6),
            child: Text(
              '${vendor.label} 权限档位',
              style: TextStyle(
                fontSize: 12,
                fontWeight: FontWeight.w600,
                color: mutedFg,
              ),
            ),
          ),
          for (int i = 0; i < vendor.permModes.length; i++)
            () {
              final VendorPermMode mode = vendor.permModes[i];
              final bool active = mode.id == activeId;
              final bool risky =
                  isRiskPermMode(mode.id, skipPerms: mode.skipPerms);
              final BfIconKind icon = icons[mode.id] ?? BfIconKind.shield;
              final String desc =
                  formatComposerPermDescription(mode.description, mode.id);

              final Color rowBg = risky
                  ? BfPalette.amber.withValues(
                      alpha: active
                          ? (isDark ? 0.16 : 0.10)
                          : (isDark ? 0.10 : 0.06),
                    )
                  : (active
                      ? BfPalette.cardSubtle(isDark)
                      : Colors.transparent);
              final Color rowBorder = risky
                  ? BfPalette.amber.withValues(alpha: active ? 0.45 : 0.28)
                  : (active
                      ? BfPalette.borderStrong(isDark)
                      : Colors.transparent);

              return Padding(
                padding: EdgeInsets.only(
                  bottom: i == vendor.permModes.length - 1 ? 0 : 3,
                ),
                child: Material(
                  color: rowBg,
                  shape: RoundedRectangleBorder(
                    borderRadius: BorderRadius.circular(10),
                    side: BorderSide(color: rowBorder),
                  ),
                  clipBehavior: Clip.antiAlias,
                  child: InkWell(
                    key: Key('perm_popover_opt_${mode.id}'),
                    onTap: _saving ? null : () => _selectMode(mode.id),
                    child: Padding(
                      padding: const EdgeInsets.symmetric(
                        horizontal: 10,
                        vertical: 8,
                      ),
                      child: Row(
                        children: <Widget>[
                          BfLinearIcon(
                            icon,
                            size: 16,
                            color: risky
                                ? BfPalette.amber
                                : (active ? primaryFg : secondaryFg),
                          ),
                          const SizedBox(width: 10),
                          Expanded(
                            child: Column(
                              crossAxisAlignment: CrossAxisAlignment.start,
                              children: <Widget>[
                                Row(
                                  children: <Widget>[
                                    Flexible(
                                      child: Text(
                                        formatComposerPermLabel(
                                          mode.name,
                                          mode.id,
                                          skipPerms: mode.skipPerms,
                                        ),
                                        maxLines: 1,
                                        overflow: TextOverflow.ellipsis,
                                        style: TextStyle(
                                          fontSize: 13.5,
                                          fontWeight: active
                                              ? FontWeight.w600
                                              : FontWeight.w500,
                                          color: primaryFg,
                                        ),
                                      ),
                                    ),
                                    if (mode.id ==
                                        vendor.defaultPermMode) ...<Widget>[
                                      const SizedBox(width: 6),
                                      _PermMiniBadge(
                                        label: '默认',
                                        bg: BfPalette.cardElevated(isDark),
                                        fg: mutedFg,
                                        border: BfPalette.borderSubtle(isDark),
                                      ),
                                    ],
                                    if (risky) ...<Widget>[
                                      const SizedBox(width: 6),
                                      _PermMiniBadge(
                                        label: '高权限',
                                        bg: BfPalette.amber
                                            .withValues(alpha: 0.14),
                                        fg: BfPalette.amber,
                                      ),
                                    ],
                                  ],
                                ),
                                if (desc.isNotEmpty) ...<Widget>[
                                  const SizedBox(height: 2),
                                  Text(
                                    desc,
                                    style: TextStyle(
                                      fontSize: 11.5,
                                      height: 1.35,
                                      color: mutedFg,
                                    ),
                                  ),
                                ],
                              ],
                            ),
                          ),
                          if (active) ...<Widget>[
                            const SizedBox(width: 6),
                            BfLinearIcon(
                              BfIconKind.check,
                              size: 15,
                              color: primaryFg,
                            ),
                          ],
                        ],
                      ),
                    ),
                  ),
                ),
              );
            }(),
        ],
      ),
    );
  }
}

class _PermMiniBadge extends StatelessWidget {
  const _PermMiniBadge({
    required this.label,
    required this.bg,
    required this.fg,
    this.border,
  });

  final String label;
  final Color bg;
  final Color fg;
  final Color? border;

  @override
  Widget build(BuildContext context) {
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 1),
      decoration: BoxDecoration(
        color: bg,
        borderRadius: BorderRadius.circular(999),
        border: border != null ? Border.all(color: border!) : null,
      ),
      child: Text(
        label,
        style: TextStyle(
          fontSize: 10,
          fontWeight: FontWeight.w500,
          color: fg,
        ),
      ),
    );
  }
}

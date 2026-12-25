// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/presence_state.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/bf_top_toast.dart';

/// Opens the dual-mode `更换 Session` bottom sheet for any active Bot
/// (Tier-1 「一级项目管理」 / Tier-2 「工头」 / Tier-3 worker / temp clone):
/// - `交接更换` (`mode='handoff'`): preserve core context via handoff summary + redlines
/// - `干净创建` (`mode='clean'`): discard old context & pinned redlines (D-4 Option A)
/// - When Bot is busy (D-5 Option A): choose `等本轮结束切换` (`forceCancel: false`)
///   vs `立即中断并切换` (`forceCancel: true`).
Future<void> showSessionSwitchSheet(
  BuildContext context,
  WidgetRef ref, {
  required BotItem bot,
}) {
  final bool isDark = BfPalette.isDark(context);
  return showModalBottomSheet<void>(
    context: context,
    isScrollControlled: true,
    backgroundColor: BfPalette.card(isDark),
    shape: const RoundedRectangleBorder(
      borderRadius: BorderRadius.vertical(top: Radius.circular(24)),
    ),
    builder: (BuildContext _) => _SessionSwitchSheetBody(
      bot: bot,
      hostContext: context,
    ),
  );
}

class _SessionSwitchSheetBody extends ConsumerStatefulWidget {
  const _SessionSwitchSheetBody({
    required this.bot,
    required this.hostContext,
  });

  final BotItem bot;
  final BuildContext hostContext;

  @override
  ConsumerState<_SessionSwitchSheetBody> createState() =>
      _SessionSwitchSheetBodyState();
}

class _SessionSwitchSheetBodyState
    extends ConsumerState<_SessionSwitchSheetBody> {
  String _mode = 'handoff';
  bool _forceCancel = false;
  bool _submitting = false;
  String? _errorText;

  Future<void> _submit(bool isBusy) async {
    if (_submitting) {
      return;
    }
    setState(() {
      _submitting = true;
      _errorText = null;
    });
    final bool effectiveForceCancel = isBusy && _forceCancel;
    final SessionSwitchResult res = await ref
        .read(workspaceProvider.notifier)
        .switchBotSession(
          widget.bot.id,
          mode: _mode,
          clearRedlines: _mode == 'clean',
          forceCancel: effectiveForceCancel,
        );
    if (!mounted) {
      return;
    }
    if (!res.ok) {
      setState(() {
        _submitting = false;
        _errorText =
            res.message.isNotEmpty ? res.message : '更换 Session 失败，请稍后重试';
      });
      return;
    }
    Navigator.of(context).pop();
    if (widget.hostContext.mounted) {
      final String msg = res.deferred
          ? '已预约本轮结束后更换「${widget.bot.name}」的 Session'
          : (_mode == 'clean'
              ? '已为「${widget.bot.name}」干净创建新 Session'
              : '已为「${widget.bot.name}」触发交接更换 Session');
      showBfTopToast(widget.hostContext, msg, kind: BfToastKind.success);
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final PresenceState presence = ref.watch(presenceProvider);
    final BotStatusDisplay statusInfo =
        ref.watch(botStatusDisplayProvider(widget.bot.id));
    final bool isBusy =
        presence.isBotBusy(widget.bot.id) || statusInfo.isBusy;

    final String confirmLabel = isBusy && _forceCancel
        ? '立即中断并切换'
        : (_mode == 'clean' ? '干净创建 Session' : '开始交接更换');

    return SafeArea(
      key: Key('session_switch_sheet_${widget.bot.id}'),
      top: false,
      child: ConstrainedBox(
        constraints: BoxConstraints(
          maxHeight: MediaQuery.sizeOf(context).height * 0.86,
        ),
        child: SingleChildScrollView(
          padding: const EdgeInsets.fromLTRB(18, 10, 18, 18),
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
                  BfLinearIcon(BfIconKind.refresh, size: 17, color: primaryFg),
                  const SizedBox(width: 8),
                  Expanded(
                    child: Text(
                      '更换 Session · ${widget.bot.name}',
                      maxLines: 1,
                      overflow: TextOverflow.ellipsis,
                      style: TextStyle(
                        fontSize: 15.5,
                        fontWeight: FontWeight.w700,
                        color: primaryFg,
                      ),
                    ),
                  ),
                ],
              ),
              const SizedBox(height: 4),
              Text(
                '切换底层推理 Session，现有界面聊天记录均完整保留。',
                style: TextStyle(fontSize: 12, color: secondaryFg),
              ),
              const SizedBox(height: 14),
              _ModeOptionCard(
                key: const Key('session_switch_mode_handoff'),
                title: '交接更换',
                badge: '推荐',
                description:
                    '保留核心上下文，复用红线交接换绑全新 0 压缩 Session，聊天记录保留',
                selected: _mode == 'handoff',
                isDark: isDark,
                onTap: () => setState(() => _mode = 'handoff'),
              ),
              const SizedBox(height: 10),
              _ModeOptionCard(
                key: const Key('session_switch_mode_clean'),
                title: '干净创建',
                description:
                    '不交接、清空旧上下文与置顶红线，直接绑定全新空白 Session，聊天记录保留',
                selected: _mode == 'clean',
                isDark: isDark,
                onTap: () => setState(() => _mode = 'clean'),
              ),
              if (isBusy) ...<Widget>[
                const SizedBox(height: 14),
                Container(
                  key: const Key('session_switch_busy_panel'),
                  padding: const EdgeInsets.all(12),
                  decoration: BoxDecoration(
                    color: BfPalette.amber
                        .withValues(alpha: isDark ? 0.14 : 0.08),
                    borderRadius: BorderRadius.circular(14),
                    border: Border.all(
                      color: BfPalette.amber
                          .withValues(alpha: isDark ? 0.40 : 0.32),
                    ),
                  ),
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: <Widget>[
                      Row(
                        children: <Widget>[
                          const BfLinearIcon(
                            BfIconKind.alertCircle,
                            size: 14.5,
                            color: BfPalette.amber,
                          ),
                          const SizedBox(width: 6),
                          Expanded(
                            child: Text(
                              '当前 Bot 正在回复，请选择切换时机',
                              style: TextStyle(
                                fontSize: 12.5,
                                fontWeight: FontWeight.w700,
                                color: primaryFg,
                              ),
                            ),
                          ),
                        ],
                      ),
                      const SizedBox(height: 8),
                      _BusyTimingTile(
                        key: const Key('session_switch_busy_defer'),
                        title: '等本轮结束切换',
                        subtitle: '安全默认 · 当前回复完成后自动换绑新 Session',
                        selected: !_forceCancel,
                        danger: false,
                        isDark: isDark,
                        onTap: () => setState(() => _forceCancel = false),
                      ),
                      const SizedBox(height: 6),
                      _BusyTimingTile(
                        key: const Key('session_switch_busy_force'),
                        title: '立即中断并切换',
                        subtitle: '立刻取消当前活跃轮次并马上切换新 Session',
                        selected: _forceCancel,
                        danger: true,
                        isDark: isDark,
                        onTap: () => setState(() => _forceCancel = true),
                      ),
                    ],
                  ),
                ),
              ],
              if (_errorText != null) ...<Widget>[
                const SizedBox(height: 10),
                Text(
                  _errorText!,
                  key: const Key('session_switch_error_text'),
                  style: const TextStyle(
                    fontSize: 12,
                    color: BfPalette.rose,
                    fontWeight: FontWeight.w600,
                  ),
                ),
              ],
              const SizedBox(height: 16),
              Row(
                children: <Widget>[
                  Expanded(
                    child: OutlinedButton(
                      key: const Key('session_switch_cancel_btn'),
                      onPressed:
                          _submitting ? null : () => Navigator.of(context).pop(),
                      style: OutlinedButton.styleFrom(
                        minimumSize: const Size(0, 44),
                        shape: RoundedRectangleBorder(
                          borderRadius: BorderRadius.circular(12),
                        ),
                      ),
                      child: const Text('取消'),
                    ),
                  ),
                  const SizedBox(width: 10),
                  Expanded(
                    flex: 2,
                    child: FilledButton(
                      key: const Key('session_switch_confirm_btn'),
                      onPressed: _submitting ? null : () => _submit(isBusy),
                      style: FilledButton.styleFrom(
                        minimumSize: const Size(0, 44),
                        backgroundColor: (isBusy && _forceCancel)
                            ? BfPalette.rose
                            : BfPalette.ctaBg(isDark),
                        foregroundColor: (isBusy && _forceCancel)
                            ? Colors.white
                            : BfPalette.ctaFg(isDark),
                        shape: RoundedRectangleBorder(
                          borderRadius: BorderRadius.circular(12),
                        ),
                      ),
                      child: Text(_submitting ? '正在切换…' : confirmLabel),
                    ),
                  ),
                ],
              ),
            ],
          ),
        ),
      ),
    );
  }
}

class _ModeOptionCard extends StatelessWidget {
  const _ModeOptionCard({
    super.key,
    required this.title,
    this.badge,
    required this.description,
    required this.selected,
    required this.isDark,
    required this.onTap,
  });

  final String title;
  final String? badge;
  final String description;
  final bool selected;
  final bool isDark;
  final VoidCallback onTap;

  @override
  Widget build(BuildContext context) {
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color activeColor = BfPalette.sky;
    return InkWell(
      borderRadius: BorderRadius.circular(14),
      onTap: onTap,
      child: Container(
        padding: const EdgeInsets.all(12),
        decoration: BoxDecoration(
          color: selected
              ? activeColor.withValues(alpha: isDark ? 0.16 : 0.08)
              : BfPalette.cardSubtle(isDark),
          borderRadius: BorderRadius.circular(14),
          border: Border.all(
            color: selected ? activeColor : BfPalette.border(isDark),
            width: selected ? 1.5 : 1.0,
          ),
        ),
        child: Row(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: <Widget>[
            Container(
              width: 18,
              height: 18,
              margin: const EdgeInsets.only(top: 1),
              decoration: BoxDecoration(
                shape: BoxShape.circle,
                border: Border.all(
                  color: selected ? activeColor : secondaryFg,
                  width: selected ? 5 : 1.5,
                ),
              ),
            ),
            const SizedBox(width: 10),
            Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  Row(
                    children: <Widget>[
                      Text(
                        title,
                        style: TextStyle(
                          fontSize: 13.5,
                          fontWeight: FontWeight.w700,
                          color: primaryFg,
                        ),
                      ),
                      if (badge != null) ...<Widget>[
                        const SizedBox(width: 6),
                        BfStatusPill(label: badge!, color: activeColor),
                      ],
                    ],
                  ),
                  const SizedBox(height: 3),
                  Text(
                    description,
                    style: TextStyle(
                      fontSize: 12,
                      height: 1.4,
                      color: secondaryFg,
                    ),
                  ),
                ],
              ),
            ),
          ],
        ),
      ),
    );
  }
}

class _BusyTimingTile extends StatelessWidget {
  const _BusyTimingTile({
    super.key,
    required this.title,
    required this.subtitle,
    required this.selected,
    required this.danger,
    required this.isDark,
    required this.onTap,
  });

  final String title;
  final String subtitle;
  final bool selected;
  final bool danger;
  final bool isDark;
  final VoidCallback onTap;

  @override
  Widget build(BuildContext context) {
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color accent = danger ? BfPalette.rose : BfPalette.emeraldBright;
    return InkWell(
      borderRadius: BorderRadius.circular(10),
      onTap: onTap,
      child: Container(
        padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 8),
        decoration: BoxDecoration(
          color: selected
              ? accent.withValues(alpha: isDark ? 0.18 : 0.10)
              : BfPalette.card(isDark),
          borderRadius: BorderRadius.circular(10),
          border: Border.all(
            color: selected ? accent : BfPalette.border(isDark),
          ),
        ),
        child: Row(
          children: <Widget>[
            Container(
              width: 16,
              height: 16,
              decoration: BoxDecoration(
                shape: BoxShape.circle,
                border: Border.all(
                  color: selected ? accent : secondaryFg,
                  width: selected ? 4.5 : 1.4,
                ),
              ),
            ),
            const SizedBox(width: 8),
            Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  Text(
                    title,
                    style: TextStyle(
                      fontSize: 12.5,
                      fontWeight: FontWeight.w600,
                      color: danger && selected ? BfPalette.rose : primaryFg,
                    ),
                  ),
                  Text(
                    subtitle,
                    style: TextStyle(fontSize: 11, color: secondaryFg),
                  ),
                ],
              ),
            ),
          ],
        ),
      ),
    );
  }
}

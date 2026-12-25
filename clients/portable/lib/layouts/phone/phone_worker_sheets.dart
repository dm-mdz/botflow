// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/account_quota_helpers.dart';
import '../../shared/state/app_providers.dart';
import '../../shared/state/cluster_state.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/bf_top_toast.dart';
import '../../shared/widgets/desktop_modal_frame.dart';
import '../../shared/widgets/plush_editor_sheet.dart';

/// One-tap execution device switcher bottom sheet (`BF-614` L-08):
/// - Strictly filters out portable controllers (`!n.isPortableController`).
/// - Greys out offline or missing-harness computers with clear reason.
/// - Forwards `botUid` on `bot.exec_device.switch(6427)`.
/// - When the Bot is busy, asks confirmation (`wait_idle` recommended vs `stop_now`).
class PhoneExecDeviceSheet extends ConsumerStatefulWidget {
  const PhoneExecDeviceSheet({super.key, required this.bot});

  final BotItem bot;

  static Future<void> show(BuildContext context, {required BotItem bot}) {
    final bool isDark = BfPalette.isDark(context);
    return showModalBottomSheet<void>(
      context: context,
      isScrollControlled: true,
      backgroundColor: BfPalette.card(isDark),
      shape: const RoundedRectangleBorder(
        borderRadius: BorderRadius.vertical(top: Radius.circular(24)),
      ),
      builder: (_) => PhoneExecDeviceSheet(bot: bot),
    );
  }

  @override
  ConsumerState<PhoneExecDeviceSheet> createState() =>
      _PhoneExecDeviceSheetState();
}

class _PhoneExecDeviceSheetState extends ConsumerState<PhoneExecDeviceSheet> {
  bool _switching = false;
  String? _errorMsg;

  Future<ExecSwitchMode?> _askBusySwitchMode(String targetName) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    return showBfDesktopDialog<ExecSwitchMode>(
      context: context,
      builder: (BuildContext dlgCtx) {
        return BfDesktopModalFrame(
          key: const Key('exec_device_busy_dialog'),
          title: '该 Bot 正在运行中',
          maxWidth: 420,
          child: Column(
            mainAxisSize: MainAxisSize.min,
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: <Widget>[
              Text(
                '确定要将 ${widget.bot.name} 切换到 $targetName 吗？',
                style: TextStyle(fontSize: 13.5, color: primaryFg, height: 1.45),
              ),
              const SizedBox(height: 16),
              Wrap(
                alignment: WrapAlignment.end,
                spacing: 8,
                runSpacing: 8,
                children: <Widget>[
                  BfModalButton.secondary(
                    label: '取消',
                    onPressed: () => Navigator.of(dlgCtx).pop(),
                  ),
                  BfModalButton.danger(
                    key: const Key('exec_switch_stop_now_btn'),
                    label: '立即停止当前轮次并切换',
                    onPressed: () =>
                        Navigator.of(dlgCtx).pop(ExecSwitchMode.stopNow),
                  ),
                  BfModalButton.primary(
                    key: const Key('exec_switch_wait_idle_btn'),
                    label: '等本轮跑完再切换（推荐）',
                    onPressed: () =>
                        Navigator.of(dlgCtx).pop(ExecSwitchMode.waitIdle),
                  ),
                ],
              ),
            ],
          ),
        );
      },
    );
  }

  Future<void> _switchTo(ClusterNode node) async {
    if (_switching || node.deviceId == widget.bot.execDeviceId) {
      return;
    }
    final bool isBusy = ref.read(presenceProvider).isBotBusy(widget.bot.id);
    ExecSwitchMode mode = ExecSwitchMode.reject;
    if (isBusy) {
      final ExecSwitchMode? picked = await _askBusySwitchMode(node.displayName);
      if (picked == null || !mounted) {
        return;
      }
      mode = picked;
    }

    setState(() {
      _switching = true;
      _errorMsg = null;
    });
    final ExecSwitchResult res =
        await ref.read(clusterProvider.notifier).switchBotExecDevice(
              botId: widget.bot.id,
              botUid: widget.bot.botUid,
              vendorId: widget.bot.vendorId,
              targetDeviceId: node.deviceId,
              currentBindEpoch: widget.bot.bindEpoch,
              expectedBindEpoch: widget.bot.bindEpoch,
              botIsBusy: isBusy,
              mode: mode,
            );
    if (!mounted) {
      return;
    }
    if (res.ok) {
      ref.read(workspaceProvider.notifier).updateBotExecDevice(
            botId: widget.bot.id,
            newDeviceId: node.deviceId,
            newBindEpoch: res.newBindEpoch ?? (widget.bot.bindEpoch + 1),
          );
      Navigator.of(context).pop();
      showBfTopToast(context, res.message, kind: BfToastKind.success);
    } else {
      setState(() {
        _switching = false;
        _errorMsg = res.message;
      });
    }
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final ClusterState cluster = ref.watch(clusterProvider);
    final List<ClusterNode> computers = cluster.nodes
        .where(isNodeHarnessReady)
        .toList();

    return SafeArea(
      key: const Key('phone_exec_device_sheet'),
      top: false,
      child: Padding(
        padding: const EdgeInsets.fromLTRB(18, 12, 18, 18),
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
            Text(
              '切换执行电脑 · ${widget.bot.name}',
              style: TextStyle(
                fontSize: 15.5,
                fontWeight: FontWeight.w700,
                color: primaryFg,
              ),
            ),
            const SizedBox(height: 4),
            Text(
              '引擎需求：${widget.bot.vendorSpec.shortLabel}（仅展示算力电脑，纯控制端不参与执行）',
              style: TextStyle(fontSize: 12, color: secondaryFg),
            ),
            if (_errorMsg != null && _errorMsg!.isNotEmpty) ...<Widget>[
              const SizedBox(height: 8),
              Text(
                _errorMsg!,
                key: const Key('exec_device_switch_error'),
                style: const TextStyle(fontSize: 12, color: BfPalette.rose),
              ),
            ],
            const SizedBox(height: 12),
            if (computers.isEmpty)
              Padding(
                padding: const EdgeInsets.symmetric(vertical: 20),
                child: Text(
                  '暂无可用算力电脑，请先在「设备」页配对主电脑或从电脑',
                  textAlign: TextAlign.center,
                  style: TextStyle(fontSize: 13, color: secondaryFg),
                ),
              )
            else
              ConstrainedBox(
                constraints: const BoxConstraints(maxHeight: 340),
                child: ListView.separated(
                  shrinkWrap: true,
                  itemCount: computers.length,
                  separatorBuilder: (_, __) => const SizedBox(height: 8),
                  itemBuilder: (BuildContext context, int idx) {
                    final ClusterNode node = computers[idx];
                    final bool isCurrent =
                        node.deviceId == widget.bot.execDeviceId;
                    final bool hasHarness =
                        node.hasHarnessEnabled(widget.bot.vendorId);
                    final bool selectable =
                        node.online && hasHarness && !_switching;
                    final String reason = !node.online
                        ? '设备离线'
                        : (!hasHarness
                            ? '未安装 ${widget.bot.vendorSpec.shortLabel} 引擎'
                            : (isCurrent ? '当前执行设备' : '在线可用'));

                    return BfSurfaceCard(
                      key: Key('exec_device_opt_${node.deviceId}'),
                      darkMode: isDark,
                      borderRadius: 14,
                      borderColor: isCurrent
                          ? BfPalette.brandOrange
                          : BfPalette.border(isDark),
                      padding: const EdgeInsets.symmetric(
                        horizontal: 12,
                        vertical: 10,
                      ),
                      onTap: selectable && !isCurrent
                          ? () => _switchTo(node)
                          : null,
                      child: Opacity(
                        opacity: (selectable || isCurrent) ? 1.0 : 0.48,
                        child: Row(
                          children: <Widget>[
                            Icon(
                              bfDeviceFormIcon(
                                displayName: node.displayName,
                                osLabel: node.osLabel,
                                formFactor: node.formFactor.name,
                              ),
                              size: 18,
                              color: isCurrent
                                  ? BfPalette.brandOrange
                                  : primaryFg,
                            ),
                            const SizedBox(width: 10),
                            Expanded(
                              child: Column(
                                crossAxisAlignment: CrossAxisAlignment.start,
                                children: <Widget>[
                                  Text(
                                    node.displayName,
                                    maxLines: 1,
                                    overflow: TextOverflow.ellipsis,
                                    style: TextStyle(
                                      fontSize: 13.5,
                                      fontWeight: FontWeight.w600,
                                      color: primaryFg,
                                    ),
                                  ),
                                  Text(
                                    '${node.osLabel} · $reason',
                                    maxLines: 1,
                                    overflow: TextOverflow.ellipsis,
                                    style: TextStyle(
                                      fontSize: 11.5,
                                      color: secondaryFg,
                                    ),
                                  ),
                                ],
                              ),
                            ),
                            if (isCurrent)
                              const BfStatusPill(
                                label: '当前',
                                color: BfPalette.brandOrange,
                              )
                            else if (selectable)
                              BfLinearIcon(
                                BfIconKind.chevronRight,
                                size: 14,
                                color: secondaryFg,
                              ),
                          ],
                        ),
                      ),
                    );
                  },
                ),
              ),
          ],
        ),
      ),
    );
  }
}

/// Unified Desktop-aligned temporary worker spawn entry (`5934 chat.bot.worker.spawn`):
/// delegates directly to [PlushEditorSheet] in temporary worker preset mode so creating
/// permanent Bots and spawning temporary workers share one cohesive Desktop-aligned form.
class PhoneSpawnWorkerSheet extends StatelessWidget {
  const PhoneSpawnWorkerSheet({
    super.key,
    this.initialParentBot,
    this.onSpawned,
  });

  final BotItem? initialParentBot;
  final ValueChanged<BotItem>? onSpawned;

  static Future<BotItem?> show(
    BuildContext context, {
    BotItem? initialParentBot,
    ValueChanged<BotItem>? onSpawned,
  }) {
    return PlushEditorSheet.show(
      context,
      initialTemporaryWorker: true,
      initialParentBot: initialParentBot,
      onSpawned: onSpawned,
    );
  }

  @override
  Widget build(BuildContext context) {
    return PlushEditorSheet(
      initialTemporaryWorker: true,
      initialParentBot: initialParentBot,
      onSpawned: onSpawned,
    );
  }
}

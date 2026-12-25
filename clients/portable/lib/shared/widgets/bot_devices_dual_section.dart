// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/cluster_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';
import 'desktop_modal_frame.dart';
import 'device_square_card.dart';

export 'device_square_card.dart';

/// Shared execution-device switching flow invoked from `ComposerModelPopover` (`BF-481`).
Future<ExecSwitchResult?> switchBotExecDeviceWithPrompt({
  required BuildContext context,
  required WidgetRef ref,
  required BotItem bot,
  required String vendorId,
  required ClusterNode target,
}) async {
  final bool botIsBusy = ref.read(botStatusDisplayProvider(bot.id)).isBusy;
  ExecSwitchMode mode = ExecSwitchMode.reject;
  if (botIsBusy) {
    final ExecSwitchMode? picked = await showBfDesktopDialog<ExecSwitchMode>(
      context: context,
      builder: (BuildContext dialogContext) => BfDesktopModalFrame(
        key: const Key('busy_exec_switch_dialog'),
        title: '切换「${bot.name}」的工作设备',
        maxWidth: 440,
        actions: <Widget>[
          BfModalButton.secondary(
            label: '取消',
            onPressed: () => Navigator.of(dialogContext).pop(),
          ),
          BfModalButton.secondary(
            key: const Key('busy_switch_stop_now_btn'),
            label: '立即停止并切换',
            onPressed: () =>
                Navigator.of(dialogContext).pop(ExecSwitchMode.stopNow),
          ),
          BfModalButton.primary(
            key: const Key('busy_switch_wait_idle_btn'),
            label: '等本轮跑完再切',
            onPressed: () =>
                Navigator.of(dialogContext).pop(ExecSwitchMode.waitIdle),
          ),
        ],
        child: Text('「${bot.name}」正在运行，切至「${target.displayName}」前请选择处理方式。'),
      ),
    );
    if (picked == null || !context.mounted) {
      return null;
    }
    mode = picked;
  }
  final ExecSwitchResult res =
      await ref.read(clusterProvider.notifier).switchBotExecDevice(
            botId: bot.id,
            vendorId: vendorId,
            targetDeviceId: target.deviceId,
            expectedBindEpoch: bot.bindEpoch,
            currentBindEpoch: bot.bindEpoch,
            botIsBusy: botIsBusy,
            mode: mode,
          );
  if (res.ok && res.newBindEpoch != null) {
    ref.read(workspaceProvider.notifier).updateBotExecDevice(
          botId: bot.id,
          newDeviceId: target.deviceId,
          newBindEpoch: res.newBindEpoch!,
        );
  }
  if (context.mounted) {
    showBfTopToast(
      context,
      res.message,
      kind: res.ok ? BfToastKind.success : BfToastKind.error,
    );
  }
  return res;
}

/// Unified square-card Bot device manager 1:1 aligned with Desktop `BotDevicesTab.svelte`
/// (`BF-482`):
/// - Strictly filters out phone/tablet controllers (`role_tier == 1`).
/// - Unified 2-column square [DeviceSquareCard] grid with top-right managed checkbox
///   (current primary execution computer locked checked).
/// - Bottom smart `远程控制连接` button routes GUI nodes to remote desktop and headless
///   nodes to terminal.
/// - Collapsible `离线设备` disclosure for unbound offline nodes; hides cross-device audit log.
class BotDevicesDualSection extends ConsumerStatefulWidget {
  const BotDevicesDualSection({
    super.key,
    required this.botId,
    this.onOpenRemoteDesktop,
    this.onOpenTerminal,
    this.onConnectDevice,
  });

  final int botId;
  final void Function(ClusterNode targetNode)? onOpenRemoteDesktop;
  final void Function(ClusterNode targetNode)? onOpenTerminal;
  final void Function(ClusterNode targetNode, DeviceConnectMode mode)?
      onConnectDevice;

  @override
  ConsumerState<BotDevicesDualSection> createState() =>
      _BotDevicesDualSectionState();
}

class _BotDevicesDualSectionState extends ConsumerState<BotDevicesDualSection> {
  bool _offlineExpanded = false;
  final Set<String> _savingIds = <String>{};

  Future<void> _handleToggleManaged(
    BotItem bot,
    ClusterNode node,
    bool enabled,
  ) async {
    setState(() => _savingIds.add(node.deviceId));
    final bool ok = await ref.read(clusterProvider.notifier).setManagedDevice(
          botId: bot.id,
          targetDeviceId: node.deviceId,
          enabled: enabled,
        );
    if (!mounted) {
      return;
    }
    setState(() => _savingIds.remove(node.deviceId));
    if (!ok) {
      showBfTopToast(context, '更新授权设备失败，已回滚', kind: BfToastKind.error);
    }
  }

  void _handleConnect(ClusterNode node, DeviceConnectMode mode) {
    if (widget.onConnectDevice != null) {
      widget.onConnectDevice!(node, mode);
      return;
    }
    if (mode == DeviceConnectMode.terminal) {
      if (widget.onOpenTerminal != null) {
        widget.onOpenTerminal!(node);
        return;
      }
      showBfTopToast(context, '已切换到 ${node.displayName} 终端模式', kind: BfToastKind.info);
      return;
    }
    widget.onOpenRemoteDesktop?.call(node);
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final Color sectionBg = BfPalette.cardElevated(isDark);
    final Color borderColor = BfPalette.border(isDark);

    final WorkspaceState workspace = ref.watch(workspaceProvider);
    final ClusterState cluster = ref.watch(clusterProvider);
    final BotItem? bot = workspace.botById(widget.botId);
    if (bot == null) {
      return Center(
        child: Text('未找到对应的 Bot', style: TextStyle(color: secondaryFg)),
      );
    }

    final List<ClusterNode> computers = cluster.computeNodes;
    final Set<String> managedIds = cluster.managedDeviceIdsForBot(bot.id);
    final List<ClusterNode> visibleCards = <ClusterNode>[];
    final List<ClusterNode> offlineUnbound = <ClusterNode>[];
    for (final ClusterNode node in computers) {
      final bool isCurrent = node.deviceId == bot.execDeviceId;
      if (node.online || isCurrent) {
        visibleCards.add(node);
      } else {
        offlineUnbound.add(node);
      }
    }
    final int managedCount = computers
        .where(
          (ClusterNode n) =>
              n.deviceId == bot.execDeviceId || managedIds.contains(n.deviceId),
        )
        .length;

    return ListView(
      key: const Key('bot_devices_dual_section_list'),
      padding: const EdgeInsets.fromLTRB(10, 6, 10, 20),
      children: <Widget>[
        // Header row: 设备 + 已授权 N 台
        Padding(
          padding: const EdgeInsets.fromLTRB(2, 0, 2, 8),
          child: Row(
            children: <Widget>[
              Text(
                '设备',
                style: TextStyle(
                  fontSize: 13,
                  fontWeight: FontWeight.w700,
                  color: primaryFg,
                ),
              ),
              const Spacer(),
              Container(
                padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 2),
                decoration: BoxDecoration(
                  color: BfPalette.card(isDark),
                  borderRadius: BorderRadius.circular(999),
                  border: Border.all(color: borderColor),
                ),
                child: Text(
                  '已授权 $managedCount 台',
                  style: TextStyle(fontSize: 11, color: mutedFg),
                ),
              ),
            ],
          ),
        ),

        if (visibleCards.isEmpty)
          Container(
            padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 24),
            decoration: BoxDecoration(
              color: sectionBg,
              borderRadius: BorderRadius.circular(12),
              border: Border.all(color: borderColor),
            ),
            child: Text(
              '当前暂无在线桌面设备',
              textAlign: TextAlign.center,
              style: TextStyle(fontSize: 12.5, color: secondaryFg),
            ),
          )
        else
          GridView.builder(
            key: const Key('device_square_grid'),
            shrinkWrap: true,
            physics: const NeverScrollableScrollPhysics(),
            itemCount: visibleCards.length,
            gridDelegate: const SliverGridDelegateWithFixedCrossAxisCount(
              crossAxisCount: 2,
              mainAxisSpacing: 8,
              crossAxisSpacing: 8,
              mainAxisExtent: 148,
            ),
            itemBuilder: (BuildContext ctx, int idx) {
              final ClusterNode node = visibleCards[idx];
              final bool isCurrent = node.deviceId == bot.execDeviceId;
              final bool isManaged =
                  isCurrent || managedIds.contains(node.deviceId);
              return DeviceSquareCard(
                node: node,
                managed: isManaged,
                isCurrent: isCurrent,
                saving: _savingIds.contains(node.deviceId),
                onToggleManaged: (bool enabled) =>
                    _handleToggleManaged(bot, node, enabled),
                onConnect: _handleConnect,
              );
            },
          ),

        if (offlineUnbound.isNotEmpty) ...<Widget>[
          const SizedBox(height: 10),
          Container(
            key: const Key('offline_devices_details'),
            padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 8),
            decoration: BoxDecoration(
              color: sectionBg,
              borderRadius: BorderRadius.circular(12),
              border: Border.all(color: borderColor),
            ),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.stretch,
              children: <Widget>[
                InkWell(
                  key: const Key('offline_devices_toggle'),
                  borderRadius: BorderRadius.circular(8),
                  onTap: () =>
                      setState(() => _offlineExpanded = !_offlineExpanded),
                  child: Row(
                    children: <Widget>[
                      AnimatedRotation(
                        duration: const Duration(milliseconds: 140),
                        turns: _offlineExpanded ? 0.25 : 0.0,
                        child: BfLinearIcon(
                          BfIconKind.chevronRight,
                          size: 13,
                          color: secondaryFg,
                        ),
                      ),
                      const SizedBox(width: 5),
                      Text(
                        '离线设备（${offlineUnbound.length}）',
                        style: TextStyle(
                          fontSize: 12,
                          fontWeight: FontWeight.w500,
                          color: secondaryFg,
                        ),
                      ),
                    ],
                  ),
                ),
                if (_offlineExpanded) ...<Widget>[
                  const SizedBox(height: 8),
                  GridView.builder(
                    shrinkWrap: true,
                    physics: const NeverScrollableScrollPhysics(),
                    itemCount: offlineUnbound.length,
                    gridDelegate:
                        const SliverGridDelegateWithFixedCrossAxisCount(
                      crossAxisCount: 2,
                      mainAxisSpacing: 8,
                      crossAxisSpacing: 8,
                      mainAxisExtent: 148,
                    ),
                    itemBuilder: (BuildContext ctx, int idx) {
                      final ClusterNode node = offlineUnbound[idx];
                      final bool isManaged = managedIds.contains(node.deviceId);
                      return DeviceSquareCard(
                        node: node,
                        managed: isManaged,
                        isCurrent: false,
                        saving: _savingIds.contains(node.deviceId),
                        onToggleManaged: (bool enabled) =>
                            _handleToggleManaged(bot, node, enabled),
                        onConnect: _handleConnect,
                      );
                    },
                  ),
                ],
              ],
            ),
          ),
        ],
      ],
    );
  }
}

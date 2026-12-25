import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/cupertino.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../shared/state/app_providers.dart';
import '../../shared/state/cluster_state.dart';
import '../../shared/state/workspace_state.dart';
import '../../shared/theme/bf_ui_primitives.dart';
import '../../shared/widgets/bf_top_toast.dart';
import '../../shared/widgets/enroll_screen.dart';
import 'phone_computer_grid_card.dart';
import 'phone_metrics.dart';
import 'phone_primary_switch_modal.dart';

export 'phone_computer_grid_card.dart';

/// Tab 4 — `设备` / `我的设备` (`ARCH-PHONE-SETTINGS-SPLIT`):
/// Strictly scoped to mirroring Desktop's right-panel「电脑」tab:
/// online cluster computers grid, primary/exec computer status, remote desktop /
/// terminal entry, device details sheet, collapsible offline computers, and
/// read-only portable controllers list.
/// ZERO app settings cards live here (Settings has its own standalone page).
class PhoneMeDevicesTab extends ConsumerStatefulWidget {
  const PhoneMeDevicesTab({
    super.key,
    required this.onOpenSubpage,
    this.onOpenRemoteForNode,
    this.bottomPadding = 96,
  });

  final void Function(String title, Widget body) onOpenSubpage;
  final ValueChanged<ClusterNode>? onOpenRemoteForNode;
  final double bottomPadding;

  @override
  ConsumerState<PhoneMeDevicesTab> createState() => _PhoneMeDevicesTabState();
}

typedef PhoneDevicesTab = PhoneMeDevicesTab;

class _PhoneMeDevicesTabState extends ConsumerState<PhoneMeDevicesTab>
    with WidgetsBindingObserver {
  bool _offlineExpanded = false;

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);
    WidgetsBinding.instance.addPostFrameCallback((_) {
      if (mounted) {
        unawaited(ref.read(clusterProvider.notifier).refreshCluster());
      }
    });
  }

  @override
  void dispose() {
    WidgetsBinding.instance.removeObserver(this);
    super.dispose();
  }

  @override
  void didChangeAppLifecycleState(AppLifecycleState state) {
    if (state == AppLifecycleState.resumed && mounted) {
      unawaited(ref.read(clusterProvider.notifier).refreshCluster());
    }
  }

  Future<void> _handlePullRefresh() async {
    unawaited(HapticFeedback.mediumImpact());
    await ref.read(clusterProvider.notifier).refreshCluster();
  }

  static bool _isHeadless(ClusterNode node) {
    if (node.headless) {
      return true;
    }
    final String lower = node.osLabel.toLowerCase();
    return lower.contains('headless') || lower.contains('no-gui');
  }

  void _connectComputer(BuildContext context, ClusterNode node) {
    if (_isHeadless(node)) {
      showBfTopToast(context, '已切换到 ${node.displayName} 终端模式', kind: BfToastKind.info);
      return;
    }
    if (widget.onOpenRemoteForNode != null) {
      widget.onOpenRemoteForNode!(node);
      return;
    }
    startRemoteDesktopSession(
      ref,
      deviceId: node.deviceId,
      deviceName: node.displayName,
    );
  }

  Future<void> _openPrimarySwitchModal(
    BuildContext context,
    ClusterNode node,
    ClusterState cluster,
  ) async {
    final bool force = !isCurrentPrimaryNodeOnline(cluster);
    final PrimarySwitchResult? res = await PhonePrimarySwitchModal.show(
      context,
      targetNode: node,
      force: force,
    );
    if (res != null && res.ok && context.mounted) {
      showBfTopToast(context, res.message, kind: BfToastKind.success);
    }
  }

  void _showDeviceDetailsSheet(
    BuildContext context,
    ClusterNode node,
    List<BotItem> boundBots,
    ClusterState cluster,
  ) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final bool headless = _isHeadless(node);
    final bool canConnect =
        node.online && (headless || node.allowDesktopTakeover);
    final bool canSetPrimary = canSetNodeAsPrimary(node, cluster);
    final List<String> enabledHarnesses = node.harnessCaps.entries
        .where((MapEntry<String, HarnessCapEntry> e) => e.value.enabled)
        .map((MapEntry<String, HarnessCapEntry> e) =>
            e.value.version.isNotEmpty ? '${e.key} (${e.value.version})' : e.key)
        .toList();

    showModalBottomSheet<void>(
      context: context,
      backgroundColor: BfPalette.card(isDark),
      shape: const RoundedRectangleBorder(
        borderRadius: BorderRadius.vertical(top: Radius.circular(24)),
      ),
      builder: (BuildContext sheetCtx) {
        return SafeArea(
          key: Key('device_detail_sheet_${node.deviceId}'),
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
                Row(
                  children: <Widget>[
                    Container(
                      width: 40,
                      height: 40,
                      decoration: BoxDecoration(
                        color: BfPalette.cardSubtle(isDark),
                        borderRadius: BorderRadius.circular(12),
                      ),
                      alignment: Alignment.center,
                      child: Icon(
                        bfDeviceFormIcon(
                          displayName: node.displayName,
                          osLabel: node.osLabel,
                          formFactor: node.formFactor.wireValue,
                          headless: headless,
                        ),
                        size: 20,
                        color: primaryFg,
                      ),
                    ),
                    const SizedBox(width: 11),
                    Expanded(
                      child: Column(
                        crossAxisAlignment: CrossAxisAlignment.start,
                        children: <Widget>[
                          Text(
                            node.displayName,
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(
                              fontSize: 15.5,
                              fontWeight: FontWeight.w700,
                              color: primaryFg,
                            ),
                          ),
                          Text(
                            '${node.osLabel} · ${node.isPrimary ? '集群主电脑' : '算力执行节点'}',
                            style: TextStyle(fontSize: 12, color: secondaryFg),
                          ),
                        ],
                      ),
                    ),
                    BfStatusPill(
                      label: node.online
                          ? (node.rttMs > 0 ? '${node.rttMs}ms' : '在线')
                          : '离线',
                      color: node.online
                          ? BfPalette.emeraldBright
                          : BfPalette.textMuted(isDark),
                      dot: true,
                    ),
                  ],
                ),
                const SizedBox(height: 14),
                PhoneDeviceDetailMetaRow(
                  label: '设备 ID',
                  value: node.deviceId,
                  primaryFg: primaryFg,
                  secondaryFg: secondaryFg,
                ),
                PhoneDeviceDetailMetaRow(
                  label: '可用引擎',
                  value: enabledHarnesses.isNotEmpty
                      ? enabledHarnesses.join(' · ')
                      : '暂无上报引擎',
                  primaryFg: primaryFg,
                  secondaryFg: secondaryFg,
                ),
                PhoneDeviceDetailMetaRow(
                  label: '当前承载 Bot',
                  value: boundBots.isNotEmpty
                      ? boundBots.map((BotItem b) => b.name).join('、')
                      : '暂无绑定 Bot',
                  primaryFg: primaryFg,
                  secondaryFg: secondaryFg,
                ),
                const SizedBox(height: 14),
                SizedBox(
                  height: 44,
                  child: FilledButton.icon(
                    key: Key('device_detail_connect_btn_${node.deviceId}'),
                    onPressed: canConnect
                        ? () {
                            Navigator.of(sheetCtx).pop();
                            _connectComputer(context, node);
                          }
                        : null,
                    icon: BfLinearIcon(
                      headless ? BfIconKind.terminal : BfIconKind.remoteScreen,
                      size: 16,
                      color: BfPalette.ctaFg(isDark),
                    ),
                    label: Text(
                      headless ? '打开远程终端' : '远程桌面连接',
                    ),
                  ),
                ),
                if (canSetPrimary) ...<Widget>[
                  const SizedBox(height: 8),
                  SizedBox(
                    height: 42,
                    child: OutlinedButton(
                      key: Key('device_detail_set_primary_btn_${node.deviceId}'),
                      onPressed: () {
                        Navigator.of(sheetCtx).pop();
                        _openPrimarySwitchModal(context, node, cluster);
                      },
                      child: const Text('设为主设备'),
                    ),
                  ),
                ],
              ],
            ),
          ),
        );
      },
    );
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final ClusterState cluster = ref.watch(clusterProvider);
    final WorkspaceState workspace = ref.watch(workspaceProvider);

    final List<ClusterNode> computers = cluster.computerNodes;
    final List<ClusterNode> portables = cluster.portableNodes;
    final List<ClusterNode> onlineComputers =
        computers.where((ClusterNode n) => n.online || n.isPrimary).toList();
    final List<ClusterNode> offlineComputers =
        computers.where((ClusterNode n) => !n.online && !n.isPrimary).toList();

    final bool useCupertinoRefresh =
        Theme.of(context).platform == TargetPlatform.iOS ||
            Theme.of(context).platform == TargetPlatform.macOS;
    final double extraCardHeight = isAndroidPortablePlatform()
        ? ((MediaQuery.textScalerOf(context).scale(1.0).clamp(1.0, 2.0) -
                1.0) *
            44.0)
        : 0.0;
    final List<Widget> bodyItems = <Widget>[
      if (cluster.lastRefreshError != null &&
          cluster.lastRefreshError!.trim().isNotEmpty)
        Padding(
          padding: const EdgeInsets.only(bottom: 10),
          child: Container(
            key: const Key('phone_devices_refresh_error_banner'),
            padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 8),
            decoration: BoxDecoration(
              color: BfPalette.amber.withValues(alpha: isDark ? 0.16 : 0.14),
              borderRadius: BorderRadius.circular(12),
              border: Border.all(
                color: BfPalette.amber.withValues(alpha: 0.35),
              ),
            ),
            child: Row(
              children: <Widget>[
                const BfLinearIcon(
                  BfIconKind.alertCircle,
                  size: 15,
                  color: BfPalette.amber,
                ),
                const SizedBox(width: 8),
                Expanded(
                  child: Text(
                    cluster.lastRefreshError!,
                    style: TextStyle(fontSize: 12, color: primaryFg),
                  ),
                ),
                TextButton(
                  key: const Key('phone_devices_refresh_retry_btn'),
                  onPressed: cluster.refreshing ? null : _handlePullRefresh,
                  child: const Text('重试'),
                ),
              ],
            ),
          ),
        ),
        Padding(
          padding: const EdgeInsets.fromLTRB(4, 2, 4, 10),
          child: Row(
            children: <Widget>[
              Text(
                '在线算力电脑（${onlineComputers.length}）',
                style: TextStyle(
                  fontSize: 12.5,
                  fontWeight: FontWeight.w600,
                  color: secondaryFg,
                ),
              ),
              const Spacer(),
              BfGlassPillButton(
                key: const Key('devices_pair_btn'),
                darkMode: isDark,
                onTap: () => widget.onOpenSubpage(
                  '扫码配对与集群入网',
                  const EnrollScreen(),
                ),
                child: Row(
                  mainAxisSize: MainAxisSize.min,
                  children: <Widget>[
                    BfLinearIcon(
                      BfIconKind.qrCode,
                      size: 13.5,
                      color: primaryFg,
                    ),
                    const SizedBox(width: 4),
                    Text(
                      '入网',
                      style: TextStyle(
                        fontSize: 11.5,
                        fontWeight: FontWeight.w600,
                        color: primaryFg,
                      ),
                    ),
                  ],
                ),
              ),
            ],
          ),
        ),

        if (onlineComputers.isEmpty)
          BfSurfaceCard(
            key: const Key('phone_devices_empty_card'),
            darkMode: isDark,
            borderRadius: 16,
            padding: const EdgeInsets.symmetric(horizontal: 16, vertical: 24),
            child: Column(
              children: <Widget>[
                BfLinearIcon(
                  BfIconKind.remoteScreen,
                  size: 28,
                  color: mutedFg,
                ),
                const SizedBox(height: 8),
                Text(
                  '暂无在线算力电脑',
                  style: TextStyle(
                    fontSize: 14,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                  ),
                ),
                const SizedBox(height: 4),
                Text(
                  '请确认主电脑或集群执行机已开启 BotFlow 并保持在线',
                  textAlign: TextAlign.center,
                  style: TextStyle(fontSize: 12, color: secondaryFg),
                ),
              ],
            ),
          )
        else
          GridView.builder(
            key: const Key('phone_devices_grid'),
            shrinkWrap: true,
            physics: const NeverScrollableScrollPhysics(),
            itemCount: onlineComputers.length,
            gridDelegate: SliverGridDelegateWithFixedCrossAxisCount(
              crossAxisCount: 2,
              mainAxisSpacing: 10,
              crossAxisSpacing: 10,
              mainAxisExtent: 194 + extraCardHeight,
            ),
            itemBuilder: (BuildContext ctx, int idx) {
              final ClusterNode node = onlineComputers[idx];
              final List<BotItem> boundBots = workspace.bots
                  .where(
                    (BotItem b) => !b.hidden && b.execDeviceId == node.deviceId,
                  )
                  .toList();
              final bool canSetPrimary = canSetNodeAsPrimary(node, cluster);
              final bool isPendingPrimary =
                  cluster.pendingHandoverTargetId == node.deviceId;
              return PhoneComputerGridCard(
                node: node,
                boundBotsCount: boundBots.length,
                headless: _isHeadless(node),
                canSetPrimary: canSetPrimary,
                isPendingPrimary: isPendingPrimary,
                onTapCard: () =>
                    _showDeviceDetailsSheet(context, node, boundBots, cluster),
                onConnect: () => _connectComputer(context, node),
                onSetPrimary: canSetPrimary
                    ? () => _openPrimarySwitchModal(context, node, cluster)
                    : null,
              );
            },
          ),

        if (offlineComputers.isNotEmpty) ...<Widget>[
          const SizedBox(height: 12),
          BfSurfaceCard(
            key: const Key('phone_devices_offline_section'),
            darkMode: isDark,
            borderRadius: 16,
            padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 10),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.stretch,
              children: <Widget>[
                InkWell(
                  key: const Key('phone_devices_offline_toggle'),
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
                          size: 13.5,
                          color: secondaryFg,
                        ),
                      ),
                      const SizedBox(width: 6),
                      Text(
                        '离线电脑（${offlineComputers.length}）',
                        style: TextStyle(
                          fontSize: 12.5,
                          fontWeight: FontWeight.w600,
                          color: secondaryFg,
                        ),
                      ),
                    ],
                  ),
                ),
                if (_offlineExpanded) ...<Widget>[
                  const SizedBox(height: 10),
                  GridView.builder(
                    shrinkWrap: true,
                    physics: const NeverScrollableScrollPhysics(),
                    itemCount: offlineComputers.length,
                    gridDelegate: SliverGridDelegateWithFixedCrossAxisCount(
                      crossAxisCount: 2,
                      mainAxisSpacing: 8,
                      crossAxisSpacing: 8,
                      mainAxisExtent: 174 + extraCardHeight,
                    ),
                    itemBuilder: (BuildContext ctx, int idx) {
                      final ClusterNode node = offlineComputers[idx];
                      final List<BotItem> boundBots = workspace.bots
                          .where(
                            (BotItem b) =>
                                !b.hidden && b.execDeviceId == node.deviceId,
                          )
                          .toList();
                      return PhoneComputerGridCard(
                        node: node,
                        boundBotsCount: boundBots.length,
                        headless: _isHeadless(node),
                        canSetPrimary: false,
                        isPendingPrimary: false,
                        onTapCard: () => _showDeviceDetailsSheet(
                          context,
                          node,
                          boundBots,
                          cluster,
                        ),
                        onConnect: () => _connectComputer(context, node),
                      );
                    },
                  ),
                ],
              ],
            ),
          ),
        ],

        if (portables.isNotEmpty) ...<Widget>[
          const SizedBox(height: 14),
          Padding(
            padding: const EdgeInsets.fromLTRB(4, 2, 4, 6),
            child: Text(
              '已接入便携控制端（仅控制，共 ${portables.length} 台）',
              style: TextStyle(
                fontSize: 11.5,
                fontWeight: FontWeight.w600,
                color: secondaryFg,
              ),
            ),
          ),
          BfSurfaceCard(
            key: const Key('phone_devices_portables_card'),
            darkMode: isDark,
            borderRadius: 16,
            padding: const EdgeInsets.symmetric(vertical: 4),
            child: Column(
              children: <Widget>[
                for (final ClusterNode node in portables)
                  ListTile(
                    dense: true,
                    leading: Icon(
                      node.formFactor.wireValue == 'tablet'
                          ? Icons.tablet_mac_outlined
                          : Icons.phone_iphone_outlined,
                      size: 18,
                      color: secondaryFg,
                    ),
                    title: Text(
                      node.displayName,
                      style: TextStyle(
                        fontSize: 13,
                        fontWeight: FontWeight.w600,
                        color: primaryFg,
                      ),
                    ),
                    subtitle: Text(
                      '${node.osLabel} · 便携控制端',
                      style: TextStyle(fontSize: 11.5, color: secondaryFg),
                    ),
                    trailing: BfStatusPill(
                      label: node.online ? '在线' : '离线',
                      color: node.online ? BfPalette.emeraldBright : mutedFg,
                      dot: true,
                    ),
                  ),
              ],
            ),
          ),
        ],
    ];

    final CustomScrollView scrollView = CustomScrollView(
      key: const Key('phone_me_devices_tab'),
      physics: const AlwaysScrollableScrollPhysics(
        parent: BouncingScrollPhysics(),
      ),
      slivers: <Widget>[
        if (useCupertinoRefresh)
          CupertinoSliverRefreshControl(
            key: const Key('phone_devices_cupertino_refresh'),
            onRefresh: _handlePullRefresh,
          ),
        SliverPadding(
          padding: EdgeInsets.fromLTRB(14, 10, 14, widget.bottomPadding),
          sliver: SliverList(
            delegate: SliverChildListDelegate(bodyItems),
          ),
        ),
      ],
    );

    if (useCupertinoRefresh) {
      return scrollView;
    }
    return RefreshIndicator(
      key: const Key('phone_devices_material_refresh'),
      onRefresh: _handlePullRefresh,
      child: scrollView,
    );
  }
}

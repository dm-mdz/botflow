import 'dart:convert';
import 'dart:typed_data';

import 'package:flutter/foundation.dart'
    show TargetPlatform, defaultTargetPlatform, kIsWeb;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/cluster_state.dart';
import '../state/todos_tasks_state.dart';
import '../state/workspace_state.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';
import 'desktop_modal_frame.dart';

export 'library_explorer_view.dart';

/// Read-only cluster & online computers overview for portable clients (never shows self-promote).
class ClusterDevicesView extends ConsumerWidget {
  const ClusterDevicesView({super.key});

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final ClusterState cluster = ref.watch(clusterProvider);
    final List<ClusterNode> computers = cluster.computerNodes;
    final List<ClusterNode> portables = cluster.portableNodes;

    return ListView(
      padding: const EdgeInsets.all(14),
      children: <Widget>[
        BfSurfaceCard(
          darkMode: isDark,
          borderRadius: 16,
          padding: const EdgeInsets.all(14),
          child: Row(
            children: <Widget>[
              const BfLinearIcon(BfIconKind.devices, size: 20, color: BfPalette.sky),
              const SizedBox(width: 10),
              Expanded(
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: <Widget>[
                    Text(
                      '集群主设备：${cluster.primaryDeviceId}',
                      style: TextStyle(
                        fontSize: 14,
                        fontWeight: FontWeight.w700,
                        color: primaryFg,
                      ),
                    ),
                    const SizedBox(height: 2),
                    Text(
                      '集群版本 #${cluster.clusterEpoch} · 便携控制端（仅远程控制）',
                      style: TextStyle(fontSize: 12, color: secondaryFg),
                    ),
                  ],
                ),
              ),
            ],
          ),
        ),
        const SizedBox(height: 14),
        Text(
          '在线计算电脑（只读环境总览，共 ${computers.length} 台）',
          style: TextStyle(
            fontSize: 12.5,
            fontWeight: FontWeight.w600,
            color: secondaryFg,
          ),
        ),
        const SizedBox(height: 8),
        for (final ClusterNode node in computers)
          Padding(
            padding: const EdgeInsets.only(bottom: 8),
            child: BfSurfaceCard(
              darkMode: isDark,
              borderRadius: 16,
              padding: const EdgeInsets.symmetric(horizontal: 13, vertical: 11),
              child: Row(
                children: <Widget>[
                  Icon(
                    bfDeviceFormIcon(
                      displayName: node.displayName,
                      osLabel: node.osLabel,
                      formFactor: node.formFactor.wireValue,
                      headless: node.headless,
                    ),
                    size: 18,
                    color: primaryFg,
                  ),
                  const SizedBox(width: 10),
                  Expanded(
                    child: Column(
                      crossAxisAlignment: CrossAxisAlignment.start,
                      children: <Widget>[
                        Text(
                          node.displayName,
                          style: TextStyle(
                            fontSize: 13.5,
                            fontWeight: FontWeight.w700,
                            color: primaryFg,
                          ),
                        ),
                        const SizedBox(height: 2),
                        Text(
                          '${node.osLabel} · ${node.online ? '在线 ${node.rttMs}ms' : '离线'} · '
                          '${node.isPrimary ? '核心主设备' : '计算节点'}',
                          style: TextStyle(fontSize: 12, color: secondaryFg),
                        ),
                      ],
                    ),
                  ),
                  BfStatusPill(
                    label: node.online ? '在线' : '离线',
                    color: node.online
                        ? BfPalette.emeraldBright
                        : BfPalette.textMuted(isDark),
                    dot: true,
                  ),
                ],
              ),
            ),
          ),
        const SizedBox(height: 10),
        Text(
          '已接入便携控制端（仅作控制，共 ${portables.length} 台）',
          style: TextStyle(
            fontSize: 12.5,
            fontWeight: FontWeight.w600,
            color: secondaryFg,
          ),
        ),
        const SizedBox(height: 8),
        BfSurfaceCard(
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
                  title: Text(node.displayName),
                  subtitle: Text('${node.osLabel} · 便携控制端'),
                ),
            ],
          ),
        ),
      ],
    );
  }
}

/// Vault metadata manager with deterministic secret controller clearing & buffer zeroization.
class VaultSubView extends ConsumerStatefulWidget {
  const VaultSubView({super.key});

  @override
  ConsumerState<VaultSubView> createState() => _VaultSubViewState();
}

class _VaultSubViewState extends ConsumerState<VaultSubView> {
  final TextEditingController _labelCtrl = TextEditingController();
  final TextEditingController _secretCtrl = TextEditingController();

  @override
  void dispose() {
    _secretCtrl.clear();
    _secretCtrl.dispose();
    _labelCtrl.dispose();
    super.dispose();
  }

  Future<void> _submitSecret() async {
    final String label = _labelCtrl.text.trim();
    final String secretRaw = _secretCtrl.text;
    // Immediately clear UI controller before encoding and sending via 0x04 sensitive frame.
    _secretCtrl.clear();
    if (label.isEmpty || secretRaw.isEmpty) {
      return;
    }
    final Uint8List tempBytes = Uint8List.fromList(utf8.encode(secretRaw));
    final bool ok = await ref.read(approvalsProvider.notifier).submitVaultSecret(
          label: label,
          scope: '全局项目',
          secretBytes: tempBytes,
        );
    if (!mounted) {
      return;
    }
    if (ok) {
      _labelCtrl.clear();
    }
    showBfTopToast(
      context,
      ok ? '已安全加密提交并立即清除本地口令' : '凭据提交失败，本地口令已清除',
      kind: ok ? BfToastKind.success : BfToastKind.error,
    );
  }

  Future<void> _confirmAndDeleteVault(VaultMetadataItem item) async {
    final bool? confirmed = await showBfDesktopDialog<bool>(
      context: context,
      builder: (BuildContext dialogContext) {
        return BfDesktopModalFrame(
          key: const Key('vault_delete_confirm_dialog'),
          title: '确认删除保管库条目',
          maxWidth: 420,
          actions: <Widget>[
            BfModalButton.secondary(
              label: '取消',
              onPressed: () => Navigator.of(dialogContext).pop(false),
            ),
            BfModalButton.danger(
              key: const Key('confirm_vault_delete_btn'),
              label: '确认删除',
              onPressed: () => Navigator.of(dialogContext).pop(true),
            ),
          ],
          child: Text('确定删除凭据「${item.label}」吗？删除后将无法恢复。'),
        );
      },
    );
    if (confirmed == true) {
      await ref.read(approvalsProvider.notifier).deleteVaultMetadata(item.id);
    }
  }

  Future<void> _toggleBotVaultFill({
    required BotItem bot,
    bool? term,
    bool? browser,
  }) async {
    final bool ok = await ref.read(workspaceProvider.notifier).updateBot(
          botId: bot.id,
          vaultFillTerm: term,
          vaultFillBrowser: browser,
        );
    if (!mounted || ok) return;
    showBfTopToast(context, '更新 Bot 无明文代填权限失败，请重试', kind: BfToastKind.error);
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final List<VaultMetadataItem> items = ref.watch(
      approvalsProvider.select((ApprovalsState s) => s.vaultItems),
    );
    final List<BotItem> activeBots = ref.watch(
      workspaceProvider.select((WorkspaceState s) => s.botsForActiveProject),
    );

    return ListView(
      padding: const EdgeInsets.all(14),
      children: <Widget>[
        BfSurfaceCard(
          darkMode: isDark,
          borderRadius: 18,
          padding: const EdgeInsets.all(14),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: <Widget>[
              Text(
                '密码保险箱（仅显元数据，零明文回显）',
                style: TextStyle(
                  fontSize: 13.5,
                  fontWeight: FontWeight.w700,
                  color: primaryFg,
                ),
              ),
              const SizedBox(height: 10),
              TextField(
                key: const Key('vault_label_input'),
                controller: _labelCtrl,
                decoration: const InputDecoration(
                  labelText: '凭据名称',
                  border: OutlineInputBorder(),
                  isDense: true,
                ),
              ),
              const SizedBox(height: 8),
              TextField(
                key: const Key('vault_secret_input'),
                controller: _secretCtrl,
                obscureText: true,
                enableSuggestions: false,
                autocorrect: false,
                decoration: const InputDecoration(
                  labelText: '敏感口令 / 密钥（提交后立即清空并擦零）',
                  border: OutlineInputBorder(),
                  isDense: true,
                ),
              ),
              const SizedBox(height: 10),
              Align(
                alignment: Alignment.centerRight,
                child: FilledButton.icon(
                  key: const Key('vault_submit_btn'),
                  onPressed: _submitSecret,
                  icon: BfLinearIcon(
                    BfIconKind.lock,
                    size: 14,
                    color: BfPalette.ctaFg(isDark),
                  ),
                  label: const Text('安全提交'),
                ),
              ),
            ],
          ),
        ),
        const SizedBox(height: 12),
        if (items.isNotEmpty)
          BfSurfaceCard(
            darkMode: isDark,
            borderRadius: 18,
            padding: const EdgeInsets.symmetric(vertical: 4),
            child: Column(
              children: <Widget>[
                for (final VaultMetadataItem item in items)
                  ListTile(
                    leading: const BfLinearIcon(
                      BfIconKind.lock,
                      size: 16,
                      color: BfPalette.sky,
                    ),
                    title: Text(item.label),
                    subtitle: Text('${item.scope} · 更新于 ${item.updatedAtLabel}'),
                    trailing: IconButton(
                      key: Key('vault_delete_btn_${item.id}'),
                      icon: BfLinearIcon(
                        BfIconKind.trash,
                        size: 16,
                        color: secondaryFg,
                      ),
                      onPressed: () => _confirmAndDeleteVault(item),
                    ),
                  ),
              ],
            ),
          ),
        const SizedBox(height: 12),
        BfSurfaceCard(
          key: const Key('vault_bot_fill_auth_card'),
          darkMode: isDark,
          borderRadius: 18,
          padding: const EdgeInsets.all(14),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: <Widget>[
              Row(
                children: <Widget>[
                  const BfLinearIcon(
                    BfIconKind.shield,
                    size: 16,
                    color: BfPalette.sky,
                  ),
                  const SizedBox(width: 7),
                  Text(
                    'Bot 无明文代填授权',
                    style: TextStyle(
                      fontSize: 13.5,
                      fontWeight: FontWeight.w700,
                      color: primaryFg,
                    ),
                  ),
                ],
              ),
              const SizedBox(height: 4),
              Text(
                '由核心直接注入目标终端/输入框，AI 永远无法读取密码明文',
                style: TextStyle(fontSize: 11.5, color: secondaryFg),
              ),
              if (activeBots.isEmpty) ...<Widget>[
                const SizedBox(height: 10),
                Text(
                  '当前项目暂无可授权 Bot',
                  style: TextStyle(fontSize: 12, color: secondaryFg),
                ),
              ] else ...<Widget>[
                const SizedBox(height: 8),
                for (final BotItem bot in activeBots)
                  Container(
                    margin: const EdgeInsets.only(top: 6),
                    padding: const EdgeInsets.symmetric(
                      horizontal: 10,
                      vertical: 8,
                    ),
                    decoration: BoxDecoration(
                      color: BfPalette.cardSubtle(isDark),
                      borderRadius: BorderRadius.circular(12),
                    ),
                    child: Column(
                      crossAxisAlignment: CrossAxisAlignment.start,
                      children: <Widget>[
                        Text(
                          bot.name,
                          maxLines: 1,
                          overflow: TextOverflow.ellipsis,
                          style: TextStyle(
                            fontSize: 13,
                            fontWeight: FontWeight.w600,
                            color: primaryFg,
                          ),
                        ),
                        const SizedBox(height: 4),
                        if (!kIsWeb &&
                            defaultTargetPlatform == TargetPlatform.android)
                          Wrap(
                            spacing: 6,
                            runSpacing: 2,
                            crossAxisAlignment: WrapCrossAlignment.center,
                            children: <Widget>[
                              Row(
                                mainAxisSize: MainAxisSize.min,
                                children: <Widget>[
                                  const BfLinearIcon(
                                    BfIconKind.shield,
                                    size: 13,
                                    color: BfPalette.sky,
                                  ),
                                  const SizedBox(width: 4),
                                  Text(
                                    '终端代填',
                                    style: TextStyle(
                                      fontSize: 12,
                                      color: secondaryFg,
                                    ),
                                  ),
                                  Switch.adaptive(
                                    key: Key('vault_bot_fill_term_${bot.id}'),
                                    value: bot.vaultFillTerm,
                                    onChanged: (bool v) =>
                                        _toggleBotVaultFill(bot: bot, term: v),
                                  ),
                                ],
                              ),
                              Row(
                                mainAxisSize: MainAxisSize.min,
                                children: <Widget>[
                                  const BfLinearIcon(
                                    BfIconKind.lock,
                                    size: 13,
                                    color: BfPalette.sky,
                                  ),
                                  const SizedBox(width: 4),
                                  Text(
                                    '浏览器代填',
                                    style: TextStyle(
                                      fontSize: 12,
                                      color: secondaryFg,
                                    ),
                                  ),
                                  Switch.adaptive(
                                    key: Key(
                                      'vault_bot_fill_browser_${bot.id}',
                                    ),
                                    value: bot.vaultFillBrowser,
                                    onChanged: (bool v) => _toggleBotVaultFill(
                                      bot: bot,
                                      browser: v,
                                    ),
                                  ),
                                ],
                              ),
                            ],
                          )
                        else
                          Row(
                            children: <Widget>[
                              const BfLinearIcon(
                                BfIconKind.shield,
                                size: 13,
                                color: BfPalette.sky,
                              ),
                              const SizedBox(width: 4),
                              Text(
                                '终端代填',
                                style: TextStyle(
                                  fontSize: 12,
                                  color: secondaryFg,
                                ),
                              ),
                              Switch.adaptive(
                                key: Key('vault_bot_fill_term_${bot.id}'),
                                value: bot.vaultFillTerm,
                                onChanged: (bool v) =>
                                    _toggleBotVaultFill(bot: bot, term: v),
                              ),
                              const SizedBox(width: 6),
                              const BfLinearIcon(
                                BfIconKind.lock,
                                size: 13,
                                color: BfPalette.sky,
                              ),
                              const SizedBox(width: 4),
                              Text(
                                '浏览器代填',
                                style: TextStyle(
                                  fontSize: 12,
                                  color: secondaryFg,
                                ),
                              ),
                              Switch.adaptive(
                                key: Key('vault_bot_fill_browser_${bot.id}'),
                                value: bot.vaultFillBrowser,
                                onChanged: (bool v) => _toggleBotVaultFill(
                                  bot: bot,
                                  browser: v,
                                ),
                              ),
                            ],
                          ),
                      ],
                    ),
                  ),
              ],
            ],
          ),
        ),
      ],
    );
  }
}

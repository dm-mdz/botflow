import 'dart:async';
import 'dart:io';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../diag/client_diag_ring.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/gen/wire.gen.dart';
import '../proto/primary_connector.dart';
import '../state/app_providers.dart';
import '../theme/bf_ui_primitives.dart';
import 'bf_top_toast.dart';

/// Pure-solid default-collapsed runtime diagnostic summary card (`BF-658`).
/// - Strictly `BfSurfaceCard` `r=16`, zero `BackdropFilter`, zero Emoji, linear icons only.
/// - Mounted in `PhoneLeftDrawer` and `PhoneSettingsPage` (NEVER in Tab 4 `PhoneMeDevicesTab`).
/// - On-demand snapshot read with zero background polling timers.
class ClientDiagCard extends ConsumerStatefulWidget {
  const ClientDiagCard({
    super.key,
    this.ring,
  });

  final ClientDiagRing? ring;

  @override
  ConsumerState<ClientDiagCard> createState() => _ClientDiagCardState();
}

class _ClientDiagCardState extends ConsumerState<ClientDiagCard> {
  bool _expanded = false;
  bool _copied = false;
  Timer? _copiedResetTimer;

  ClientDiagRing get _ring => widget.ring ?? clientDiagRing;

  @override
  void dispose() {
    _copiedResetTimer?.cancel();
    super.dispose();
  }

  ClientDiagMeta _buildMeta() {
    final PortableRpcClient rpc = ref.read(primaryConnectorProvider);
    final String platform = Platform.isAndroid ? 'android' : 'ios';
    String connLabel =
        ref.read(accountProvider).enrolled ? 'connected' : 'disconnected';
    int reconnects = 0;
    if (rpc is PrimaryConnector) {
      connLabel = rpc.state.status.name;
      reconnects = rpc.state.reconnectAttempt;
    }
    return ClientDiagMeta(
      client: platform,
      appVer: rpcApiVersion,
      proto: wireCurrentProtoVer,
      conn: connLabel,
      reconnects: reconnects,
    );
  }

  Future<void> _copyReport() async {
    final String text = _ring.formatTextReport(_buildMeta());
    await Clipboard.setData(ClipboardData(text: text));
    if (!mounted) return;
    _copiedResetTimer?.cancel();
    setState(() => _copied = true);
    _copiedResetTimer = Timer(const Duration(seconds: 2), () {
      if (mounted) {
        setState(() => _copied = false);
      }
    });
    showBfTopToast(context, '已复制脱敏运行诊断摘要', kind: BfToastKind.success);
  }

  void _clearRing() {
    _ring.reset();
    setState(() {});
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final List<ClientDiagEntry> entries = _expanded
        ? _ring.entriesSnapshot(flushCoalesced: true)
        : const <ClientDiagEntry>[];
    final int count = _expanded ? entries.length : _ring.length;
    final List<ClientDiagEntry> recent = entries.length > 6
        ? entries.sublist(entries.length - 6)
        : entries;

    return BfSurfaceCard(
      key: const Key('client_diag_card'),
      darkMode: isDark,
      borderRadius: 16,
      padding: EdgeInsets.zero,
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          InkWell(
            key: const Key('client_diag_toggle'),
            borderRadius: BorderRadius.circular(16),
            onTap: () => setState(() => _expanded = !_expanded),
            child: Padding(
              padding: const EdgeInsets.symmetric(horizontal: 13, vertical: 11),
              child: Row(
                children: <Widget>[
                  BfLinearIcon(BfIconKind.activity, size: 16, color: primaryFg),
                  const SizedBox(width: 10),
                  Expanded(
                    child: Column(
                      crossAxisAlignment: CrossAxisAlignment.start,
                      children: <Widget>[
                        Text(
                          '运行诊断摘要',
                          style: TextStyle(
                            fontSize: 13.5,
                            fontWeight: FontWeight.w500,
                            color: primaryFg,
                          ),
                        ),
                        Text(
                          '内存中 $count/${ClientDiagRing.capacity} 条 · 零写盘脱敏',
                          maxLines: 1,
                          overflow: TextOverflow.ellipsis,
                          style: TextStyle(fontSize: 11.5, color: secondaryFg),
                        ),
                      ],
                    ),
                  ),
                  Tooltip(
                    message: _copied ? '已复制' : '一键复制诊断摘要',
                    child: InkWell(
                      key: const Key('client_diag_quick_copy_btn'),
                      borderRadius: BorderRadius.circular(10),
                      onTap: () => unawaited(_copyReport()),
                      child: Padding(
                        padding: const EdgeInsets.all(6),
                        child: BfLinearIcon(
                          _copied ? BfIconKind.check : BfIconKind.copy,
                          size: 15,
                          color: _copied ? BfPalette.emeraldBright : primaryFg,
                        ),
                      ),
                    ),
                  ),
                  const SizedBox(width: 2),
                  BfLinearIcon(
                    _expanded ? BfIconKind.chevronDown : BfIconKind.chevronRight,
                    size: 13.5,
                    color: secondaryFg,
                  ),
                ],
              ),
            ),
          ),
          if (_expanded) ...<Widget>[
            Divider(color: BfPalette.border(isDark), height: 1),
            Padding(
              padding: const EdgeInsets.fromLTRB(13, 10, 13, 12),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.stretch,
                children: <Widget>[
                  Text(
                    '仅在内存中保留最近 200 条关键运行诊断（不写盘、零敏感正文与密钥），便于排障时一键粘贴发送。',
                    style: TextStyle(fontSize: 11.5, color: secondaryFg, height: 1.38),
                  ),
                  const SizedBox(height: 10),
                  Row(
                    children: <Widget>[
                      Expanded(
                        child: OutlinedButton.icon(
                          key: const Key('client_diag_copy_btn'),
                          onPressed: () => unawaited(_copyReport()),
                          icon: BfLinearIcon(
                            _copied ? BfIconKind.check : BfIconKind.copy,
                            size: 14,
                            color: _copied ? BfPalette.emeraldBright : primaryFg,
                          ),
                          label: Text(
                            _copied ? '已复制摘要' : '一键复制诊断摘要',
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: TextStyle(fontSize: 12, color: primaryFg),
                          ),
                        ),
                      ),
                      const SizedBox(width: 8),
                      IconButton(
                        key: const Key('client_diag_clear_btn'),
                        tooltip: '清空缓冲',
                        onPressed: _clearRing,
                        icon: BfLinearIcon(
                          BfIconKind.trash,
                          size: 15,
                          color: secondaryFg,
                        ),
                      ),
                    ],
                  ),
                  const SizedBox(height: 8),
                  Container(
                    key: const Key('client_diag_preview'),
                    padding: const EdgeInsets.all(8),
                    decoration: BoxDecoration(
                      color: BfPalette.cardElevated(isDark),
                      borderRadius: BorderRadius.circular(10),
                      border: Border.all(color: BfPalette.border(isDark)),
                    ),
                    child: Text(
                      recent.isEmpty
                          ? '暂无诊断记录'
                          : recent.map((ClientDiagEntry e) => e.formatLine()).join('\n'),
                      style: TextStyle(
                        fontSize: 10,
                        height: 1.4,
                        fontFamily: 'monospace',
                        color: secondaryFg,
                      ),
                    ),
                  ),
                ],
              ),
            ),
          ],
        ],
      ),
    );
  }
}

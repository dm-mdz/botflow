import 'dart:async';
import 'dart:convert';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../plat/qr_scanner_channel.dart';
import '../proto/http_ws_transport.dart';
import '../proto/lan_discovery_service.dart';
import '../proto/primary_connector.dart';
import '../state/account_state.dart';
import '../state/app_providers.dart';
import '../state/primary_session_controller.dart';
import '../theme/bf_ui_primitives.dart';
import 'enroll_status_pill.dart';

/// Minimalist onboarding & sign-in screen shared by Phone (`<720dp`) and
/// Tablet (`>=720dp`): LAN auto-discovery + Account/Passphrase sign-in +
/// camera QR pairing (`BF-579` LAN-only).
class EnrollScreen extends ConsumerStatefulWidget {
  const EnrollScreen({super.key, this.standalone = false});

  final bool standalone;

  @override
  ConsumerState<EnrollScreen> createState() => _EnrollScreenState();
}

class _EnrollScreenState extends ConsumerState<EnrollScreen> {
  final TextEditingController _acctCtrl = TextEditingController();
  final TextEditingController _passCtrl = TextEditingController();

  bool _busy = false;
  String? _manualSelectedPeerHost;
  final Set<String> _probedPeerKeys = <String>{};
  String? _statusMsg;
  bool _statusIsError = false;
  LanDiscoveryService? _discoverySvc;

  @override
  void initState() {
    super.initState();
    final AccountState acct = ref.read(accountProvider);
    _acctCtrl.text = acct.accountName;
    if (_acctCtrl.text.isEmpty && acct.lanPeers.isNotEmpty) {
      final String hint = acct.lanPeers.first.accountHint;
      if (hint.isNotEmpty) {
        _acctCtrl.text = hint;
      }
    }
    _startLanDiscoveryIfNeeded();
    if (!acct.enrolled && acct.lanPeers.isNotEmpty) {
      WidgetsBinding.instance.addPostFrameCallback((_) {
        if (!mounted) return;
        for (final LanDiscoveredPeer p in ref.read(accountProvider).lanPeers) {
          if (p.reachable == null) _probeLanPeer(p);
        }
      });
    }
  }

  static bool _isStaleLanSearchMsg(String? msg) =>
      msg != null &&
      (msg.contains('暂未搜索到局域网主电脑') || msg.contains('正在搜索同局域网主电脑'));

  void _handleDiscoveredPeer(LanDiscoveredPeer peer) {
    if (!mounted) return;
    ref.read(accountProvider.notifier).upsertLanPeer(peer);
    if (_acctCtrl.text.trim().isEmpty && peer.accountHint.isNotEmpty) {
      final AccountState latest = ref.read(accountProvider);
      if (latest.lanPeers.isNotEmpty &&
          latest.lanPeers.first.host == peer.host) {
        _acctCtrl.text = peer.accountHint;
      }
    }
    if (_isStaleLanSearchMsg(_statusMsg)) {
      setState(() {
        _statusMsg = null;
        _statusIsError = false;
      });
    }
    _probeLanPeer(peer);
  }

  void _probeLanPeer(LanDiscoveredPeer peer, {bool force = false}) {
    final String probeKey = '${peer.host}:${peer.port}';
    if (!force && !_probedPeerKeys.add(probeKey)) {
      return;
    }
    _probedPeerKeys.add(probeKey);
    final LanPeerReachabilityProber prober =
        ref.read(lanPeerReachabilityProberProvider);
    unawaited(
      prober(peer).then((bool ok) {
        if (!mounted) {
          return;
        }
        ref
            .read(accountProvider.notifier)
            .updateLanPeerReachability(peer.host, ok);
      }).catchError((Object _) {
        if (mounted) {
          ref
              .read(accountProvider.notifier)
              .updateLanPeerReachability(peer.host, false);
        }
      }),
    );
  }

  void _startLanDiscoveryIfNeeded() {
    if (ref.read(accountProvider).enrolled) {
      return;
    }
    final LanDiscoveryService svc = ref.read(lanDiscoveryServiceProvider);
    _discoverySvc = svc;
    unawaited(svc.start(_handleDiscoveredPeer));
  }

  @override
  void dispose() {
    final LanDiscoveryService? svc = _discoverySvc;
    _discoverySvc = null;
    if (svc != null) {
      unawaited(svc.stop());
    }
    _passCtrl.clear();
    _passCtrl.dispose();
    _acctCtrl.dispose();
    super.dispose();
  }

  LanDiscoveredPeer? _activeLanPeer(AccountState acct) {
    if (acct.lanPeers.isEmpty) {
      return null;
    }
    final String? manual = _manualSelectedPeerHost;
    if (manual != null) {
      for (final LanDiscoveredPeer p in acct.lanPeers) {
        if (p.host == manual) {
          return p;
        }
      }
    }
    // Always default to the top-ranked candidate (strict primary + reachable first).
    return acct.lanPeers.first;
  }

  PrimaryConnectionConfig _resolveTargetConfig(AccountState acct) {
    final LanDiscoveredPeer? lanPeer = _activeLanPeer(acct);
    final String accountName = _acctCtrl.text.trim();

    if (lanPeer != null) {
      return PrimaryConnectionConfig(
        host: lanPeer.host,
        port: lanPeer.port > 0
            ? lanPeer.port
            : PrimaryConnectionConfig.defaultHttpPort,
        spkiFingerprint: lanPeer.spkiFingerprint,
        accountName: accountName,
      );
    }
    if (acct.primaryHost.trim().isNotEmpty) {
      return PrimaryConnectionConfig(
        host: acct.primaryHost.trim(),
        port: acct.primaryPort > 0
            ? acct.primaryPort
            : PrimaryConnectionConfig.defaultHttpPort,
        accountName: accountName,
      );
    }
    return PrimaryConnectionConfig(host: '', accountName: accountName);
  }

  void _cycleLanPeer(List<LanDiscoveredPeer> peers) {
    if (peers.isEmpty) {
      return;
    }
    final LanDiscoveredPeer? current = _activeLanPeer(ref.read(accountProvider));
    final int curIdx = current == null
        ? 0
        : peers.indexWhere((LanDiscoveredPeer p) => p.host == current.host);
    final int nextIdx = ((curIdx < 0 ? 0 : curIdx) + 1) % peers.length;
    final LanDiscoveredPeer peer = peers[nextIdx];
    setState(() {
      _manualSelectedPeerHost = peer.host;
      if (_acctCtrl.text.trim().isEmpty && peer.accountHint.isNotEmpty) {
        _acctCtrl.text = peer.accountHint;
      }
      _statusIsError = false;
      _statusMsg =
          '已切换主电脑：${peer.deviceName}${peer.isPrimary ? '（主节点）' : ''}';
    });
  }

  void _refreshLanDiscovery() {
    _probedPeerKeys.clear();
    final LanDiscoveryService svc = ref.read(lanDiscoveryServiceProvider);
    _discoverySvc = svc;
    if (svc.isRunning) {
      svc.sendProbe();
    } else {
      unawaited(svc.start(_handleDiscoveredPeer));
    }
    for (final LanDiscoveredPeer peer in ref.read(accountProvider).lanPeers) {
      _probeLanPeer(peer, force: true);
    }
    setState(() {
      _statusIsError = false;
      _statusMsg = '正在搜索同局域网主电脑…';
    });
  }

  Future<void> _scanCameraQr() async {
    final QrScannerChannel scanner = ref.read(qrScannerChannelProvider);
    try {
      final String? raw = await scanner.scanQrCode();
      if (raw == null || !mounted) {
        return;
      }
      await _enrollFromQrPayload(raw);
    } on PlatformException catch (e) {
      if (!mounted) {
        return;
      }
      setState(() {
        _statusIsError = true;
        _statusMsg = '无法启动相机扫码：${e.message ?? '请在系统设置中允许相机权限'}';
      });
    }
  }

  Future<void> _enrollFromQrPayload(String raw) async {
    final String trimmed = raw.trim();
    if (trimmed.isEmpty) {
      setState(() {
        _statusIsError = true;
        _statusMsg = '未识别到有效的电脑端配对二维码';
      });
      return;
    }

    // Security invariant: never extract or trust an unauthenticated QR `pubkey`.
    // Verify locally with pinned key when present; on cold-start first pairing
    // enforce 128-hex signature shape locally and let C11 core perform authoritative
    // Ed25519 verification + one-time token consumption via `join_qr`.
    final PortableRpcClient rpc = ref.read(primaryConnectorProvider);
    final bool delegateAuthToPrimary =
        rpc is PrimaryConnector && ref.read(trustedGroupPublicKeyProvider) == null;
    final QrParseResult parsed = QrScannerChannel.parseAndValidate(
      trimmed,
      verifySignature: ref.read(qrSignatureVerifierProvider),
      verifySignatureLocally: !delegateAuthToPrimary,
    );
    if (!parsed.isOk) {
      setState(() {
        _statusIsError = true;
        _statusMsg = parsed.errorMessage ?? '二维码安全校验未通过，请在电脑端重新生成';
      });
      return;
    }

    final PrimaryConnectionConfig fallbackCfg = _resolveTargetConfig(ref.read(accountProvider));
    setState(() {
      _busy = true;
      _statusIsError = false;
      _statusMsg = '正在验证二维码签名并连接主电脑…';
    });
    final bool isTablet = (MediaQuery.maybeOf(context)?.size.width ?? 0) >= 720.0;
    final PrimarySessionController sessionCtrl =
        ref.read(primarySessionControllerProvider);
    bool ok = false;
    try {
      ok = await sessionCtrl.enrollWithQrAndSync(
        payload: parsed.payload!,
        fallbackConfig: fallbackCfg,
        rawQrUri: trimmed,
        isTablet: isTablet,
      );
    } on Object {
      ok = false;
    }
    if (!mounted) return;
    if (ok) {
      unawaited(_discoverySvc?.stop());
    }
    setState(() {
      _busy = false;
      _statusIsError = !ok;
      _statusMsg = ok
          ? '已安全连接主电脑'
          : (sessionCtrl.lastError ?? '扫码登录失败，请确认与主电脑网络可达或重新生成二维码');
    });
  }

  Future<void> _submitAccountSignIn() async {
    final String acctName = _acctCtrl.text.trim();
    final String rawPass = _passCtrl.text;
    _passCtrl.clear();
    if (acctName.isEmpty || rawPass.isEmpty) {
      setState(() {
        _statusIsError = true;
        _statusMsg = '请输入 BotFlow 账号和口令';
      });
      return;
    }

    final AccountState acct = ref.read(accountProvider);
    final PrimaryConnectionConfig targetCfg = _resolveTargetConfig(acct);
    if (targetCfg.host.isEmpty) {
      setState(() {
        _statusIsError = true;
        _statusMsg = '暂未搜索到局域网主电脑，可点刷新或扫码登录';
      });
      return;
    }

    setState(() {
      _busy = true;
      _statusIsError = false;
      _statusMsg = '正在验证账号并连接主电脑…';
    });

    final bool isTablet = (MediaQuery.maybeOf(context)?.size.width ?? 0) >= 720.0;
    final PrimarySessionController sessionCtrl =
        ref.read(primarySessionControllerProvider);
    bool ok = false;
    final List<PrimaryConnectionConfig> candidates = <PrimaryConnectionConfig>[
      targetCfg,
    ];
    if (acct.lanPeers.length > 1) {
      for (final LanDiscoveredPeer peer in acct.lanPeers) {
        if (peer.host == targetCfg.host || peer.reachable == false) {
          continue;
        }
        candidates.add(
          PrimaryConnectionConfig(
            host: peer.host,
            port: peer.port > 0
                ? peer.port
                : PrimaryConnectionConfig.defaultHttpPort,
            spkiFingerprint: peer.spkiFingerprint,
            accountName: acctName,
          ),
        );
      }
    }

    PrimaryConnectionConfig lastTried = targetCfg;
    for (final PrimaryConnectionConfig candidate in candidates) {
      lastTried = candidate;
      final Uint8List passBytes = Uint8List.fromList(utf8.encode(rawPass));
      try {
        ok = await sessionCtrl.enrollWithPassphraseAndSync(
          config: candidate,
          accountName: acctName,
          passphraseBytes: passBytes,
          isTablet: isTablet,
        );
      } on Object {
        ok = false;
      }
      if (ok) {
        break;
      }
      if (sessionCtrl.lastErrorKind == EnrollmentErrorKind.authRejected) {
        // Explicit credential mismatch from host: never spray passphrase elsewhere.
        break;
      }
      if (sessionCtrl.lastErrorKind == EnrollmentErrorKind.networkUnreachable) {
        ref
            .read(accountProvider.notifier)
            .updateLanPeerReachability(candidate.host, false);
        if (_manualSelectedPeerHost == candidate.host) {
          _manualSelectedPeerHost = null;
        }
      }
    }
    if (!mounted) return;
    if (ok) unawaited(_discoverySvc?.stop());
    setState(() {
      _busy = false;
      _statusIsError = !ok;
      _statusMsg = ok
          ? '登录成功：$acctName'
          : (sessionCtrl.lastError ??
              '无法连接主电脑 ${lastTried.host}:${lastTried.port}，请确认主电脑已更新运行且网络可达');
    });
  }

  InputDecoration _fieldDecoration({
    required String label,
    String? hint,
    required bool isDark,
  }) {
    final Color border = BfPalette.border(isDark);
    return InputDecoration(
      labelText: label,
      hintText: hint,
      isDense: true,
      filled: true,
      fillColor: BfPalette.cardSubtle(isDark),
      contentPadding: const EdgeInsets.symmetric(horizontal: 12, vertical: 12),
      border: OutlineInputBorder(
        borderRadius: BorderRadius.circular(10),
        borderSide: BorderSide(color: border),
      ),
      enabledBorder: OutlineInputBorder(
        borderRadius: BorderRadius.circular(10),
        borderSide: BorderSide(color: border),
      ),
    );
  }

  Widget _buildIdentityForm({
    required AccountState acct,
    required bool isDark,
    required Color primaryFg,
    required Color secondaryFg,
    required Color borderColor,
  }) {
    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: <Widget>[
        TextField(
          key: const Key('enroll_account_input'),
          controller: _acctCtrl,
          textInputAction: TextInputAction.next,
          decoration: _fieldDecoration(
            label: 'BotFlow 账号',
            hint: '输入你的账号名',
            isDark: isDark,
          ),
        ),
        const SizedBox(height: 10),
        TextField(
          key: const Key('enroll_passphrase_input'),
          controller: _passCtrl,
          obscureText: true,
          enableSuggestions: false,
          autocorrect: false,
          textInputAction: TextInputAction.done,
          onSubmitted: (_) {
            if (!_busy) _submitAccountSignIn();
          },
          decoration: _fieldDecoration(
            label: '口令',
            hint: '输入账号口令',
            isDark: isDark,
          ),
        ),
        const SizedBox(height: 14),
        SizedBox(
          height: 46,
          child: FilledButton(
            key: const Key('enroll_manual_submit_btn'),
            style: FilledButton.styleFrom(
              shape: RoundedRectangleBorder(borderRadius: BorderRadius.circular(11)),
            ),
            onPressed: _busy ? null : _submitAccountSignIn,
            child: _busy
                ? const SizedBox(
                    width: 18,
                    height: 18,
                    child: CircularProgressIndicator(strokeWidth: 2),
                  )
                : const Text(
                    '登录',
                    style: TextStyle(
                      fontSize: 15,
                      fontWeight: FontWeight.w600,
                    ),
                  ),
          ),
        ),
        const SizedBox(height: 14),
        Row(
          children: <Widget>[
            Expanded(child: Divider(color: borderColor, height: 1)),
            Padding(
              padding: const EdgeInsets.symmetric(horizontal: 10),
              child: Text(
                '或免打字快捷登录',
                style: TextStyle(fontSize: 12, color: secondaryFg),
              ),
            ),
            Expanded(child: Divider(color: borderColor, height: 1)),
          ],
        ),
        const SizedBox(height: 14),
        SizedBox(
          height: 44,
          child: OutlinedButton.icon(
            key: const Key('enroll_scan_camera_btn'),
            style: OutlinedButton.styleFrom(
              shape: RoundedRectangleBorder(borderRadius: BorderRadius.circular(10)),
              side: BorderSide(color: borderColor),
            ),
            onPressed: _busy ? null : _scanCameraQr,
            icon: Icon(Icons.qr_code_scanner_outlined, size: 18, color: primaryFg),
            label: Text(
              '扫码登录',
              style: TextStyle(
                fontSize: 14.5,
                fontWeight: FontWeight.w600,
                color: primaryFg,
              ),
            ),
          ),
        ),
      ],
    );
  }

  @override
  Widget build(BuildContext context) {
    final AccountState acct = ref.watch(accountProvider);
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color borderColor = BfPalette.border(isDark);
    final ColorScheme scheme = Theme.of(context).colorScheme;

    final LanDiscoveredPeer? activeLan = _activeLanPeer(acct);
    final bool showStatusBanner = _statusMsg != null &&
        !(_isStaleLanSearchMsg(_statusMsg) && activeLan != null);

    return Center(
      child: SingleChildScrollView(
        key: const Key('enroll_screen_root'),
        padding: const EdgeInsets.symmetric(horizontal: 20, vertical: 24),
        child: ConstrainedBox(
          constraints: const BoxConstraints(maxWidth: 400),
          child: Container(
            padding: const EdgeInsets.fromLTRB(24, 28, 24, 22),
            decoration: BoxDecoration(
              color: BfPalette.card(isDark),
              borderRadius: BorderRadius.circular(20),
              border: Border.all(color: borderColor),
              boxShadow: <BoxShadow>[
                BoxShadow(
                  color: Colors.black.withValues(alpha: isDark ? 0.24 : 0.05),
                  blurRadius: 24,
                  offset: const Offset(0, 8),
                ),
              ],
            ),
            child: Column(
              mainAxisSize: MainAxisSize.min,
              crossAxisAlignment: CrossAxisAlignment.stretch,
              children: <Widget>[
                Center(
                  child: Image.asset(
                    'assets/app-icon.png',
                    key: const Key('enroll_brand_logo'),
                    width: 68,
                    height: 68,
                    fit: BoxFit.contain,
                    filterQuality: FilterQuality.high,
                  ),
                ),
                const SizedBox(height: 12),
                Text(
                  '登录 BotFlow',
                  textAlign: TextAlign.center,
                  style: TextStyle(
                    fontSize: 20,
                    fontWeight: FontWeight.w700,
                    color: primaryFg,
                    letterSpacing: -0.3,
                  ),
                ),
                const SizedBox(height: 8),
                EnrollStatusPill(
                  acct: acct,
                  activeLan: activeLan,
                  isDark: isDark,
                  secondaryFg: secondaryFg,
                  borderColor: borderColor,
                  onCycleLanPeer: () => _cycleLanPeer(acct.lanPeers),
                  onRefreshLanDiscovery: _refreshLanDiscovery,
                ),
                if (showStatusBanner) ...<Widget>[
                  const SizedBox(height: 12),
                  Container(
                    key: const Key('enroll_status_banner'),
                    padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 9),
                    decoration: BoxDecoration(
                      color: _statusIsError ? scheme.errorContainer : scheme.secondaryContainer,
                      borderRadius: BorderRadius.circular(10),
                    ),
                    child: Text(
                      _statusMsg!,
                      style: TextStyle(
                        fontSize: 12.5,
                        color: _statusIsError
                            ? scheme.onErrorContainer
                            : scheme.onSecondaryContainer,
                      ),
                    ),
                  ),
                ],
                const SizedBox(height: 20),
                _buildIdentityForm(
                  acct: acct,
                  isDark: isDark,
                  primaryFg: primaryFg,
                  secondaryFg: secondaryFg,
                  borderColor: borderColor,
                ),
                if (acct.enrolled && !widget.standalone) ...<Widget>[
                  const SizedBox(height: 12),
                  TextButton.icon(
                    key: const Key('enroll_disconnect_btn'),
                    onPressed: _busy
                        ? null
                        : () async {
                            await ref
                                .read(primarySessionControllerProvider)
                                .disconnectAndClear();
                            if (mounted) {
                              Navigator.of(context).maybePop();
                            }
                          },
                    icon: Icon(
                      Icons.link_off_outlined,
                      size: 16,
                      color: scheme.error,
                    ),
                    label: Text(
                      '断开当前主电脑连接',
                      style: TextStyle(fontSize: 13, color: scheme.error),
                    ),
                  ),
                ],
              ],
            ),
          ),
        ),
      ),
    );
  }
}

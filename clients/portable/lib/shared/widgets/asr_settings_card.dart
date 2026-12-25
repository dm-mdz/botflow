import 'dart:async';

import 'package:flutter/foundation.dart' show TargetPlatform, defaultTargetPlatform;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/cluster_state.dart';
import '../theme/bf_ui_primitives.dart';

/// Voice ASR settings card embedded inside Settings Tab 1 「通用」 (`BF-500`, 0 new Tabs!).
///
/// Backed strictly by C1 `voiceAsrProvider`:
/// - `5720 voice.asr.config.get`
/// - `5721 voice.asr.config.set` (forced `DM_FRAME_F_SENSITIVE 0x04`)
/// - `5722 voice.asr.test`
/// Never persists or echoes plaintext API keys; clears input immediately after submission.
class AsrSettingsCard extends ConsumerStatefulWidget {
  const AsrSettingsCard({super.key});

  @override
  ConsumerState<AsrSettingsCard> createState() => _AsrSettingsCardState();
}

class _AsrSettingsCardState extends ConsumerState<AsrSettingsCard> {
  final TextEditingController _endpointCtrl = TextEditingController();
  final TextEditingController _modelCtrl = TextEditingController();
  final TextEditingController _apiKeyCtrl = TextEditingController();

  bool _enabled = false;
  String _mode = 'local';
  String _language = 'auto';
  bool _formatBullets = false;
  String _proxyDeviceId = '';
  bool _autoFailover = true;
  bool _dirty = false;
  bool _hydratedOnce = false;
  String? _saveNotice;

  @override
  void initState() {
    super.initState();
    final VoiceAsrState initial = ref.read(voiceAsrProvider);
    _applyConfig(initial.config);
    if (initial.loaded) {
      _hydratedOnce = true;
    } else if (!initial.loading) {
      WidgetsBinding.instance.addPostFrameCallback((_) {
        if (mounted) {
          unawaited(ref.read(voiceAsrProvider.notifier).loadConfig());
        }
      });
    }
  }

  void _applyConfig(VoiceAsrConfig cfg) {
    _enabled = cfg.enabled;
    _mode = cfg.mode == 'cloud' ? 'cloud' : 'local';
    _endpointCtrl.text = cfg.endpointUrl;
    _modelCtrl.text = cfg.model;
    _language = cfg.language.isEmpty ? 'auto' : cfg.language;
    _formatBullets = cfg.formatBullets;
    _proxyDeviceId = cfg.proxyDeviceId;
    _autoFailover = cfg.autoFailover;
  }

  @override
  void dispose() {
    _apiKeyCtrl.clear();
    _apiKeyCtrl.dispose();
    _endpointCtrl.dispose();
    _modelCtrl.dispose();
    super.dispose();
  }

  Future<void> _handleSave() async {
    final String rawKey = _apiKeyCtrl.text.trim();
    // Immediately clear password field before network round-trip (`BF-ARCH-06`).
    _apiKeyCtrl.clear();
    setState(() => _saveNotice = null);
    final bool ok = await ref.read(voiceAsrProvider.notifier).saveConfig(
          enabled: _enabled,
          mode: _mode,
          endpointUrl: _endpointCtrl.text.trim(),
          model: _modelCtrl.text.trim(),
          language: _language,
          formatBullets: _formatBullets,
          proxyDeviceId: _proxyDeviceId,
          proxyPolicy: _autoFailover
              ? VoiceAsrConfig.policyAutoFailover
              : VoiceAsrConfig.policyPinned,
          apiKey: _mode == 'cloud' && rawKey.isNotEmpty ? rawKey : null,
        );
    if (!mounted) {
      return;
    }
    setState(() {
      if (ok) {
        _dirty = false;
        _saveNotice = '语音识别配置已保存并同步主电脑';
      }
    });
  }

  Future<void> _handleTest() async {
    setState(() => _saveNotice = null);
    await ref.read(voiceAsrProvider.notifier).testConnection(
          endpointUrl: _endpointCtrl.text.trim(),
          model: _modelCtrl.text.trim(),
          language: _language,
          proxyDeviceId: _proxyDeviceId.isNotEmpty ? _proxyDeviceId : null,
        );
  }

  List<VoiceProxyCandidate> _resolveProxyCandidates(
    VoiceAsrConfig cfg,
    List<ClusterNode> clusterNodes,
  ) {
    if (cfg.proxyCandidates.isNotEmpty) {
      return cfg.proxyCandidates;
    }
    return clusterNodes
        .where((ClusterNode n) => n.isComputer)
        .map(
          (ClusterNode n) => VoiceProxyCandidate(
            deviceId: n.deviceId,
            name: n.displayName,
            online: n.online,
            isPrimary: n.isPrimary,
          ),
        )
        .toList(growable: false);
  }

  String _formatCandidateLabel(VoiceProxyCandidate c) {
    final List<String> tags = <String>[
      c.online ? '在线' : '离线',
      if (c.isPrimary) '主节点',
      if (c.isLocal) '当前连接',
      if (c.localAsrReady || c.hasApiKey) '就绪',
    ];
    return '${c.displayName}（${tags.join(' · ')}）';
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final VoiceAsrState asr = ref.watch(voiceAsrProvider);
    final List<ClusterNode> clusterNodes = ref.watch(clusterProvider).nodes;
    final bool isIos = defaultTargetPlatform == TargetPlatform.iOS;
    final bool osNsEnabled = isIos ? ref.watch(voiceOsNsProvider) : false;

    if (asr.loaded && !_hydratedOnce && !_dirty) {
      _hydratedOnce = true;
      _applyConfig(asr.config);
    }

    final List<VoiceProxyCandidate> proxyCandidates =
        _resolveProxyCandidates(asr.config, clusterNodes);
    final String selectedProxyValue = _proxyDeviceId.isEmpty ||
            proxyCandidates
                .any((VoiceProxyCandidate c) => c.deviceId == _proxyDeviceId)
        ? _proxyDeviceId
        : '';
    final String activeProxyId = asr.config.activeProxyDeviceId.trim();
    final String activeProxyLabel = activeProxyId.isNotEmpty
        ? asr.config.resolveDeviceName(activeProxyId)
        : (proxyCandidates.any((VoiceProxyCandidate c) => c.online)
            ? proxyCandidates
                .firstWhere((VoiceProxyCandidate c) => c.online)
                .displayName
            : '自动选择在线电脑');

    final VoiceAsrTestResult? testRes = asr.lastTestResult;
    final String endpointHint = _mode == 'cloud'
        ? 'https://api.openai.com/v1/audio/transcriptions'
        : 'http://127.0.0.1:8765/v1/audio/transcriptions';

    return BfSurfaceCard(
      key: const Key('settings_asr_card'),
      darkMode: isDark,
      borderRadius: 14,
      padding: const EdgeInsets.all(12),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            children: <Widget>[
              BfLinearIcon(BfIconKind.mic, size: 16, color: primaryFg),
              const SizedBox(width: 7),
              Expanded(
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: <Widget>[
                    Text(
                      '语音输入（ASR）',
                      style: TextStyle(
                        fontSize: 13.5,
                        fontWeight: FontWeight.w700,
                        color: primaryFg,
                      ),
                    ),
                    Text(
                      '录麦分段经主电脑转写并插入光标处，不自动发送',
                      style: TextStyle(fontSize: 11, color: secondaryFg),
                    ),
                  ],
                ),
              ),
              Switch.adaptive(
                key: const Key('settings_asr_enabled_toggle'),
                materialTapTargetSize: MaterialTapTargetSize.shrinkWrap,
                value: _enabled,
                onChanged: (bool v) => setState(() {
                  _enabled = v;
                  _dirty = true;
                }),
              ),
            ],
          ),
          const SizedBox(height: 6),
          BfPillSegmentedControl<String>(
            key: const Key('settings_asr_mode_segment'),
            selected: _mode,
            segments: const <BfPillSegment<String>>[
              BfPillSegment<String>(
                value: 'local',
                label: '本地 / 局域网',
                itemKey: Key('settings_asr_mode_local'),
              ),
              BfPillSegment<String>(
                value: 'cloud',
                label: '云端服务',
                itemKey: Key('settings_asr_mode_cloud'),
              ),
            ],
            onChanged: (String next) => setState(() {
              _mode = next;
              _dirty = true;
            }),
          ),
          const SizedBox(height: 6),
          _AsrFieldLabel(
            title: '服务地址',
            subtitle: 'OpenAI 兼容 /v1/audio/transcriptions',
            primaryFg: primaryFg,
            secondaryFg: secondaryFg,
          ),
          const SizedBox(height: 2),
          TextField(
            key: const Key('settings_asr_endpoint'),
            controller: _endpointCtrl,
            onChanged: (_) => _dirty = true,
            style: TextStyle(fontSize: 12.5, color: primaryFg),
            decoration: InputDecoration(
              hintText: endpointHint,
              border: const OutlineInputBorder(),
              constraints: const BoxConstraints(minHeight: 36, maxHeight: 38),
              contentPadding: const EdgeInsets.symmetric(
                horizontal: 10,
                vertical: 6,
              ),
            ),
          ),
          const SizedBox(height: 5),
          LayoutBuilder(
            builder: (BuildContext ctx, BoxConstraints constraints) {
              final Widget modelField = Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  _AsrFieldLabel(
                    title: '模型名称',
                    primaryFg: primaryFg,
                    secondaryFg: secondaryFg,
                  ),
                  const SizedBox(height: 2),
                  TextField(
                    key: const Key('settings_asr_model'),
                    controller: _modelCtrl,
                    onChanged: (_) => _dirty = true,
                    style: TextStyle(fontSize: 12.5, color: primaryFg),
                    decoration: InputDecoration(
                      hintText: _mode == 'cloud' ? 'whisper-1' : 'sensevoice-v2',
                      border: const OutlineInputBorder(),
                      constraints: const BoxConstraints(minHeight: 36, maxHeight: 38),
                      contentPadding: const EdgeInsets.symmetric(
                        horizontal: 10,
                        vertical: 6,
                      ),
                    ),
                  ),
                ],
              );
              final Widget langField = Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  _AsrFieldLabel(
                    title: '识别语言',
                    primaryFg: primaryFg,
                    secondaryFg: secondaryFg,
                  ),
                  const SizedBox(height: 2),
                  DropdownButtonFormField<String>(
                    key: const Key('settings_asr_language'),
                    isExpanded: true,
                    initialValue: const <String>['auto', 'zh', 'en']
                            .contains(_language)
                        ? _language
                        : 'auto',
                    decoration: const InputDecoration(
                      border: OutlineInputBorder(),
                      constraints: BoxConstraints(minHeight: 36, maxHeight: 38),
                      contentPadding: EdgeInsets.symmetric(
                        horizontal: 10,
                        vertical: 6,
                      ),
                    ),
                    items: const <DropdownMenuItem<String>>[
                      DropdownMenuItem<String>(value: 'auto', child: Text('自动')),
                      DropdownMenuItem<String>(value: 'zh', child: Text('中文')),
                      DropdownMenuItem<String>(value: 'en', child: Text('English')),
                    ],
                    onChanged: (String? v) {
                      if (v != null) {
                        setState(() {
                          _language = v;
                          _dirty = true;
                        });
                      }
                    },
                  ),
                ],
              );
              if (constraints.maxWidth < 340) {
                return Column(
                  crossAxisAlignment: CrossAxisAlignment.stretch,
                  children: <Widget>[
                    modelField,
                    const SizedBox(height: 5),
                    langField,
                  ],
                );
              }
              return Row(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  Expanded(flex: 3, child: modelField),
                  const SizedBox(width: 8),
                  Expanded(flex: 2, child: langField),
                ],
              );
            },
          ),
          if (_mode == 'cloud') ...<Widget>[
            const SizedBox(height: 5),
            _AsrFieldLabel(
              title: '云端 API Key',
              subtitle: '加密写入保险箱',
              primaryFg: primaryFg,
              secondaryFg: secondaryFg,
            ),
            const SizedBox(height: 2),
            TextField(
              key: const Key('settings_asr_api_key'),
              controller: _apiKeyCtrl,
              obscureText: true,
              enableSuggestions: false,
              autocorrect: false,
              onChanged: (_) => _dirty = true,
              style: TextStyle(fontSize: 12.5, color: primaryFg),
              decoration: InputDecoration(
                hintText: asr.config.hasApiKey
                    ? '已由内核保险箱托管 · 输入新 Key 覆盖'
                    : '输入云端服务 API Key（永不回显明文）',
                border: const OutlineInputBorder(),
                constraints: const BoxConstraints(minHeight: 36, maxHeight: 38),
                contentPadding: const EdgeInsets.symmetric(
                  horizontal: 10,
                  vertical: 6,
                ),
              ),
            ),
          ],
          const SizedBox(height: 2),
          Row(
            children: <Widget>[
              Expanded(
                child: Text(
                  '要点化整理（自动分条换行）',
                  style: TextStyle(fontSize: 12, color: secondaryFg),
                ),
              ),
              Switch.adaptive(
                key: const Key('settings_asr_format_bullets'),
                materialTapTargetSize: MaterialTapTargetSize.shrinkWrap,
                value: _formatBullets,
                onChanged: (bool v) => setState(() {
                  _formatBullets = v;
                  _dirty = true;
                }),
              ),
            ],
          ),
          if (isIos) ...<Widget>[
            const SizedBox(height: 4),
            Row(
              children: <Widget>[
                Expanded(
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: <Widget>[
                      Text(
                        '系统降噪（嘈杂环境）',
                        style: TextStyle(fontSize: 12, color: primaryFg),
                      ),
                      Text(
                        '默认开启以抑制室内环境底噪（与 iPad 一致），安静环境可关闭以使用原始收音',
                        style: TextStyle(fontSize: 10.5, color: secondaryFg),
                      ),
                    ],
                  ),
                ),
                Switch.adaptive(
                  key: const Key('settings_asr_os_ns_toggle'),
                  materialTapTargetSize: MaterialTapTargetSize.shrinkWrap,
                  value: osNsEnabled,
                  onChanged: (bool v) => unawaited(
                    ref.read(voiceOsNsProvider.notifier).setEnabled(v),
                  ),
                ),
              ],
            ),
          ],
          const SizedBox(height: 2),
          _AsrFieldLabel(
            title: '首选语音代理主机',
            primaryFg: primaryFg,
            secondaryFg: secondaryFg,
          ),
          const SizedBox(height: 2),
          DropdownButtonFormField<String>(
            key: const Key('settings_asr_proxy_device'),
            isExpanded: true,
            initialValue: selectedProxyValue,
            decoration: const InputDecoration(
              border: OutlineInputBorder(),
              constraints: BoxConstraints(minHeight: 36, maxHeight: 38),
              contentPadding: EdgeInsets.symmetric(
                horizontal: 10,
                vertical: 6,
              ),
            ),
            items: <DropdownMenuItem<String>>[
              const DropdownMenuItem<String>(
                value: '',
                child: Text('自动选择在线电脑（推荐）'),
              ),
              for (final VoiceProxyCandidate c in proxyCandidates)
                DropdownMenuItem<String>(
                  value: c.deviceId,
                  child: Text(
                    _formatCandidateLabel(c),
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                  ),
                ),
            ],
            onChanged: (String? v) {
              if (v != null) {
                setState(() {
                  _proxyDeviceId = v;
                  _dirty = true;
                });
              }
            },
          ),
          const SizedBox(height: 6),
          Row(
            children: <Widget>[
              Expanded(
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: <Widget>[
                    Text(
                      '首选主机离线自动切换',
                      style: TextStyle(fontSize: 12, color: primaryFg),
                    ),
                    Text(
                      '首选电脑离线或语音服务不可达时，自动通过其他在线电脑代理转写，外网经 Tailscale 回连，绝不直连 ASR',
                      style: TextStyle(fontSize: 10.5, color: secondaryFg),
                    ),
                  ],
                ),
              ),
              Switch.adaptive(
                key: const Key('settings_asr_proxy_policy'),
                materialTapTargetSize: MaterialTapTargetSize.shrinkWrap,
                value: _autoFailover,
                onChanged: (bool v) => setState(() {
                  _autoFailover = v;
                  _dirty = true;
                }),
              ),
            ],
          ),
          const SizedBox(height: 2),
          Text(
            '当前生效代理：$activeProxyLabel',
            key: const Key('settings_asr_active_proxy'),
            style: TextStyle(fontSize: 11, color: secondaryFg),
          ),
          if (testRes != null) ...<Widget>[
            const SizedBox(height: 4),
            Text(
              testRes.ok
                  ? '连通 · ${testRes.latencyMs}ms'
                      '${testRes.executedOnDeviceId.isNotEmpty ? ' · ${asr.config.resolveDeviceName(testRes.executedOnDeviceId)}' : ''}'
                      '${testRes.failoverUsed ? '（已自动切换）' : ''}'
                      '${testRes.message.isNotEmpty ? '（${testRes.message}）' : ''}'
                  : '测试失败：${testRes.message}',
              key: const Key('settings_asr_test_result'),
              style: TextStyle(
                fontSize: 11.5,
                fontWeight: FontWeight.w600,
                color: testRes.ok ? BfPalette.emeraldBright : BfPalette.rose,
              ),
            ),
          ],
          if (_saveNotice != null) ...<Widget>[
            const SizedBox(height: 4),
            Text(
              _saveNotice!,
              key: const Key('settings_asr_save_notice'),
              style: const TextStyle(
                fontSize: 11.5,
                color: BfPalette.emeraldBright,
              ),
            ),
          ] else if (asr.lastError != null && testRes == null) ...<Widget>[
            const SizedBox(height: 4),
            Text(
              asr.lastError!,
              key: const Key('settings_asr_error_text'),
              style: const TextStyle(fontSize: 11.5, color: BfPalette.rose),
            ),
          ],
          const SizedBox(height: 6),
          Row(
            mainAxisAlignment: MainAxisAlignment.end,
            children: <Widget>[
              OutlinedButton(
                key: const Key('settings_asr_test_btn'),
                style: OutlinedButton.styleFrom(
                  visualDensity: VisualDensity.compact,
                ),
                onPressed: asr.testing ? null : _handleTest,
                child: Text(asr.testing ? '测试中…' : '测试连接'),
              ),
              const SizedBox(width: 8),
              FilledButton(
                key: const Key('settings_asr_save_btn'),
                style: FilledButton.styleFrom(
                  visualDensity: VisualDensity.compact,
                ),
                onPressed: asr.saving ? null : _handleSave,
                child: Text(asr.saving ? '保存中…' : '保存配置'),
              ),
            ],
          ),
        ],
      ),
    );
  }
}

class _AsrFieldLabel extends StatelessWidget {
  const _AsrFieldLabel({
    required this.title,
    this.subtitle,
    required this.primaryFg,
    required this.secondaryFg,
  });

  final String title;
  final String? subtitle;
  final Color primaryFg;
  final Color secondaryFg;

  @override
  Widget build(BuildContext context) {
    return Row(
      children: <Widget>[
        Text(
          title,
          style: TextStyle(
            fontSize: 12,
            fontWeight: FontWeight.w600,
            color: primaryFg,
          ),
        ),
        if (subtitle != null && subtitle!.isNotEmpty) ...<Widget>[
          const SizedBox(width: 6),
          Expanded(
            child: Text(
              subtitle!,
              maxLines: 1,
              overflow: TextOverflow.ellipsis,
              style: TextStyle(fontSize: 10.5, color: secondaryFg),
            ),
          ),
        ],
      ],
    );
  }
}

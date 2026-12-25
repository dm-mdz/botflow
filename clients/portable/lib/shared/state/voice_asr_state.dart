import 'dart:convert';
import 'dart:typed_data';

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../diag/client_diag_ring.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'voice_asr_models.dart';

export 'voice_asr_models.dart';

class _PendingFailoverSegment {
  const _PendingFailoverSegment({
    required this.dedupeKey,
    required this.audioB64,
  });

  final String dedupeKey;
  final String audioB64;
}

/// RPC-only ASR controller (`BF-500` / `BF-628` / `BF-ARCH-09`: ZERO client-direct ASR).
///
/// Wraps:
/// - `5720 voice.asr.config.get` (+ `proxy_device_id`, `proxy_policy`, `fallback_device_ids`,
///   `active_proxy_device_id`, `proxy_candidates[]`)
/// - `5721 voice.asr.config.set` (forced `DM_FRAME_F_SENSITIVE 0x04`)
/// - `5722 voice.asr.test` (+ `proxy_device_id`, `executed_on_device_id`, `failover_used`, `failover_from_device_id`)
/// - `5723 voice.asr.transcribe` (`format: "pcm16le"`, `<= 16s` / `< 720 KiB` guard, Layer-1 & Layer-2 failover)
class VoiceAsrNotifier extends StateNotifier<VoiceAsrState> {
  VoiceAsrNotifier(
    super.initial, {
    PortableRpcClient? rpc,
    VoiceCoreFailoverCallback? onCoreFailover,
  })  : _rpc = rpc,
        _onCoreFailover = onCoreFailover;

  /// Hard single-segment limits aligned with `BF-628` Rev3 §1.2 (`16s` / `< 720 KiB` << `960 KiB` M3 cap).
  static const int maxSegmentDurationSeconds = 16;
  static const int maxSessionDurationSeconds = 120;
  static const int defaultSampleRate = 16000;
  static const int maxPcmBytesPerSegment = 512000;
  static const int maxBase64CharsPerSegment = 720000;
  static const int maxPendingFailoverSegments = 3;

  static const Set<String> supportedFormats = <String>{
    'pcm16le',
    'wav',
    'webm',
    'mp3',
  };

  final PortableRpcClient? _rpc;
  final VoiceCoreFailoverCallback? _onCoreFailover;
  Future<VoiceAsrConfig?>? _inFlightLoad;
  final List<_PendingFailoverSegment> _pendingFailoverSegments =
      <_PendingFailoverSegment>[];
  final Set<String> _replayedSegmentKeys = <String>{};

  int get pendingFailoverSegmentCount => _pendingFailoverSegments.length;

  /// Clears bounded in-memory Layer-2 pending PCM buffers at recording session end.
  void clearPendingFailoverSegments() {
    _pendingFailoverSegments.clear();
  }

  @override
  void dispose() {
    _pendingFailoverSegments.clear();
    _replayedSegmentKeys.clear();
    super.dispose();
  }

  /// Applies a fetched `5720 voice.asr.config.get` payload during full core sync.
  void applyConfigResponse(Map<String, Object?> resp) {
    if (resp['ok'] == false || resp.containsKey('error_code')) {
      return;
    }
    state = state.copyWith(
      config: VoiceAsrConfig.fromJson(resp, fallback: state.config),
      loaded: true,
      loading: false,
      clearError: true,
    );
  }

  /// Fetches current sanitized ASR configuration via `5720 voice.asr.config.get`.
  Future<VoiceAsrConfig?> loadConfig() {
    final Future<VoiceAsrConfig?>? existing = _inFlightLoad;
    if (existing != null) {
      return existing;
    }
    final Future<VoiceAsrConfig?> run = _loadConfigInternal();
    _inFlightLoad = run;
    return run.whenComplete(() {
      if (identical(_inFlightLoad, run)) {
        _inFlightLoad = null;
      }
    });
  }

  Future<VoiceAsrConfig?> _loadConfigInternal() async {
    final PortableRpcClient? rpc = _rpc;
    if (rpc == null) {
      return null;
    }
    state = state.copyWith(loading: true, clearError: true);
    try {
      final Map<String, Object?> resp = await rpc.call(
        'voice.asr.config.get',
        const <String, Object?>{},
        linkId: BfRpcIds.voiceAsrConfigGet,
      );
      if (resp['ok'] == false || resp.containsKey('error_code')) {
        final String err = _extractError(resp, '读取语音识别配置失败');
        state = state.copyWith(loading: false, lastError: err);
        return null;
      }
      final VoiceAsrConfig cfg =
          VoiceAsrConfig.fromJson(resp, fallback: state.config);
      state = state.copyWith(
        config: cfg,
        loaded: true,
        loading: false,
        clearError: true,
      );
      return cfg;
    } on Object catch (err) {
      state = state.copyWith(loading: false, lastError: '读取语音识别配置失败：$err');
      return null;
    }
  }

  /// Persists ASR configuration & proxy routing via `5721 voice.asr.config.set` (`0x04`).
  Future<bool> saveConfig({
    bool? enabled,
    String? mode,
    String? endpointUrl,
    String? model,
    String? language,
    String? apiKey,
    bool clearApiKey = false,
    int? timeoutMs,
    bool? formatBullets,
    String? proxyDeviceId,
    String? proxyPolicy,
    List<String>? fallbackDeviceIds,
  }) async {
    final PortableRpcClient? rpc = _rpc;
    if (rpc == null) {
      state = state.copyWith(lastError: '未连接主设备，无法保存语音识别配置');
      return false;
    }
    final String? normalizedPolicy = proxyPolicy != null
        ? VoiceAsrConfig.normalizeProxyPolicy(proxyPolicy)
        : null;
    final Map<String, Object?> params = <String, Object?>{
      if (enabled != null) 'enabled': enabled,
      if (mode != null)
        'mode': mode.trim().toLowerCase() == 'cloud' ? 'cloud' : 'local',
      if (endpointUrl != null) 'endpoint_url': endpointUrl.trim(),
      if (model != null) 'model': model.trim(),
      if (language != null) 'language': language.trim(),
      if (timeoutMs != null && timeoutMs > 0) 'timeout_ms': timeoutMs,
      if (formatBullets != null) 'format_bullets': formatBullets,
      if (clearApiKey) 'clear_api_key': true,
      if (apiKey != null && apiKey.trim().isNotEmpty) 'api_key': apiKey.trim(),
      if (proxyDeviceId != null) 'proxy_device_id': proxyDeviceId.trim(),
      if (normalizedPolicy != null) 'proxy_policy': normalizedPolicy,
      if (fallbackDeviceIds != null)
        'fallback_device_ids': fallbackDeviceIds
            .map((String s) => s.trim())
            .where((String s) => s.isNotEmpty)
            .toList(growable: false),
    };

    state = state.copyWith(saving: true, clearError: true);
    try {
      final Map<String, Object?> resp = await rpc.callSensitive(
        BfRpcIds.voiceAsrConfigSet,
        'voice.asr.config.set',
        params,
      );
      if (resp['ok'] == false || resp.containsKey('error_code')) {
        state = state.copyWith(
          saving: false,
          lastError: _extractError(resp, '保存语音识别配置失败'),
        );
        return false;
      }
      final VoiceAsrConfig mergedFallback = state.config.copyWith(
        enabled: enabled,
        mode: mode,
        endpointUrl: endpointUrl?.trim(),
        model: model?.trim(),
        language: language?.trim(),
        timeoutMs: timeoutMs,
        formatBullets: formatBullets,
        proxyDeviceId: proxyDeviceId?.trim(),
        proxyPolicy: normalizedPolicy,
        fallbackDeviceIds: fallbackDeviceIds,
        hasApiKey: clearApiKey
            ? false
            : ((apiKey != null && apiKey.trim().isNotEmpty)
                ? true
                : state.config.hasApiKey),
      );
      state = state.copyWith(
        config: VoiceAsrConfig.fromJson(resp, fallback: mergedFallback),
        loaded: true,
        saving: false,
        clearError: true,
      );
      return true;
    } on Object catch (err) {
      state = state.copyWith(saving: false, lastError: '保存语音识别配置失败：$err');
      return false;
    }
  }

  /// Probes configured (or overridden) ASR proxy host via `5722 voice.asr.test`.
  Future<VoiceAsrTestResult> testConnection({
    String? endpointUrl,
    String? model,
    String? language,
    int? timeoutMs,
    String? proxyDeviceId,
  }) async {
    final PortableRpcClient? rpc = _rpc;
    if (rpc == null) {
      const VoiceAsrTestResult res = VoiceAsrTestResult(
        ok: false,
        message: '未连接主设备，无法测试语音服务',
      );
      state = state.copyWith(lastTestResult: res, lastError: res.message);
      return res;
    }
    state = state.copyWith(testing: true, clearError: true);
    try {
      final Map<String, Object?> resp = await rpc.call(
        'voice.asr.test',
        <String, Object?>{
          if (endpointUrl != null && endpointUrl.trim().isNotEmpty)
            'endpoint_url': endpointUrl.trim(),
          if (model != null && model.trim().isNotEmpty) 'model': model.trim(),
          if (language != null && language.trim().isNotEmpty)
            'language': language.trim(),
          if (timeoutMs != null && timeoutMs > 0) 'timeout_ms': timeoutMs,
          if (proxyDeviceId != null && proxyDeviceId.trim().isNotEmpty)
            'proxy_device_id': proxyDeviceId.trim(),
        },
        linkId: BfRpcIds.voiceAsrTest,
      );
      final bool ok = resp['ok'] == true && !resp.containsKey('error_code');
      final int httpStatus = (resp['http_status'] as num?)?.toInt() ?? 0;
      final int latencyMs = (resp['latency_ms'] as num?)?.toInt() ?? 0;
      final String execDev =
          (resp['executed_on_device_id'] ?? '').toString().trim();
      final bool failoverUsed = resp['failover_used'] == true;
      final String failoverFrom =
          (resp['failover_from_device_id'] ?? '').toString().trim();
      final String message = (resp['message'] ??
              resp['error_message'] ??
              resp['error'] ??
              (ok ? '连通正常' : '连接测试失败'))
          .toString()
          .trim();
      final VoiceAsrTestResult res = VoiceAsrTestResult(
        ok: ok,
        httpStatus: httpStatus,
        latencyMs: latencyMs,
        message: message,
        executedOnDeviceId: execDev,
        failoverUsed: failoverUsed,
        failoverFromDeviceId: failoverFrom,
      );
      state = state.copyWith(
        testing: false,
        lastTestResult: res,
        lastError: ok ? null : message,
        clearError: ok,
      );
      return res;
    } on Object catch (err) {
      final VoiceAsrTestResult res = VoiceAsrTestResult(
        ok: false,
        message: '测试语音服务失败：$err',
      );
      state = state.copyWith(
        testing: false,
        lastTestResult: res,
        lastError: res.message,
      );
      return res;
    }
  }

  /// Proxies a single `<= 16s` audio segment (`< 720 KiB` Base64 << `960 KiB` M3 cap)
  /// strictly via `5723 voice.asr.transcribe` (ZERO client-direct ASR).
  /// Supports Layer-1 Core failover notices and Layer-2 `PrimaryConnector` multi-host
  /// desktop Core switch with bounded (<=3) 1x idempotent replay by [segSeq].
  Future<VoiceAsrTranscribeResult> transcribeSegment({
    required String audioB64,
    String format = 'pcm16le',
    int sampleRate = defaultSampleRate,
    String? language,
    String? prompt,
    String? endpointUrl,
    bool? formatBullets,
    String? proxyDeviceId,
    int? segSeq,
  }) async {
    final String trimmedB64 = audioB64.trim();
    if (trimmedB64.isEmpty) {
      return const VoiceAsrTranscribeResult(ok: false, errorMessage: '音频片段为空');
    }
    if (trimmedB64.length > maxBase64CharsPerSegment) {
      return const VoiceAsrTranscribeResult(
        ok: false,
        errorMessage: '单段语音超过 16 秒 / 720 KiB 帧上限，请缩短单句停顿后重试',
      );
    }
    final String normalizedFormat =
        supportedFormats.contains(format.trim().toLowerCase())
            ? format.trim().toLowerCase()
            : 'pcm16le';
    final PortableRpcClient? rpc = _rpc;
    if (rpc == null) {
      return const VoiceAsrTranscribeResult(
        ok: false,
        errorMessage: '当前无在线电脑可代理语音识别，请确认至少一台电脑在线',
      );
    }

    final Map<String, Object?> params = <String, Object?>{
      'audio_b64': trimmedB64,
      'format': normalizedFormat,
      'sample_rate': sampleRate > 0 ? sampleRate : defaultSampleRate,
      if (language != null && language.trim().isNotEmpty)
        'language': language.trim(),
      if (prompt != null && prompt.trim().isNotEmpty) 'prompt': prompt.trim(),
      if (endpointUrl != null && endpointUrl.trim().isNotEmpty)
        'endpoint_url': endpointUrl.trim(),
      if (formatBullets != null) 'format_bullets': formatBullets,
      if (proxyDeviceId != null && proxyDeviceId.trim().isNotEmpty)
        'proxy_device_id': proxyDeviceId.trim(),
    };

    state = state.copyWith(transcribing: true, clearError: true);
    final Stopwatch asrSw = Stopwatch()..start();
    try {
      final Map<String, Object?> resp = await rpc.call(
        'voice.asr.transcribe',
        params,
        linkId: BfRpcIds.voiceAsrTranscribe,
      );
      return _finalizeTranscribeResponse(resp, elapsedMs: asrSw.elapsedMilliseconds);
    } on Object catch (err) {
      if (_isTransportDisconnectError(err) && _onCoreFailover != null) {
        final String dedupeKey =
            segSeq != null ? 'seq_$segSeq' : 'hash_${trimmedB64.hashCode}';
        if (!_replayedSegmentKeys.contains(dedupeKey)) {
          _bufferPendingSegment(dedupeKey, trimmedB64);
          try {
            final ({bool switched, String hostName, String deviceId}) sw =
                await _onCoreFailover();
            if (sw.switched) {
              _markReplayed(dedupeKey);
              final Map<String, Object?> retryResp = await rpc.call(
                'voice.asr.transcribe',
                params,
                linkId: BfRpcIds.voiceAsrTranscribe,
              );
              _removePendingSegment(dedupeKey);
              return _finalizeTranscribeResponse(
                retryResp,
                layer2HostName: sw.hostName,
                layer2DeviceId: sw.deviceId,
                elapsedMs: asrSw.elapsedMilliseconds,
              );
            }
          } on Object {
            // Fall through to clear offline message without ever calling ASR directly.
          }
          _removePendingSegment(dedupeKey);
          diagRecordAsrTranscribe(ok: false, ms: asrSw.elapsedMilliseconds, rc: -1, errName: 'NO_PROXY');
          const String offlineMsg = '当前无在线电脑可代理语音识别，请确认至少一台电脑在线';
          state = state.copyWith(transcribing: false, lastError: offlineMsg);
          return const VoiceAsrTranscribeResult(
            ok: false,
            errorMessage: offlineMsg,
          );
        }
      }
      final String errTag = err.toString().toUpperCase().contains('DM_OVERFLOW') ? 'DM_OVERFLOW' : 'RPC_ERR';
      diagRecordAsrTranscribe(ok: false, ms: asrSw.elapsedMilliseconds, rc: -1, errName: errTag);
      final String msg = _mapTranscribeException(err);
      state = state.copyWith(transcribing: false, lastError: msg);
      return VoiceAsrTranscribeResult(ok: false, errorMessage: msg);
    }
  }

  VoiceAsrTranscribeResult _finalizeTranscribeResponse(
    Map<String, Object?> resp, {
    String layer2HostName = '',
    String layer2DeviceId = '',
    int elapsedMs = 0,
  }) {
    if (resp['ok'] == false || resp.containsKey('error_code')) {
      final int rc = (resp['error_code'] as num?)?.toInt() ?? -1;
      final String err = _mapTranscribeErrorPayload(resp);
      diagRecordAsrTranscribe(ok: false, ms: elapsedMs, rc: rc, errName: 'ASR_ERR');
      state = state.copyWith(transcribing: false, lastError: err);
      return VoiceAsrTranscribeResult(ok: false, errorMessage: err);
    }
    final String execDev =
        (resp['executed_on_device_id'] ?? '').toString().trim();
    final String resolvedExecDev =
        execDev.isNotEmpty ? execDev : layer2DeviceId.trim();
    final bool l1Failover = resp['failover_used'] == true;
    final bool l2Failover = layer2HostName.trim().isNotEmpty ||
        layer2DeviceId.trim().isNotEmpty;
    final bool failoverUsed = l1Failover || l2Failover;
    final String failoverFrom =
        (resp['failover_from_device_id'] ?? '').toString().trim();

    String failoverNotice = '';
    if (failoverUsed) {
      final String toName = layer2HostName.trim().isNotEmpty
          ? layer2HostName.trim()
          : state.config.resolveDeviceName(resolvedExecDev);
      final String fromName = state.config.resolveDeviceName(failoverFrom);
      if (fromName.isNotEmpty && toName.isNotEmpty) {
        failoverNotice = '$fromName 不可达，语音识别已自动切换至 $toName';
      } else if (toName.isNotEmpty) {
        failoverNotice = '语音代理已切换至 $toName';
      } else {
        failoverNotice = '语音代理已自动切换至其他在线电脑';
      }
    }

    final VoiceAsrConfig nextCfg = resolvedExecDev.isNotEmpty
        ? state.config.copyWith(activeProxyDeviceId: resolvedExecDev)
        : state.config;
    final VoiceAsrTranscribeResult res = VoiceAsrTranscribeResult(
      ok: true,
      text: (resp['text'] ?? '').toString(),
      rawText: (resp['raw_text'] ?? resp['text'] ?? '').toString(),
      latencyMs: (resp['latency_ms'] as num?)?.toInt() ?? 0,
      model: (resp['model'] ?? '').toString(),
      executedOnDeviceId: resolvedExecDev,
      failoverUsed: failoverUsed,
      failoverFromDeviceId: failoverFrom,
      failoverNotice: failoverNotice,
    );
    diagRecordAsrTranscribe(ok: true, ms: res.latencyMs > 0 ? res.latencyMs : elapsedMs, execDev: resolvedExecDev, failover: failoverUsed, fromDev: failoverFrom, toDev: resolvedExecDev);
    state = state.copyWith(
      config: nextCfg,
      transcribing: false,
      lastFailoverNotice: failoverNotice.isNotEmpty ? failoverNotice : null,
      clearFailoverNotice: failoverNotice.isEmpty,
      clearError: true,
    );
    return res;
  }

  /// Encodes raw 16kHz mono `pcm16le` bytes (`<= 16s` / `512KB`) and proxies via `5723`.
  Future<VoiceAsrTranscribeResult> transcribePcm16Bytes(
    Uint8List pcmBytes, {
    int sampleRate = defaultSampleRate,
    String? language,
    String? prompt,
    bool? formatBullets,
    String? proxyDeviceId,
    int? segSeq,
  }) {
    if (pcmBytes.isEmpty) {
      return Future<VoiceAsrTranscribeResult>.value(
        const VoiceAsrTranscribeResult(ok: false, errorMessage: '音频片段为空'),
      );
    }
    if (pcmBytes.length > maxPcmBytesPerSegment) {
      return Future<VoiceAsrTranscribeResult>.value(
        const VoiceAsrTranscribeResult(
          ok: false,
          errorMessage: '单段 PCM 超过 16 秒（512KB）上限，请分段转写',
        ),
      );
    }
    return transcribeSegment(
      audioB64: base64Encode(pcmBytes),
      format: 'pcm16le',
      sampleRate: sampleRate,
      language: language,
      prompt: prompt,
      formatBullets: formatBullets,
      proxyDeviceId: proxyDeviceId,
      segSeq: segSeq,
    );
  }

  void _bufferPendingSegment(String key, String b64) {
    _pendingFailoverSegments
        .removeWhere((_PendingFailoverSegment s) => s.dedupeKey == key);
    _pendingFailoverSegments
        .add(_PendingFailoverSegment(dedupeKey: key, audioB64: b64));
    while (_pendingFailoverSegments.length > maxPendingFailoverSegments) {
      _pendingFailoverSegments.removeAt(0);
    }
  }

  void _removePendingSegment(String key) {
    _pendingFailoverSegments
        .removeWhere((_PendingFailoverSegment s) => s.dedupeKey == key);
  }

  void _markReplayed(String key) {
    _replayedSegmentKeys.add(key);
    while (_replayedSegmentKeys.length > 32) {
      _replayedSegmentKeys.remove(_replayedSegmentKeys.first);
    }
  }

  static bool _isTransportDisconnectError(Object err) {
    final String lower = err.toString().toLowerCase();
    if (lower.contains('400') ||
        lower.contains('401') ||
        lower.contains('403') ||
        lower.contains('422') ||
        lower.contains('unauthorized') ||
        lower.contains('invalid')) {
      return false;
    }
    return lower.contains('socket') ||
        lower.contains('disconnect') ||
        lower.contains('connection') ||
        lower.contains('closed') ||
        lower.contains('timeout') ||
        lower.contains('timed out') ||
        lower.contains('not connected') ||
        lower.contains('unreachable') ||
        lower.contains('broken pipe') ||
        lower.contains('reset by peer');
  }

  static String _mapTranscribeErrorPayload(Map<String, Object?> resp) {
    final String raw = _extractError(resp, '语音转写失败，请检查设置-通用中的语音服务');
    final String upper = raw.toUpperCase();
    if (upper.contains('DM_OVERFLOW') || upper.contains('OVERFLOW')) {
      return '单段语音超出传输上限（960 KiB），请缩短单句停顿后重试';
    }
    if (upper.contains('PINNED') && upper.contains('OFFLINE')) {
      return '首选语音代理主机已离线，请切换主机或开启自动切换';
    }
    if (upper.contains('NO_ONLINE') || upper.contains('NO_PROXY')) {
      return '当前无在线电脑可代理语音识别，请确认至少一台电脑在线';
    }
    return raw;
  }

  static String _mapTranscribeException(Object err) {
    final String raw = err.toString();
    if (raw.toUpperCase().contains('DM_OVERFLOW')) {
      return '单段语音超出传输上限（960 KiB），请缩短单句停顿后重试';
    }
    return '语音转写失败：$raw';
  }

  static String _extractError(Map<String, Object?> resp, String fallback) {
    final Object? raw = resp['error_message'] ?? resp['error'] ?? resp['message'];
    if (raw != null && raw.toString().trim().isNotEmpty) {
      return raw.toString().trim();
    }
    return fallback;
  }
}

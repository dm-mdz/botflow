/// Data models for `BF-500` / `BF-628` portable voice ASR configuration,
/// cluster proxy routing (`5720..5723`), and Layer-2 failover (`BF-ARCH-05` split).
library;

/// Candidate desktop proxy node returned by `5720 voice.asr.config.get` (`BF-628` Rev3 §1.3B).
class VoiceProxyCandidate {
  const VoiceProxyCandidate({
    required this.deviceId,
    required this.name,
    this.online = false,
    this.isPrimary = false,
    this.isLocal = false,
    this.hasApiKey = false,
    this.localAsrReady = false,
  });

  final String deviceId;
  final String name;
  final bool online;
  final bool isPrimary;
  final bool isLocal;
  final bool hasApiKey;
  final bool localAsrReady;

  String get displayName => name.trim().isNotEmpty ? name.trim() : deviceId;

  static VoiceProxyCandidate? tryFromJson(Map<Object?, Object?> json) {
    final String id = (json['device_id'] ?? '').toString().trim();
    if (id.isEmpty) {
      return null;
    }
    return VoiceProxyCandidate(
      deviceId: id,
      name: (json['name'] ?? id).toString().trim(),
      online: json['online'] == true,
      isPrimary: json['is_primary'] == true,
      isLocal: json['is_local'] == true,
      hasApiKey: json['has_api_key'] == true,
      localAsrReady: json['local_asr_ready'] == true,
    );
  }
}

/// Sanitized ASR configuration mirrored from primary `5720 voice.asr.config.get` /
/// `5721 voice.asr.config.set`. Never retains plaintext API keys in memory or storage.
class VoiceAsrConfig {
  const VoiceAsrConfig({
    this.enabled = false,
    this.mode = 'local',
    this.endpointUrl = '',
    this.model = '',
    this.language = 'auto',
    this.hasApiKey = false,
    this.timeoutMs = 15000,
    this.formatBullets = false,
    this.proxyDeviceId = '',
    this.proxyPolicy = defaultProxyPolicy,
    this.fallbackDeviceIds = const <String>[],
    this.activeProxyDeviceId = '',
    this.proxyCandidates = const <VoiceProxyCandidate>[],
  });

  static const String policyAutoFailover = 'auto_failover';
  static const String policyPinned = 'pinned';
  static const String defaultProxyPolicy = policyAutoFailover;

  final bool enabled;

  /// `'local'` | `'cloud'`
  final String mode;
  final String endpointUrl;
  final String model;
  final String language;
  final bool hasApiKey;
  final int timeoutMs;
  final bool formatBullets;

  /// `BF-628` Rev3 §1.3B proxy routing fields (100% aligned with `#23311`):
  /// `""` = auto-select online desktop; otherwise preferred desktop `device_id`.
  final String proxyDeviceId;

  /// `'auto_failover'` (default) | `'pinned'`
  final String proxyPolicy;
  final List<String> fallbackDeviceIds;
  final String activeProxyDeviceId;
  final List<VoiceProxyCandidate> proxyCandidates;

  bool get autoFailover => proxyPolicy != policyPinned;

  static String normalizeProxyPolicy(
    Object? raw, {
    String fallback = defaultProxyPolicy,
  }) {
    final String v = (raw ?? fallback).toString().trim().toLowerCase();
    return v == policyPinned ? policyPinned : policyAutoFailover;
  }

  String resolveDeviceName(String deviceId) {
    final String trimmed = deviceId.trim();
    if (trimmed.isEmpty) {
      return '';
    }
    for (final VoiceProxyCandidate c in proxyCandidates) {
      if (c.deviceId == trimmed) {
        return c.displayName;
      }
    }
    return trimmed;
  }

  factory VoiceAsrConfig.fromJson(
    Map<String, Object?> json, {
    VoiceAsrConfig fallback = const VoiceAsrConfig(),
  }) {
    final String rawMode =
        (json['mode'] ?? fallback.mode).toString().trim().toLowerCase();
    final String normalizedMode = rawMode == 'cloud' ? 'cloud' : 'local';
    final int parsedTimeout =
        (json['timeout_ms'] as num?)?.toInt() ?? fallback.timeoutMs;

    List<String> parsedFallbacks = fallback.fallbackDeviceIds;
    if (json.containsKey('fallback_device_ids')) {
      final Object? rawFb = json['fallback_device_ids'];
      if (rawFb is List<Object?>) {
        parsedFallbacks = List<String>.unmodifiable(
          rawFb
              .map((Object? e) => (e ?? '').toString().trim())
              .where((String s) => s.isNotEmpty),
        );
      } else {
        parsedFallbacks = const <String>[];
      }
    }

    List<VoiceProxyCandidate> parsedCandidates = fallback.proxyCandidates;
    if (json.containsKey('proxy_candidates')) {
      final Object? rawCand = json['proxy_candidates'];
      if (rawCand is List<Object?>) {
        final List<VoiceProxyCandidate> list = <VoiceProxyCandidate>[];
        for (final Object? item in rawCand) {
          if (item is Map<Object?, Object?>) {
            final VoiceProxyCandidate? parsed =
                VoiceProxyCandidate.tryFromJson(item);
            if (parsed != null) {
              list.add(parsed);
            }
          }
        }
        parsedCandidates = List<VoiceProxyCandidate>.unmodifiable(list);
      } else {
        parsedCandidates = const <VoiceProxyCandidate>[];
      }
    }

    return VoiceAsrConfig(
      enabled: json['enabled'] is bool
          ? json['enabled']! as bool
          : fallback.enabled,
      mode: normalizedMode,
      endpointUrl: json.containsKey('endpoint_url')
          ? (json['endpoint_url'] ?? '').toString().trim()
          : fallback.endpointUrl,
      model: json.containsKey('model')
          ? (json['model'] ?? '').toString().trim()
          : fallback.model,
      language: json.containsKey('language')
          ? ((json['language'] ?? 'auto').toString().trim().isEmpty
              ? 'auto'
              : (json['language'] ?? 'auto').toString().trim())
          : fallback.language,
      hasApiKey: json['has_api_key'] is bool
          ? json['has_api_key']! as bool
          : fallback.hasApiKey,
      timeoutMs: parsedTimeout > 0 ? parsedTimeout : fallback.timeoutMs,
      formatBullets: json['format_bullets'] is bool
          ? json['format_bullets']! as bool
          : fallback.formatBullets,
      proxyDeviceId: json.containsKey('proxy_device_id')
          ? (json['proxy_device_id'] ?? '').toString().trim()
          : fallback.proxyDeviceId,
      proxyPolicy: json.containsKey('proxy_policy')
          ? normalizeProxyPolicy(
              json['proxy_policy'],
              fallback: fallback.proxyPolicy,
            )
          : fallback.proxyPolicy,
      fallbackDeviceIds: parsedFallbacks,
      activeProxyDeviceId: json.containsKey('active_proxy_device_id')
          ? (json['active_proxy_device_id'] ?? '').toString().trim()
          : fallback.activeProxyDeviceId,
      proxyCandidates: parsedCandidates,
    );
  }

  VoiceAsrConfig copyWith({
    bool? enabled,
    String? mode,
    String? endpointUrl,
    String? model,
    String? language,
    bool? hasApiKey,
    int? timeoutMs,
    bool? formatBullets,
    String? proxyDeviceId,
    String? proxyPolicy,
    List<String>? fallbackDeviceIds,
    String? activeProxyDeviceId,
    List<VoiceProxyCandidate>? proxyCandidates,
  }) {
    return VoiceAsrConfig(
      enabled: enabled ?? this.enabled,
      mode: mode ?? this.mode,
      endpointUrl: endpointUrl ?? this.endpointUrl,
      model: model ?? this.model,
      language: language ?? this.language,
      hasApiKey: hasApiKey ?? this.hasApiKey,
      timeoutMs: timeoutMs ?? this.timeoutMs,
      formatBullets: formatBullets ?? this.formatBullets,
      proxyDeviceId: proxyDeviceId ?? this.proxyDeviceId,
      proxyPolicy: proxyPolicy ?? this.proxyPolicy,
      fallbackDeviceIds: fallbackDeviceIds ?? this.fallbackDeviceIds,
      activeProxyDeviceId: activeProxyDeviceId ?? this.activeProxyDeviceId,
      proxyCandidates: proxyCandidates ?? this.proxyCandidates,
    );
  }
}

/// Connectivity probe result returned by `5722 voice.asr.test`.
class VoiceAsrTestResult {
  const VoiceAsrTestResult({
    required this.ok,
    this.httpStatus = 0,
    this.latencyMs = 0,
    this.message = '',
    this.executedOnDeviceId = '',
    this.failoverUsed = false,
    this.failoverFromDeviceId = '',
  });

  final bool ok;
  final int httpStatus;
  final int latencyMs;
  final String message;
  final String executedOnDeviceId;
  final bool failoverUsed;
  final String failoverFromDeviceId;
}

/// Single-segment transcription result returned by `5723 voice.asr.transcribe`.
class VoiceAsrTranscribeResult {
  const VoiceAsrTranscribeResult({
    required this.ok,
    this.text = '',
    this.rawText = '',
    this.latencyMs = 0,
    this.model = '',
    this.errorMessage = '',
    this.executedOnDeviceId = '',
    this.failoverUsed = false,
    this.failoverFromDeviceId = '',
    this.failoverNotice = '',
  });

  final bool ok;
  final String text;
  final String rawText;
  final int latencyMs;
  final String model;
  final String errorMessage;
  final String executedOnDeviceId;
  final bool failoverUsed;
  final String failoverFromDeviceId;
  final String failoverNotice;
}

/// Layer-2 Portable `PrimaryConnector` multi-host failover callback (`BF-628` §1.3A).
typedef VoiceCoreFailoverCallback = Future<
    ({bool switched, String hostName, String deviceId})> Function();

/// Unified Riverpod state for `BF-500` / `BF-628` portable voice ASR configuration & RPC proxy.
class VoiceAsrState {
  const VoiceAsrState({
    this.config = const VoiceAsrConfig(),
    this.loaded = false,
    this.loading = false,
    this.saving = false,
    this.testing = false,
    this.transcribing = false,
    this.lastTestResult,
    this.lastFailoverNotice,
    this.lastError,
  });

  const VoiceAsrState.empty() : this();

  final VoiceAsrConfig config;
  final bool loaded;
  final bool loading;
  final bool saving;
  final bool testing;
  final bool transcribing;
  final VoiceAsrTestResult? lastTestResult;
  final String? lastFailoverNotice;
  final String? lastError;

  VoiceAsrState copyWith({
    VoiceAsrConfig? config,
    bool? loaded,
    bool? loading,
    bool? saving,
    bool? testing,
    bool? transcribing,
    VoiceAsrTestResult? lastTestResult,
    bool clearTestResult = false,
    String? lastFailoverNotice,
    bool clearFailoverNotice = false,
    String? lastError,
    bool clearError = false,
  }) {
    return VoiceAsrState(
      config: config ?? this.config,
      loaded: loaded ?? this.loaded,
      loading: loading ?? this.loading,
      saving: saving ?? this.saving,
      testing: testing ?? this.testing,
      transcribing: transcribing ?? this.transcribing,
      lastTestResult:
          clearTestResult ? null : (lastTestResult ?? this.lastTestResult),
      lastFailoverNotice: clearFailoverNotice
          ? null
          : (lastFailoverNotice ?? this.lastFailoverNotice),
      lastError: clearError ? null : (lastError ?? this.lastError),
    );
  }
}

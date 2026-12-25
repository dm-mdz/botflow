import 'dart:async';

import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../diag/client_diag_ring.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/gen/vendors.gen.dart';
import '../proto/primary_connector.dart';
import 'catalog_models_types.dart';
import 'model_tier_aggregator.dart';

export 'catalog_models_types.dart';

/// Manages live `7937 catalog.list` vendor/model hydration & `TOPIC_ACCT`
/// `catalog_models_updated` live refreshes (including per-device `BF-658`).
class CatalogModelsNotifier extends StateNotifier<CatalogModelsState> {
  CatalogModelsNotifier(
    super.initial, {
    PortableRpcClient? rpc,
    Duration forceRefreshFallbackTimeout = kForceRefreshFallbackTimeout,
  })  : _rpc = rpc,
        _forceRefreshFallbackTimeout = forceRefreshFallbackTimeout;

  static const Duration kForceRefreshFallbackTimeout = Duration(seconds: 15);

  final PortableRpcClient? _rpc;
  final Duration _forceRefreshFallbackTimeout;
  bool _pendingRefresh = false;
  final Set<String> _loadingDevices = <String>{};
  final Set<String> _pendingDevices = <String>{};
  Map<String, Object?>? _lastAcctPushPayload;
  Timer? _forceRefreshFallbackTimer;
  Set<String>? _preRefreshModelKeys;
  String _forceRefreshScopeDev = '';

  @override
  void dispose() {
    _cancelForceRefreshTimer();
    super.dispose();
  }

  void _cancelForceRefreshTimer() {
    _forceRefreshFallbackTimer?.cancel();
    _forceRefreshFallbackTimer = null;
  }

  Set<String> _collectModelKeys({String? deviceId}) {
    final Map<String, LiveVendorOverlay> map =
        state.snapshotForDevice(deviceId)?.overlaysByVendor ??
            state.overlaysByVendor;
    final Set<String> keys = <String>{};
    for (final LiveVendorOverlay ov in map.values) {
      for (final VendorModelSpec m in ov.models) {
        keys.add('${ov.vendorId}:${m.id.toLowerCase()}');
      }
    }
    return keys;
  }

  String _settleForceRefreshStatus({String? deviceId}) {
    _cancelForceRefreshTimer();
    final Set<String>? prevKeys = _preRefreshModelKeys;
    _preRefreshModelKeys = null;
    final String scopeDev =
        (deviceId ?? _forceRefreshScopeDev).trim();
    _forceRefreshScopeDev = '';
    int newCount = 0;
    if (prevKeys != null) {
      final Set<String> nextKeys = _collectModelKeys(
        deviceId: scopeDev.isNotEmpty ? scopeDev : null,
      );
      for (final String k in nextKeys) {
        if (!prevKeys.contains(k)) newCount += 1;
      }
    }
    final String hint =
        newCount > 0 ? '发现 $newCount 个新模型' : '模型列表已是最新';
    if (mounted) {
      state = state.copyWith(refreshing: false, refreshHint: hint);
    }
    return hint;
  }

  static int _readInt(Object? raw, {int fallback = 0}) {
    if (raw is int) {
      return raw;
    }
    if (raw is num) {
      return raw.round();
    }
    if (raw is String) {
      return int.tryParse(raw.trim()) ?? fallback;
    }
    return fallback;
  }

  static bool? _readOptBool(Object? raw) {
    if (raw is bool) {
      return raw;
    }
    if (raw is num) {
      return raw != 0;
    }
    return null;
  }

  static VendorModelSpec? _parseModelRow(Map<Object?, Object?> raw) {
    final String id = (raw['id'] ?? raw['model_id'] ?? '').toString().trim();
    if (id.isEmpty) {
      return null;
    }
    final String rawName =
        (raw['display_name'] ?? raw['displayName'] ?? raw['name'] ?? '')
            .toString()
            .trim();
    final int ctxWindow =
        _readInt(raw['context_window'] ?? raw['contextWindow']);
    final int maxOut =
        _readInt(raw['max_output_tokens'] ?? raw['maxOutputTokens']);
    final bool vision = _readOptBool(raw['supports_vision']) ?? true;
    final bool reasoning = _readOptBool(raw['supports_reasoning']) ?? true;
    return VendorModelSpec(
      id: id,
      displayName: rawName.isNotEmpty ? rawName : id,
      contextWindow: ctxWindow > 0 ? ctxWindow : 200000,
      maxOutputTokens: maxOut > 0 ? maxOut : 32768,
      supportsVision: vision,
      supportsReasoning: reasoning,
      priceInputPerM: 0.0,
      priceOutputPerM: 0.0,
      priceCacheReadPerM: 0.0,
      priceCacheCreatePerM: 0.0,
    );
  }

  static List<String> _parseStringList(Object? raw) {
    if (raw is! List<Object?>) {
      return const <String>[];
    }
    final List<String> out = <String>[];
    for (final Object? entry in raw) {
      final String clean = (entry ?? '').toString().trim().toLowerCase();
      if (clean.isNotEmpty && !out.contains(clean)) {
        out.add(clean);
      }
    }
    return out;
  }

  /// Hydrates live vendor/model metadata from a `7937 catalog.list` response.
  void applyCatalogListResponse(
    Map<String, Object?> resp, {
    String? requestedDeviceId,
  }) {
    if (resp['ok'] == false) {
      return;
    }
    final Object? rawModels = resp['models'];
    final Object? rawVendors = resp['vendors'];
    if (rawModels is! List<Object?> && rawVendors is! List<Object?>) {
      return;
    }

    final Map<String, List<VendorModelSpec>> modelsByVendor =
        <String, List<VendorModelSpec>>{};
    final Map<String, Set<String>> seenModelIds = <String, Set<String>>{};

    void addModel(String vendorRaw, Map<Object?, Object?> row) {
      final String vid = normalizeCatalogVendorId(vendorRaw);
      if (vid.isEmpty) {
        return;
      }
      final VendorModelSpec? spec = _parseModelRow(row);
      if (spec == null) {
        return;
      }
      final Set<String> seen =
          seenModelIds.putIfAbsent(vid, () => <String>{});
      if (seen.add(spec.id.toLowerCase())) {
        modelsByVendor.putIfAbsent(vid, () => <VendorModelSpec>[]).add(spec);
      }
    }

    if (rawModels is List<Object?>) {
      for (final Object? entry in rawModels) {
        if (entry is Map<Object?, Object?>) {
          addModel((entry['vendor'] ?? entry['vendor_id'] ?? '').toString(), entry);
        }
      }
    }

    final Map<String, LiveVendorOverlay> overlays =
        <String, LiveVendorOverlay>{};

    if (rawVendors is List<Object?>) {
      for (final Object? entry in rawVendors) {
        if (entry is! Map<Object?, Object?>) {
          continue;
        }
        final String vid = normalizeCatalogVendorId(
          (entry['id'] ?? entry['vendor'] ?? '').toString(),
        );
        if (vid.isEmpty) {
          continue;
        }
        final Object? nestedModels = entry['live_models'] ?? entry['models'];
        if (nestedModels is List<Object?>) {
          for (final Object? m in nestedModels) {
            if (m is Map<Object?, Object?>) {
              addModel(vid, m);
            } else if (m is String && m.trim().isNotEmpty) {
              addModel(vid, <Object?, Object?>{'id': m.trim()});
            }
          }
        }
        final List<VendorModelSpec> list =
            modelsByVendor[vid] ?? const <VendorModelSpec>[];
        final bool isLive =
            (_readOptBool(entry['models_live']) ?? false) || list.isNotEmpty;
        final String defModel =
            (entry['default_model'] ?? entry['defaultModel'] ?? '')
                .toString()
                .trim();
        final List<String> thoughtLevels = _parseStringList(
          entry['thought_levels'] ??
              entry['reasoning_tiers'] ??
              entry['efforts'],
        );
        final String curThought =
            (entry['current_thought_level'] ?? '').toString().trim().toLowerCase();
        final String rawLabel = (entry['label'] ?? '').toString().trim();

        overlays[vid] = LiveVendorOverlay(
          vendorId: vid,
          models: List<VendorModelSpec>.unmodifiable(list),
          defaultModel: isLive ? defModel : '',
          modelsLive: isLive,
          thoughtLevels: List<String>.unmodifiable(thoughtLevels),
          currentThoughtLevel: curThought,
          label: rawLabel.isNotEmpty ? rawLabel : null,
          capExtraDirs: _readOptBool(entry['cap_extra_dirs']),
          capAudio: _readOptBool(entry['cap_audio']),
          capResume: _readOptBool(entry['cap_resume']),
        );
      }
    }

    // Ensure vendors that only appeared in top-level `models[]` still get overlays.
    for (final MapEntry<String, List<VendorModelSpec>> e
        in modelsByVendor.entries) {
      overlays.putIfAbsent(
        e.key,
        () => LiveVendorOverlay(
          vendorId: e.key,
          models: List<VendorModelSpec>.unmodifiable(e.value),
          defaultModel: e.value.isNotEmpty ? e.value.first.id : '',
          modelsLive: e.value.isNotEmpty,
        ),
      );
    }

    if (!mounted) {
      return;
    }
    final Map<String, LiveVendorOverlay> unmodOverlays =
        Map<String, LiveVendorOverlay>.unmodifiable(overlays);
    final String reqDev = (requestedDeviceId ?? '').trim();
    final String respTargetDev = (resp['target_device_id'] ?? resp['device_id'] ?? '')
        .toString()
        .trim();
    final String resolvedDevKey = reqDev.isNotEmpty ? reqDev : respTargetDev;
    final String rawSource = (resp['catalog_source'] ?? '').toString().trim();
    final String catalogSource = const <String>{
      'local',
      'peer_proxy',
      'primary_fallback',
      'static_fallback',
    }.contains(rawSource)
        ? rawSource
        : (unmodOverlays.isNotEmpty ? 'local' : 'static_fallback');
    final bool targetOffline = resp['target_offline'] == true;
    final int totalModels = overlays.values.fold<int>(
      0,
      (int acc, LiveVendorOverlay ov) => acc + ov.models.length,
    );

    Map<String, DeviceCatalogSnapshot> nextByDev = state.byDeviceId;
    if (resolvedDevKey.isNotEmpty) {
      nextByDev = Map<String, DeviceCatalogSnapshot>.from(state.byDeviceId)
        ..[resolvedDevKey] = DeviceCatalogSnapshot(
          deviceId: resolvedDevKey,
          overlaysByVendor: unmodOverlays,
          catalogSource: catalogSource,
          targetOffline: targetOffline,
          loaded: true,
          updatedAtMs: DateTime.now().millisecondsSinceEpoch,
        );
      nextByDev = Map<String, DeviceCatalogSnapshot>.unmodifiable(nextByDev);
    }

    clientDiagRing.record(
      DiagMod.cliPush,
      6,
      'CATALOG_SYNC',
      fields: <String, Object?>{
        'exec_dev': resolvedDevKey.isNotEmpty ? resolvedDevKey : 'local',
        'count': totalModels,
        'state': catalogSource,
      },
    );

    final bool isRemoteScoped = reqDev.isNotEmpty &&
        (catalogSource == 'peer_proxy' || catalogSource == 'primary_fallback');
    final bool updateDefault = !isRemoteScoped &&
        (reqDev.isEmpty ||
            !state.loaded ||
            catalogSource == 'local' ||
            (catalogSource == 'static_fallback' && !targetOffline));
    state = state.copyWith(
      overlaysByVendor: updateDefault ? unmodOverlays : state.overlaysByVendor,
      byDeviceId: nextByDev,
      loaded: state.loaded || updateDefault,
      clearError: true,
    );
  }

  /// Handles live `TOPIC_ACCT` pushes (`catalog_models_updated` /
  /// `catalog.models_updated`) mirroring Desktop `catalogStore.init()`.
  void applyAcctPush(Map<String, Object?> payload) {
    if (!mounted || identical(payload, _lastAcctPushPayload)) {
      return;
    }
    _lastAcctPushPayload = payload;
    final String pushDevId = (payload['device_id'] ?? payload['exec_device_id'] ?? '')
        .toString()
        .trim();
    if (payload['models'] is List<Object?> ||
        payload['vendors'] is List<Object?>) {
      applyCatalogListResponse(
        payload,
        requestedDeviceId: pushDevId.isNotEmpty ? pushDevId : null,
      );
      if (state.refreshing) {
        _settleForceRefreshStatus(
          deviceId: pushDevId.isNotEmpty ? pushDevId : null,
        );
      }
      return;
    }
    final String ev =
        (payload['event'] ?? payload['action'] ?? '').toString().trim().toLowerCase();
    if (ev == 'catalog_models_updated' || ev == 'catalog.models_updated') {
      final int modelCount = _readInt(payload['model_count']);
      clientDiagRing.record(
        DiagMod.cliPush,
        6,
        'CATALOG_PUSH',
        fields: <String, Object?>{
          'exec_dev': pushDevId.isNotEmpty ? pushDevId : 'local',
          'count': modelCount,
          'state': 'updated',
        },
      );
      final bool wasRefreshing = state.refreshing;
      if (wasRefreshing) {
        _cancelForceRefreshTimer();
      }
      final String targetDev = pushDevId.isNotEmpty
          ? pushDevId
          : _forceRefreshScopeDev;
      Future<void> finishAfterFetch() async {
        await refreshFromCatalog(
          deviceId: targetDev.isNotEmpty ? targetDev : null,
        );
        if (wasRefreshing && mounted) {
          _settleForceRefreshStatus(
            deviceId: targetDev.isNotEmpty ? targetDev : null,
          );
        }
      }
      if (targetDev.isNotEmpty) {
        unawaited(finishAfterFetch());
      } else if (state.loading) {
        _pendingRefresh = true;
        if (wasRefreshing) {
          _settleForceRefreshStatus();
        }
      } else {
        unawaited(finishAfterFetch());
      }
    }
  }

  /// Explicit `BF-686` force refresh (`7937 catalog.list {force: true}`),
  /// armed with a 15s one-shot safety timer cancelled on `catalog_models_updated`
  /// push or `dispose()`.
  Future<CatalogForceRefreshResult> forceRefreshCatalog({
    String? deviceId,
    String? vendor,
  }) async {
    if (!mounted) {
      return const CatalogForceRefreshResult(ok: false, message: '页面已关闭');
    }
    final PortableRpcClient? rpc = _rpc;
    if (rpc == null) {
      return const CatalogForceRefreshResult(ok: false, message: '未连接主设备');
    }
    if (state.refreshing) {
      return const CatalogForceRefreshResult(
        ok: true,
        probing: true,
        message: '正在刷新模型列表…',
      );
    }
    final String dev = (deviceId ?? '').trim();
    final String vend = normalizeCatalogVendorId(vendor ?? '');
    _preRefreshModelKeys = _collectModelKeys(deviceId: dev.isNotEmpty ? dev : null);
    _forceRefreshScopeDev = dev;
    _cancelForceRefreshTimer();
    state = state.copyWith(
      refreshing: true,
      clearRefreshHint: true,
      clearError: true,
    );
    try {
      final Map<String, Object?> params = <String, Object?>{
        'force': true,
        if (dev.isNotEmpty) 'device_id': dev,
        if (dev.isNotEmpty) 'exec_device_id': dev,
        if (vend.isNotEmpty) 'vendor': vend,
      };
      final Map<String, Object?> resp = await rpc.call(
        'catalog.list',
        params,
        linkId: BfRpcIds.catalogList,
      );
      if (!mounted) {
        return const CatalogForceRefreshResult(ok: false, message: '页面已关闭');
      }
      if (resp['ok'] == false || resp.containsKey('error_code')) {
        _preRefreshModelKeys = null;
        _forceRefreshScopeDev = '';
        final String err =
            (resp['error_message'] ?? resp['error'] ?? '刷新模型列表失败').toString();
        state = state.copyWith(refreshing: false, lastError: err);
        return CatalogForceRefreshResult(ok: false, message: err);
      }
      applyCatalogListResponse(resp, requestedDeviceId: dev.isNotEmpty ? dev : null);
      if (!mounted) {
        return const CatalogForceRefreshResult(ok: false);
      }
      final bool throttled = resp['throttled'] == true;
      final int retryAfterMs = _readInt(resp['retry_after_ms']);
      if (throttled) {
        _cancelForceRefreshTimer();
        _preRefreshModelKeys = null;
        _forceRefreshScopeDev = '';
        final int waitSec = ((retryAfterMs > 0 ? retryAfterMs : 1000) / 1000).ceil();
        final String hint = '刷新过快，约 $waitSec 秒后可重试';
        state = state.copyWith(refreshing: false, refreshHint: hint);
        return CatalogForceRefreshResult(
          ok: true,
          throttled: true,
          retryAfterMs: retryAfterMs,
          message: hint,
        );
      }
      final bool probing =
          resp['refresh_triggered'] == true || resp['probing'] == true;
      if (probing) {
        _forceRefreshFallbackTimer = Timer(_forceRefreshFallbackTimeout, () {
          if (!mounted) return;
          final String scope = _forceRefreshScopeDev;
          unawaited(
            refreshFromCatalog(deviceId: scope.isNotEmpty ? scope : null)
                .whenComplete(() {
              if (mounted && state.refreshing) {
                _settleForceRefreshStatus(
                  deviceId: scope.isNotEmpty ? scope : null,
                );
              }
            }),
          );
        });
        return const CatalogForceRefreshResult(
          ok: true,
          probing: true,
          message: '正在刷新模型列表…',
        );
      }
      final Set<String> prevKeys = _preRefreshModelKeys ?? const <String>{};
      final Set<String> nextKeys =
          _collectModelKeys(deviceId: dev.isNotEmpty ? dev : null);
      int newCount = 0;
      for (final String k in nextKeys) {
        if (!prevKeys.contains(k)) newCount += 1;
      }
      final String hint = _settleForceRefreshStatus(
        deviceId: dev.isNotEmpty ? dev : null,
      );
      return CatalogForceRefreshResult(
        ok: true,
        newCount: newCount,
        message: hint,
      );
    } on Object catch (err) {
      _cancelForceRefreshTimer();
      _preRefreshModelKeys = null;
      _forceRefreshScopeDev = '';
      if (!mounted) {
        return CatalogForceRefreshResult(ok: false, message: '$err');
      }
      final String msg = '刷新模型列表失败：$err';
      state = state.copyWith(refreshing: false, lastError: msg);
      return CatalogForceRefreshResult(ok: false, message: msg);
    }
  }

  /// Fetches live vendor/model catalog from primary `7937 catalog.list`,
  /// optionally routed to a specific Bot [deviceId] (`BF-658-MOBILE`).
  Future<bool> refreshFromCatalog({String? deviceId}) async {
    if (!mounted) {
      return false;
    }
    final PortableRpcClient? rpc = _rpc;
    if (rpc == null) {
      return false;
    }
    final String dev = (deviceId ?? '').trim();
    if (dev.isNotEmpty) {
      if (_loadingDevices.contains(dev)) {
        _pendingDevices.add(dev);
        return false;
      }
      _loadingDevices.add(dev);
    } else {
      if (state.loading) {
        _pendingRefresh = true;
        return false;
      }
      state = state.copyWith(loading: true, clearError: true);
    }
    try {
      final Map<String, Object?> params = dev.isNotEmpty
          ? <String, Object?>{'device_id': dev, 'exec_device_id': dev}
          : const <String, Object?>{};
      final Map<String, Object?> resp = await rpc.call(
        'catalog.list',
        params,
        linkId: BfRpcIds.catalogList,
      );
      if (!mounted) {
        return false;
      }
      if (resp['ok'] == false || resp.containsKey('error_code')) {
        if (dev.isEmpty) state = state.copyWith(loading: false);
        return false;
      }
      applyCatalogListResponse(resp, requestedDeviceId: dev.isNotEmpty ? dev : null);
      if (!mounted) {
        return false;
      }
      if (dev.isEmpty) state = state.copyWith(loading: false);
      return true;
    } on Object catch (err) {
      if (!mounted) {
        return false;
      }
      state = state.copyWith(
        loading: dev.isEmpty ? false : state.loading,
        lastError: '刷新实时模型目录失败：$err',
      );
      return false;
    } finally {
      if (dev.isNotEmpty) {
        _loadingDevices.remove(dev);
        if (_pendingDevices.remove(dev) && mounted) {
          unawaited(refreshFromCatalog(deviceId: dev));
        }
      } else {
        if (_pendingRefresh && mounted) {
          _pendingRefresh = false;
          unawaited(refreshFromCatalog());
        } else {
          _pendingRefresh = false;
        }
      }
    }
  }
}

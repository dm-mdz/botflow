import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';
import 'model_display_formatter.dart';

/// Canonical single-source-of-truth state for cross-device hidden models (`BF-483`).
///
/// Backed strictly by primary `catalog.list(7937)` (`hidden_model_keys`) and
/// `catalog.hidden_models.set(7938)` (persisted to `acct_asset` & synced across devices).
/// NEVER persisted to local `SecureStorageChannel`.
class ModelVisibilityState {
  const ModelVisibilityState({
    required this.hiddenModelKeys,
    this.loaded = false,
    this.saving = false,
    this.lastError,
  });

  const ModelVisibilityState.empty()
      : hiddenModelKeys = const <String>{},
        loaded = false,
        saving = false,
        lastError = null;

  /// Normalized `'vendor:model'` keys currently hidden across all clients.
  final Set<String> hiddenModelKeys;
  final bool loaded;
  final bool saving;
  final String? lastError;

  /// Canonical cross-device model visibility key (`vendorId:modelId`).
  static String makeKey(String vendorId, String modelId) {
    final String v = normalizeCatalogVendorId(vendorId);
    final String m = modelId.trim();
    if (v.isEmpty || m.isEmpty) {
      return '';
    }
    return '$v:$m';
  }

  /// Returns whether `(vendorId, modelId)` is visible in model pickers.
  bool isModelVisible(String vendorId, String modelId) {
    final String exact = makeKey(vendorId, modelId);
    if (exact.isEmpty) {
      return true;
    }
    if (hiddenModelKeys.contains(exact)) {
      return false;
    }
    final String lower = exact.toLowerCase();
    for (final String key in hiddenModelKeys) {
      if (key.toLowerCase() == lower) {
        return false;
      }
    }
    return true;
  }

  bool isModelHidden(String vendorId, String modelId) =>
      !isModelVisible(vendorId, modelId);

  List<String> get sortedHiddenKeys {
    final List<String> list = hiddenModelKeys.toList()..sort();
    return List<String>.unmodifiable(list);
  }

  ModelVisibilityState copyWith({
    Set<String>? hiddenModelKeys,
    bool? loaded,
    bool? saving,
    String? lastError,
    bool clearError = false,
  }) {
    return ModelVisibilityState(
      hiddenModelKeys: hiddenModelKeys ?? this.hiddenModelKeys,
      loaded: loaded ?? this.loaded,
      saving: saving ?? this.saving,
      lastError: clearError ? null : (lastError ?? this.lastError),
    );
  }
}

/// Manages `BF-483` cross-device model visibility via `7937 catalog.list` &
/// `7938 catalog.hidden_models.set` + `TOPIC_ACCT` live pushes.
class ModelVisibilityNotifier extends StateNotifier<ModelVisibilityState> {
  ModelVisibilityNotifier(super.initial, {PortableRpcClient? rpc}) : _rpc = rpc;

  final PortableRpcClient? _rpc;

  static Set<String> normalizeKeys(Iterable<Object?> raw) {
    final Set<String> out = <String>{};
    for (final Object? entry in raw) {
      if (entry == null) {
        continue;
      }
      final String trimmed = entry.toString().trim();
      if (trimmed.isEmpty) {
        continue;
      }
      final int colon = trimmed.indexOf(':');
      if (colon > 0 && colon < trimmed.length - 1) {
        final String vendor =
            normalizeCatalogVendorId(trimmed.substring(0, colon));
        final String model = trimmed.substring(colon + 1).trim();
        if (vendor.isNotEmpty && model.isNotEmpty) {
          out.add('$vendor:$model');
        }
      } else {
        out.add(trimmed);
      }
    }
    return Set<String>.unmodifiable(out);
  }

  /// Hydrates hidden model keys from a `catalog.list(7937)` or `7938` RPC response.
  void applyCatalogListResponse(Map<String, Object?> resp) {
    final Object? raw = resp['hidden_model_keys'] ?? resp['keys'];
    if (raw is List<Object?>) {
      state = state.copyWith(
        hiddenModelKeys: normalizeKeys(raw),
        loaded: true,
        clearError: true,
      );
    } else if (resp['ok'] != false && !state.loaded) {
      state = state.copyWith(loaded: true, clearError: true);
    }
  }

  /// Applies a live `TOPIC_ACCT` push emitted by `catalog_hidden_models_set` on primary.
  void applyAcctPush(Map<String, Object?> payload) {
    final Object? raw = payload['hidden_model_keys'] ?? payload['keys'];
    if (raw is List<Object?>) {
      state = state.copyWith(
        hiddenModelKeys: normalizeKeys(raw),
        loaded: true,
        clearError: true,
      );
    }
  }

  /// Fetches authoritative `hidden_model_keys` from `7937 catalog.list`.
  Future<bool> refreshFromCatalog() async {
    final PortableRpcClient? rpc = _rpc;
    if (rpc == null) {
      return false;
    }
    try {
      final Map<String, Object?> resp = await rpc.call(
        'catalog.list',
        const <String, Object?>{},
        linkId: BfRpcIds.catalogList,
      );
      if (resp['ok'] == false || resp.containsKey('error_code')) {
        return false;
      }
      applyCatalogListResponse(resp);
      return true;
    } on Object catch (err) {
      state = state.copyWith(lastError: '刷新模型目录失败：$err');
      return false;
    }
  }

  /// Replaces authoritative hidden model keys via `7938 catalog.hidden_models.set`
  /// with optimistic UI update and automatic rollback on failure.
  Future<bool> setHiddenModelKeys(Iterable<String> keys) async {
    final Set<String> prevKeys = state.hiddenModelKeys;
    final Set<String> normalized = normalizeKeys(keys);
    final List<String> wireList = normalized.toList()..sort();

    final PortableRpcClient? rpc = _rpc;
    if (rpc == null) {
      state = state.copyWith(lastError: '未连接主设备，无法同步隐藏模型配置');
      return false;
    }

    state = state.copyWith(
      hiddenModelKeys: normalized,
      loaded: true,
      saving: true,
      clearError: true,
    );

    try {
      final Map<String, Object?> resp = await rpc.call(
        'catalog.hidden_models.set',
        <String, Object?>{'keys': wireList},
        linkId: BfRpcIds.catalogHiddenModelsSet,
      );
      if (resp['ok'] == false || resp.containsKey('error_code')) {
        final String errMsg =
            (resp['error'] ?? resp['error_message'] ?? resp['message'] ?? '保存隐藏模型配置失败')
                .toString();
        state = state.copyWith(
          hiddenModelKeys: prevKeys,
          saving: false,
          lastError: errMsg,
        );
        return false;
      }
      final Object? respKeys = resp['hidden_model_keys'] ?? resp['keys'];
      final Set<String> authoritative =
          respKeys is List<Object?> ? normalizeKeys(respKeys) : normalized;
      state = state.copyWith(
        hiddenModelKeys: authoritative,
        loaded: true,
        saving: false,
        clearError: true,
      );
      return true;
    } on Object catch (err) {
      state = state.copyWith(
        hiddenModelKeys: prevKeys,
        saving: false,
        lastError: '保存隐藏模型配置失败：$err',
      );
      return false;
    }
  }

  /// Sets visibility of a single `(vendorId, modelId)` pair and syncs via `7938`.
  Future<bool> setModelVisible(
    String vendorId,
    String modelId,
    bool visible,
  ) {
    final String key = ModelVisibilityState.makeKey(vendorId, modelId);
    if (key.isEmpty) {
      return Future<bool>.value(false);
    }
    final Set<String> next = Set<String>.from(state.hiddenModelKeys);
    final String lower = key.toLowerCase();
    if (visible) {
      next.removeWhere((String existing) => existing.toLowerCase() == lower);
    } else {
      next.removeWhere((String existing) => existing.toLowerCase() == lower);
      next.add(key);
    }
    return setHiddenModelKeys(next);
  }

  /// Toggles visibility of a single `(vendorId, modelId)` pair via `7938`.
  Future<bool> toggleModelVisibility(String vendorId, String modelId) {
    final bool currentlyVisible = state.isModelVisible(vendorId, modelId);
    return setModelVisible(vendorId, modelId, !currentlyVisible);
  }
}

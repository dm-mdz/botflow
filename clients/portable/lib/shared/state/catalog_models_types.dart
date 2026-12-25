import '../proto/gen/vendors.gen.dart';
import 'model_tier_aggregator.dart';

/// Per-device model catalog snapshot (`BF-658-MOBILE`, aligned with BE Rev2 §5 wire strings).
class DeviceCatalogSnapshot {
  const DeviceCatalogSnapshot({
    required this.deviceId,
    required this.overlaysByVendor,
    this.catalogSource = 'local',
    this.targetOffline = false,
    this.loaded = true,
    this.updatedAtMs = 0,
  });

  final String deviceId;
  final Map<String, LiveVendorOverlay> overlaysByVendor;

  /// `'local' | 'peer_proxy' | 'primary_fallback' | 'static_fallback'`
  final String catalogSource;
  final bool targetOffline;
  final bool loaded;
  final int updatedAtMs;
}

/// Live per-vendor model & capability overlay hydrated from primary C11 core
/// `7937 catalog.list` (and live `TOPIC_ACCT` `catalog_models_updated` pushes).
class LiveVendorOverlay {
  const LiveVendorOverlay({
    required this.vendorId,
    this.models = const <VendorModelSpec>[],
    this.defaultModel = '',
    this.modelsLive = false,
    this.thoughtLevels = const <String>[],
    this.currentThoughtLevel = '',
    this.label,
    this.capExtraDirs,
    this.capAudio,
    this.capResume,
  });

  final String vendorId;
  final List<VendorModelSpec> models;
  final String defaultModel;
  final bool modelsLive;
  final List<String> thoughtLevels;
  final String currentThoughtLevel;
  final String? label;
  final bool? capExtraDirs;
  final bool? capAudio;
  final bool? capResume;

  bool get hasLiveModels => models.isNotEmpty;
}

/// Result of an explicit `7937 catalog.list(force: true)` refresh (`BF-686`).
class CatalogForceRefreshResult {
  const CatalogForceRefreshResult({
    required this.ok,
    this.newCount = 0,
    this.throttled = false,
    this.retryAfterMs = 0,
    this.probing = false,
    this.message = '',
  });

  final bool ok;
  final int newCount;
  final bool throttled;
  final int retryAfterMs;
  final bool probing;
  final String message;
}

/// Authoritative live model catalog state for Mobile (`BF-632`), aligned 1:1
/// with Desktop `clients/desktop/ui/src/stores/catalog.svelte.ts`.
class CatalogModelsState {
  const CatalogModelsState({
    required this.overlaysByVendor,
    this.byDeviceId = const <String, DeviceCatalogSnapshot>{},
    this.loaded = false,
    this.loading = false,
    this.refreshing = false,
    this.refreshHint,
    this.lastError,
  });

  const CatalogModelsState.empty()
      : overlaysByVendor = const <String, LiveVendorOverlay>{},
        byDeviceId = const <String, DeviceCatalogSnapshot>{},
        loaded = false,
        loading = false,
        refreshing = false,
        refreshHint = null,
        lastError = null;

  final Map<String, LiveVendorOverlay> overlaysByVendor;
  final Map<String, DeviceCatalogSnapshot> byDeviceId;
  final bool loaded;
  final bool loading;
  final bool refreshing;
  final String? refreshHint;
  final String? lastError;

  DeviceCatalogSnapshot? snapshotForDevice(String? deviceId) {
    final String key = (deviceId ?? '').trim();
    if (key.isEmpty) return null;
    return byDeviceId[key];
  }

  bool isDeviceOffline(String? deviceId) =>
      snapshotForDevice(deviceId)?.targetOffline ?? false;

  String catalogSourceFor(String? deviceId) =>
      snapshotForDevice(deviceId)?.catalogSource ??
      (loaded ? 'local' : 'static_fallback');

  bool hasLiveModels(String vendorId, {String? deviceId}) {
    final Map<String, LiveVendorOverlay> map =
        snapshotForDevice(deviceId)?.overlaysByVendor ?? overlaysByVendor;
    final LiveVendorOverlay? ov = map[normalizeCatalogVendorId(vendorId)];
    return ov != null && ov.models.isNotEmpty;
  }

  bool get hasAnyLiveModels =>
      overlaysByVendor.values.any((LiveVendorOverlay o) => o.models.isNotEmpty);

  /// Merges live `catalog.list` overlays onto [fallback] (`bfVendors`),
  /// scoping strictly to [deviceId] when per-device catalog has been hydrated (`BF-658`).
  List<VendorSpec> resolveVendors({
    List<VendorSpec> fallback = bfVendors,
    String? deviceId,
  }) {
    final DeviceCatalogSnapshot? devSnap = snapshotForDevice(deviceId);
    final Map<String, LiveVendorOverlay> activeOverlays =
        (devSnap != null && devSnap.loaded && devSnap.overlaysByVendor.isNotEmpty)
            ? devSnap.overlaysByVendor
            : overlaysByVendor;
    final bool isEffectiveLoaded = (devSnap != null && devSnap.loaded) || loaded;
    if (!isEffectiveLoaded || activeOverlays.isEmpty) {
      return fallback;
    }
    final bool anyLiveInMap =
        activeOverlays.values.any((LiveVendorOverlay o) => o.models.isNotEmpty);
    final List<VendorSpec> merged = <VendorSpec>[];
    final Set<String> seen = <String>{};
    for (final VendorSpec base in fallback) {
      final String id = base.id.toLowerCase();
      seen.add(id);
      final LiveVendorOverlay? ov = activeOverlays[id];
      if (ov == null) {
        merged.add(base);
        continue;
      }
      final bool clearStaleModels =
          ov.models.isEmpty && (ov.modelsLive || anyLiveInMap);
      final List<VendorModelSpec> models = ov.models.isNotEmpty
          ? ov.models
          : (clearStaleModels ? const <VendorModelSpec>[] : base.models);
      final String defaultModel = ov.defaultModel.isNotEmpty
          ? ov.defaultModel
          : (models.isNotEmpty
              ? models.first.id
              : (clearStaleModels ? '' : base.defaultModel));
      final List<String> reasoningTiers = ov.thoughtLevels.isNotEmpty
          ? ov.thoughtLevels
          : base.reasoningTiers;
      final String defaultTier = ov.currentThoughtLevel.isNotEmpty &&
              reasoningTiers.contains(ov.currentThoughtLevel)
          ? ov.currentThoughtLevel
          : (ov.thoughtLevels.isNotEmpty
              ? ov.thoughtLevels.first
              : base.defaultTier);
      merged.add(
        VendorSpec(
          id: base.id,
          enumId: base.enumId,
          label: (ov.label != null && ov.label!.isNotEmpty)
              ? ov.label!
              : base.label,
          shortLabel: base.shortLabel,
          exeName: base.exeName,
          capExtraDirs: ov.capExtraDirs ?? base.capExtraDirs,
          capAudio: ov.capAudio ?? base.capAudio,
          capResume: ov.capResume ?? base.capResume,
          supportsFast: base.supportsFast,
          serviceTiers: base.serviceTiers,
          usageIsCumulative: base.usageIsCumulative,
          inputIncludesCache: base.inputIncludesCache,
          defaultModel: defaultModel,
          reasoningTiers: List<String>.unmodifiable(reasoningTiers),
          defaultTier: defaultTier,
          defaultPermMode: base.defaultPermMode,
          permModes: base.permModes,
          models: List<VendorModelSpec>.unmodifiable(models),
        ),
      );
    }

    // Preserve any live vendor returned by core that isn't in static bfVendors.
    for (final LiveVendorOverlay ov in activeOverlays.values) {
      if (seen.contains(ov.vendorId) || ov.models.isEmpty) {
        continue;
      }
      final List<String> tiers = ov.thoughtLevels.isNotEmpty
          ? ov.thoughtLevels
          : const <String>['low', 'medium', 'high'];
      merged.add(
        VendorSpec(
          id: ov.vendorId,
          enumId: 0,
          label: (ov.label != null && ov.label!.isNotEmpty)
              ? ov.label!
              : ov.vendorId,
          shortLabel: (ov.label != null && ov.label!.isNotEmpty)
              ? ov.label!
              : ov.vendorId,
          exeName: ov.vendorId,
          capExtraDirs: ov.capExtraDirs ?? false,
          capAudio: ov.capAudio ?? false,
          capResume: ov.capResume ?? true,
          supportsFast: false,
          serviceTiers: const <String>[],
          usageIsCumulative: false,
          inputIncludesCache: false,
          defaultModel:
              ov.defaultModel.isNotEmpty ? ov.defaultModel : ov.models.first.id,
          reasoningTiers: List<String>.unmodifiable(tiers),
          defaultTier: ov.currentThoughtLevel.isNotEmpty &&
                  tiers.contains(ov.currentThoughtLevel)
              ? ov.currentThoughtLevel
              : tiers.first,
          defaultPermMode: 'default',
          permModes: bfVendors.first.permModes,
          models: List<VendorModelSpec>.unmodifiable(ov.models),
        ),
      );
    }
    return List<VendorSpec>.unmodifiable(merged);
  }

  /// Resolves a single [VendorSpec] by ID using live overlays with fallback.
  VendorSpec vendorSpecFor(
    String vendorId, {
    List<VendorSpec> fallback = bfVendors,
    String? deviceId,
  }) {
    final String norm = normalizeCatalogVendorId(vendorId);
    final List<VendorSpec> resolved =
        resolveVendors(fallback: fallback, deviceId: deviceId);
    for (final VendorSpec spec in resolved) {
      if (spec.id.toLowerCase() == norm) {
        return spec;
      }
    }
    return resolved.first;
  }

  CatalogModelsState copyWith({
    Map<String, LiveVendorOverlay>? overlaysByVendor,
    Map<String, DeviceCatalogSnapshot>? byDeviceId,
    bool? loaded,
    bool? loading,
    bool? refreshing,
    String? refreshHint,
    bool clearRefreshHint = false,
    String? lastError,
    bool clearError = false,
  }) {
    return CatalogModelsState(
      overlaysByVendor: overlaysByVendor ?? this.overlaysByVendor,
      byDeviceId: byDeviceId ?? this.byDeviceId,
      loaded: loaded ?? this.loaded,
      loading: loading ?? this.loading,
      refreshing: refreshing ?? this.refreshing,
      refreshHint: clearRefreshHint ? null : (refreshHint ?? this.refreshHint),
      lastError: clearError ? null : (lastError ?? this.lastError),
    );
  }
}

import type {
  BfUnifiedHostApi,
  HapticStyle,
  HostCapabilities,
  HostFormFactor,
  HostOpResult,
  HostPlatformKind,
  LegacyHostPlatformKind,
  MemoryPressureLevel,
  NativePreviewWebViewRequest,
  ViewportMetricsPayload,
} from './host_bridge_types';

export function normalizeHostPlatformKind(raw?: LegacyHostPlatformKind | string): HostPlatformKind {
  switch (raw) {
    case 'desktop':
      return 'desktop';
    case 'ios':
    case 'ipad':
      return 'ios';
    case 'android':
    case 'android_tablet':
      return 'android';
    case 'harmonyos':
      return 'harmonyos';
    case 'web':
      return 'web';
    default:
      return 'desktop';
  }
}

export function resolveHostFormFactor(raw?: BfUnifiedHostApi): HostFormFactor {
  if (
    raw?.formFactor === 'desktop' ||
    raw?.formFactor === 'tablet' ||
    raw?.formFactor === 'phone' ||
    raw?.formFactor === 'foldable'
  ) {
    return raw.formFactor;
  }
  if (raw?.hostPlatform === 'ipad' || raw?.hostPlatform === 'android_tablet') {
    return 'tablet';
  }
  const platform = normalizeHostPlatformKind(raw?.hostPlatform);
  if (platform === 'ios' || platform === 'android' || platform === 'harmonyos') {
    return 'phone';
  }
  return 'desktop';
}

export function detectHostCapabilities(raw?: BfUnifiedHostApi): HostCapabilities {
  const platform = normalizeHostPlatformKind(raw?.hostPlatform);
  const formFactor = resolveHostFormFactor(raw);
  const isControlOnly =
    raw?.isControlOnly === true ||
    platform === 'ios' ||
    platform === 'android' ||
    platform === 'harmonyos';
  return {
    platform,
    formFactor,
    isControlOnly,
    hasLocalCore: !isControlOnly && platform === 'desktop',
    hasNativeFsDialog: !isControlOnly && typeof raw?.openDirDialog === 'function',
    hasNativeHttpProxy: typeof raw?.nativeHttpRequest === 'function',
    hasH264Surface: Boolean(raw?.nativeH264),
    hasHaptics: typeof raw?.triggerHaptic === 'function',
    hasPreviewWebView: Boolean(raw?.nativePreviewWebView),
    hasEmbeddedBrowserView: !isControlOnly && typeof raw?.browserViewNavigate === 'function',
  };
}

export interface UnifiedHostBridgeFacade {
  readonly capabilities: HostCapabilities;
  onPowerVisibility(cb: (hidden: boolean) => void): () => void;
  onMemoryPressure(cb: (level: MemoryPressureLevel) => void): () => void;
  onViewportMetrics(cb: (metrics: ViewportMetricsPayload) => void): () => void;
  triggerHaptic(style: HapticStyle): Promise<HostOpResult>;
  openPreviewWebView(req: NativePreviewWebViewRequest): Promise<HostOpResult>;
  closePreviewWebView(): Promise<HostOpResult>;
  assertNotControlOnly(capabilityName: string): void;
}

export function createUnifiedHostBridge(raw?: BfUnifiedHostApi): UnifiedHostBridgeFacade {
  const capabilities = detectHostCapabilities(raw);
  return {
    capabilities,
    onPowerVisibility(cb) {
      return typeof raw?.onPowerVisibility === 'function' ? raw.onPowerVisibility(cb) : () => {};
    },
    onMemoryPressure(cb) {
      return typeof raw?.onMemoryPressure === 'function' ? raw.onMemoryPressure(cb) : () => {};
    },
    onViewportMetrics(cb) {
      return typeof raw?.onViewportMetrics === 'function' ? raw.onViewportMetrics(cb) : () => {};
    },
    async triggerHaptic(style) {
      if (typeof raw?.triggerHaptic !== 'function') {
        return { ok: false, errorCode: 'unsupported_on_host', error: 'haptics unavailable on host' };
      }
      const res = await raw.triggerHaptic(style);
      if (!res || typeof res !== 'object') {
        return { ok: false, errorCode: 'host_error', error: 'haptics returned non-object response' };
      }
      return res;
    },
    async openPreviewWebView(req) {
      const trimmed = req.url.trim();
      if (!/^https?:\/\//i.test(trimmed)) {
        return { ok: false, errorCode: 'invalid_payload', error: 'only http/https URLs allowed in isolated preview WebView' };
      }
      if (!raw?.nativePreviewWebView) {
        return { ok: false, errorCode: 'unsupported_on_host', error: 'nativePreviewWebView unavailable on host' };
      }
      const res = await raw.nativePreviewWebView.open({ ...req, url: trimmed });
      if (!res || typeof res !== 'object') {
        return { ok: false, errorCode: 'host_error', error: 'nativePreviewWebView.open returned non-object response' };
      }
      return res;
    },
    async closePreviewWebView() {
      if (!raw?.nativePreviewWebView) {
        return { ok: false, errorCode: 'unsupported_on_host', error: 'nativePreviewWebView unavailable on host' };
      }
      const res = await raw.nativePreviewWebView.close();
      if (!res || typeof res !== 'object') {
        return { ok: false, errorCode: 'host_error', error: 'nativePreviewWebView.close returned non-object response' };
      }
      return res;
    },
    assertNotControlOnly(capabilityName) {
      if (capabilities.isControlOnly) {
        throw new Error(`Capability "${capabilityName}" is forbidden on control-only hosts`);
      }
    },
  };
}

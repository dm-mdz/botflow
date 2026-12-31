/**
 * Thin browser/window adapter over the single-source host bridge logic in `@botflow/core/transport`.
 */
import {
  clampZoomFactor, getRuntimePrimaryDeviceName, isValidAppUpdatePayload, mergeStoredPrimaryCredentials,
  resetRuntimeCoreCredentials, resolveCoreEndpoints, setRuntimeCoreCredentials,
  validateSafeOpenTarget, type BfUnifiedHostApi, type MobileSixBridgesHostHandle,
  type PersistPrimaryCredentialsInput, type RuntimeCoreCredentialsPatch,
} from '@botflow/core/transport';
import {
  ACCOUNT_RPC_LINK_IDS, callAccountRpc, createAccountVaultHostMethods,
  type AccountRpcMethod,
} from './host_bridge_account_vault';
import { createBrowserAndPluginHostMethods } from './host_bridge_browser';
import { createLocalFileHostMethods, MAX_LOCAL_FILE_READ_BYTES } from './host_bridge_local_file';
import type {
  BfHostApi, HapticStyle, HostFormFactor, HostPlatformKind, MemoryPressureLevel,
  NativeAsrEventPayload, NativeAsrProbeResult, NativeAsrStartOptions, NativeAsrStartResult,
  NativeH264SurfaceHandle, NativePreviewWebViewHandle, NativeRemoteDeskHandle,
  ViewportMetricsPayload, WindowChromeStyle,
} from './host_bridge_types';

export {
  ACCOUNT_RPC_LINK_IDS, callAccountRpc, MAX_LOCAL_FILE_READ_BYTES,
  resetRuntimeCoreCredentials, setRuntimeCoreCredentials, validateSafeOpenTarget,
  type AccountRpcMethod,
};

export type * from './host_bridge_types';

declare global {
  interface Window {
    bfHost?: Partial<BfHostApi>;
    botflow?: Partial<BfHostApi>;
  }
}

function resolveHost(): Partial<BfHostApi> | undefined {
  if (typeof window === 'undefined') return undefined;
  return window.bfHost ?? window.botflow;
}

export function getRawHostApi(): BfUnifiedHostApi | undefined {
  if (typeof window === 'undefined') return undefined;
  const bf = window.bfHost;
  const botflow = window.botflow;
  if (bf && botflow && bf !== botflow) {
    const mergedSix =
      bf.mobileSixBridges || botflow.mobileSixBridges
        ? { ...botflow.mobileSixBridges, ...bf.mobileSixBridges }
        : undefined;
    return { ...botflow, ...bf, ...(mergedSix ? { mobileSixBridges: mergedSix } : {}) } as BfUnifiedHostApi;
  }
  return (bf ?? botflow) as BfUnifiedHostApi | undefined;
}

function createSixBridgeForwarders() {
  const callOp = async (
    flatKey: 'qrScan' | 'mediaPickAndUpload' | 'systemShare' | 'notifLocal' | 'systemNetworkType' | 'lifecycleState',
    nestedKey: 'scanQr' | 'pickAndUploadMedia' | 'shareSystem' | 'notifyLocal' | 'getNetworkType' | 'getLifecycleState',
    arg?: Record<string, unknown>,
  ): Promise<unknown> => {
    const h = resolveHost();
    const flatFn = h?.[flatKey] as ((a?: Record<string, unknown>) => Promise<unknown>) | undefined;
    if (typeof flatFn === 'function') return flatFn.call(h, arg);
    const nested = h?.mobileSixBridges;
    const nestedFn = nested?.[nestedKey] as ((a?: Record<string, unknown>) => Promise<unknown>) | undefined;
    if (typeof nestedFn === 'function') return nestedFn.call(nested, arg ?? {});
    return { ok: false, error: 'unsupported_on_host' };
  };
  const sub = <T>(
    flatKey: 'onNetworkTypeChange' | 'onLifecycleStateChange' | 'onNotificationTap',
    nestedKey: 'onNetworkTypeChange' | 'onLifecycleState' | 'onNotificationTap',
    cb: (v: T) => void,
  ): (() => void) => {
    const h = resolveHost();
    const flatSub = h?.[flatKey] as ((fn: (v: T) => void) => () => void) | undefined;
    if (typeof flatSub === 'function') return flatSub.call(h, cb);
    const nested = h?.mobileSixBridges;
    const nestedSub = nested?.[nestedKey] as ((fn: (v: T) => void) => () => void) | undefined;
    return typeof nestedSub === 'function' ? nestedSub.call(nested, cb) : () => undefined;
  };
  return {
    qrScan: (opts?: Record<string, unknown>) => callOp('qrScan', 'scanQr', opts),
    mediaPickAndUpload: (req?: Record<string, unknown>) => callOp('mediaPickAndUpload', 'pickAndUploadMedia', req),
    systemShare: (req?: Record<string, unknown>) => callOp('systemShare', 'shareSystem', req),
    notifLocal: (req?: Record<string, unknown>) => {
      if (!req) return callOp('notifLocal', 'notifyLocal', req);
      const cid = String(req.approvalId ?? req.todoId ?? req.id ?? '').trim();
      const route = String(req.route ?? req.routeHint ?? (cid ? `approvals:${cid}` : '')).trim();
      const enriched: Record<string, unknown> = {
        ...req,
        ...(cid ? { id: String(req.id || cid).trim(), approvalId: String(req.approvalId ?? cid).trim(), todoId: String(req.todoId ?? cid).trim() } : {}),
        ...(route ? { route: String(req.route ?? route).trim(), routeHint: String(req.routeHint ?? route).trim() } : {}),
      };
      return callOp('notifLocal', 'notifyLocal', enriched);
    },
    systemNetworkType: () => callOp('systemNetworkType', 'getNetworkType'),
    lifecycleState: () => callOp('lifecycleState', 'getLifecycleState'),
    onNetworkTypeChange: (cb: (networkType: unknown) => void) => sub('onNetworkTypeChange', 'onNetworkTypeChange', cb),
    onLifecycleStateChange: (cb: (state: unknown) => void) => sub('onLifecycleStateChange', 'onLifecycleState', cb),
    onNotificationTap: (cb: (payload: Record<string, unknown>) => void) => sub('onNotificationTap', 'onNotificationTap', cb),
  };
}

function readViteEnvString(val: unknown): string | undefined {
  if (typeof val !== 'string') {
    return undefined;
  }
  const trimmed = val.trim();
  return trimmed.length > 0 ? trimmed : undefined;
}

export function getWindowChromeStyle(): WindowChromeStyle {
  const style = resolveHost()?.windowChromeStyle;
  if (style === 'mac' || style === 'win' || style === 'linux') {
    return style;
  }
  return 'linux';
}

export function isControlOnlyHost(): boolean {
  return resolveHost()?.isControlOnly === true;
}

export function hasNativeFsDialog(): boolean {
  return !isControlOnlyHost() && typeof resolveHost()?.openDirDialog === 'function';
}

export function getHostPlatform(): HostPlatformKind {
  const platform = resolveHost()?.hostPlatform;
  if (
    platform === 'ios' ||
    platform === 'android' ||
    platform === 'harmonyos' ||
    platform === 'web' ||
    platform === 'ipad' ||
    platform === 'android_tablet'
  ) {
    return platform;
  }
  return 'desktop';
}

export function getHostFormFactor(): HostFormFactor {
  const ff = resolveHost()?.formFactor;
  if (ff === 'desktop' || ff === 'tablet' || ff === 'phone' || ff === 'foldable') {
    return ff;
  }
  const p = getHostPlatform();
  if (p === 'ipad' || p === 'android_tablet') {
    return 'tablet';
  }
  if (p === 'ios' || p === 'android' || p === 'harmonyos') {
    return 'phone';
  }
  return 'desktop';
}

export function isTouchTabletHost(): boolean {
  const p = getHostPlatform();
  return p !== 'desktop' && p !== 'web';
}

export function getPrimaryDeviceName(): string {
  return getRuntimePrimaryDeviceName(resolveHost()?.primaryDeviceName);
}

export function applyControlHostCredentials(creds: RuntimeCoreCredentialsPatch): void {
  setRuntimeCoreCredentials(creds);
  if (typeof window === 'undefined') return;
  const applyFn = (
    window as unknown as {
      __bfTabletApplyCredentials?: (c: Record<string, unknown>) => void;
    }
  ).__bfTabletApplyCredentials;
  if (typeof applyFn === 'function') {
    try {
      applyFn(creds as unknown as Record<string, unknown>);
    } catch (err) {
      void err;
    }
  }
}

export async function persistControlPrimaryCredentials(
  creds: PersistPrimaryCredentialsInput,
): Promise<void> {
  applyControlHostCredentials(creds);
  const getFn = resolveHost()?.nativeSecureStorageGet;
  const setFn = resolveHost()?.nativeSecureStorageSet;
  if (typeof setFn !== 'function') {
    return;
  }
  let existingRaw: string | null = null;
  if (typeof getFn === 'function') {
    try {
      existingRaw = await getFn('bf_paired_primary_v1');
    } catch {
      existingRaw = null;
    }
  }
  const serialized = mergeStoredPrimaryCredentials(existingRaw, creds);
  try {
    await setFn('bf_paired_primary_v1', serialized);
    if (creds.authToken) await setFn('bf_auth_token', creds.authToken);
  } catch (err) {
    // Ignore secure storage write failures
    void err;
  }
}

export function hasHostCoreRestart(): boolean {
  return typeof resolveHost()?.coreRestart === 'function';
}

export function getCoreEndpoints(): { apiBaseUrl: string; wsUrl: string; authToken: string } {
  const host = resolveHost();
  return resolveCoreEndpoints(
    host
      ? { apiBaseUrl: host.apiBaseUrl, wsUrl: host.wsUrl, authToken: host.authToken }
      : undefined,
    {
      apiBaseUrl: readViteEnvString(import.meta.env?.VITE_CORE_HTTP_URL),
      wsUrl: readViteEnvString(import.meta.env?.VITE_CORE_WS_URL),
      authToken: readViteEnvString(import.meta.env?.VITE_CORE_AUTH_TOKEN),
    },
  );
}

function fallbackAsrProbe(reason: string): NativeAsrProbeResult {
  return {
    supported: false,
    engine: 'none',
    platform: getHostPlatform(),
    supportsStreamingPartial: false,
    supportsOffline: false,
    reason,
  };
}

const browserAndPluginMethods = createBrowserAndPluginHostMethods(resolveHost);
const localFileMethods = createLocalFileHostMethods(resolveHost);
const sixBridgeMethods = createSixBridgeForwarders();
export const accountVaultBridge = createAccountVaultHostMethods(resolveHost);

export const hostBridge: BfHostApi = {
  ...browserAndPluginMethods,
  ...localFileMethods,
  ...sixBridgeMethods,
  get windowChromeStyle(): WindowChromeStyle {
    return getWindowChromeStyle();
  },
  get apiBaseUrl(): string {
    return getCoreEndpoints().apiBaseUrl;
  },
  get wsUrl(): string {
    return getCoreEndpoints().wsUrl;
  },
  get authToken(): string {
    return getCoreEndpoints().authToken;
  },
  get isControlOnly(): boolean {
    return isControlOnlyHost();
  },
  get hostPlatform(): HostPlatformKind {
    return getHostPlatform();
  },
  get formFactor(): HostFormFactor {
    return getHostFormFactor();
  },
  get primaryDeviceName(): string {
    return getPrimaryDeviceName();
  },
  get nativeMicStart(): BfHostApi['nativeMicStart'] {
    const fn = resolveHost()?.nativeMicStart;
    return typeof fn === 'function' ? (onChunk) => fn(onChunk) : undefined;
  },
  get nativeMicStop(): BfHostApi['nativeMicStop'] {
    const fn = resolveHost()?.nativeMicStop;
    return typeof fn === 'function' ? () => fn() : undefined;
  },
  get nativeH264(): NativeH264SurfaceHandle | undefined {
    return resolveHost()?.nativeH264;
  },
  get nativeRemoteDesk(): NativeRemoteDeskHandle | undefined {
    return resolveHost()?.nativeRemoteDesk;
  },
  get nativePreviewWebView(): NativePreviewWebViewHandle | undefined {
    return resolveHost()?.nativePreviewWebView;
  },
  get mobileSixBridges(): MobileSixBridgesHostHandle | undefined {
    return resolveHost()?.mobileSixBridges;
  },
  get nativeHttpRequest(): BfHostApi['nativeHttpRequest'] {
    const fn = resolveHost()?.nativeHttpRequest;
    return typeof fn === 'function' ? (req) => fn(req) : undefined;
  },
  async openSystemSettings(pane) {
    const fn = resolveHost()?.openSystemSettings;
    return typeof fn === 'function' ? fn(pane) : { ok: false, error: 'host system settings bridge unavailable' };
  },
  async getStorageDirInfo() {
    const fn = resolveHost()?.getStorageDirInfo;
    return fn ? fn() : { currentDir: './data', defaultDir: './data', isCustom: false };
  },
  async setStorageDirPref(nextDir) {
    const check = validateSafeOpenTarget(nextDir);
    if (!check.ok) return { ok: false, needsRestart: false, error: check.error };
    const fn = resolveHost()?.setStorageDirPref;
    return fn ? fn(nextDir) : { ok: false, needsRestart: false, error: 'host bridge unavailable' };
  },
  async setZoomFactor(factor) {
    const clamped = clampZoomFactor(factor);
    const fn = resolveHost()?.setZoomFactor;
    if (fn) await fn(clamped);
    else if (typeof document !== 'undefined') document.documentElement.style.setProperty('--bf-zoom', String(clamped));
  },
  async setMinimizeToTray(enabled) {
    await resolveHost()?.setMinimizeToTray?.(enabled);
  },
  async setWindowTheme(theme) {
    await resolveHost()?.setWindowTheme?.(theme);
  },
  async checkAppUpdate(repo) {
    const fn = resolveHost()?.checkAppUpdate;
    if (typeof fn !== 'function') return null;
    try {
      const res = await fn(repo);
      return isValidAppUpdatePayload(res) ? res : null;
    } catch {
      return null;
    }
  },
  async coreRestart() {
    const fn = resolveHost()?.coreRestart;
    return typeof fn === 'function' ? fn() : { ok: false, error: '当前运行环境不支持重启核心服务' };
  },
  onCoreState(cb) {
    const fn = resolveHost()?.onCoreState;
    return typeof fn === 'function' ? fn(cb) : () => undefined;
  },
  async setVoiceGlobalShortcut(accel) {
    if (isControlOnlyHost()) return { ok: false, code: 'UNSUPPORTED' };
    const fn = resolveHost()?.setVoiceGlobalShortcut;
    return typeof fn === 'function' ? fn(accel) : { ok: false, code: 'UNSUPPORTED' };
  },
  onVoiceHotkeyTriggered(cb) {
    if (isControlOnlyHost()) return () => undefined;
    const fn = resolveHost()?.onVoiceHotkeyTriggered;
    return typeof fn === 'function' ? fn(cb) : () => undefined;
  },
  onPowerVisibility(cb) {
    const fn = resolveHost()?.onPowerVisibility;
    return typeof fn === 'function' ? fn(cb) : () => undefined;
  },
  onMemoryPressure(cb: (level: MemoryPressureLevel) => void) {
    const fn = resolveHost()?.onMemoryPressure;
    return typeof fn === 'function' ? fn(cb) : () => undefined;
  },
  onViewportMetrics(cb: (metrics: ViewportMetricsPayload) => void) {
    const fn = resolveHost()?.onViewportMetrics;
    return typeof fn === 'function' ? fn(cb) : () => undefined;
  },
  async triggerHaptic(style: HapticStyle) {
    const fn = resolveHost()?.triggerHaptic;
    return typeof fn === 'function' ? fn(style) : { ok: false, error: '当前运行环境不支持震动反馈' };
  },
  async nativePairPrimary(opts) {
    const fn = resolveHost()?.nativePairPrimary;
    return typeof fn === 'function' ? fn(opts) : { ok: false, error: '当前运行环境不支持原生扫码配对' };
  },
  async nativeLoginPrimary(params) {
    const fn = resolveHost()?.nativeLoginPrimary;
    return typeof fn === 'function' ? fn(params) : { ok: false, error: '当前运行环境不支持原生账号直连登录' };
  },
  async nativeDiscoverLan() {
    const fn = resolveHost()?.nativeDiscoverLan;
    return typeof fn === 'function' ? fn() : { ok: false, peers: [], error: '当前运行环境不支持局域网自动发现' };
  },
  async nativeSecureStorageGet(key) {
    const fn = resolveHost()?.nativeSecureStorageGet;
    return typeof fn === 'function' ? fn(key) : null;
  },
  async nativeSecureStorageSet(key, value) {
    const fn = resolveHost()?.nativeSecureStorageSet;
    return typeof fn === 'function' ? fn(key, value) : { ok: false, error: '当前运行环境不支持原生安全存储' };
  },
  async asrProbe(): Promise<NativeAsrProbeResult> {
    const fn = resolveHost()?.asrProbe;
    if (typeof fn !== 'function') return fallbackAsrProbe('UNSUPPORTED_ON_HOST');
    try {
      return await fn();
    } catch (err) {
      return fallbackAsrProbe(err instanceof Error ? err.message : 'ASR_PROBE_FAILED');
    }
  },
  async asrStart(opts?: NativeAsrStartOptions): Promise<NativeAsrStartResult> {
    const fn = resolveHost()?.asrStart;
    if (typeof fn !== 'function') return { ok: false, code: 'UNAVAILABLE', error: 'native asr unavailable' };
    try {
      return await fn(opts);
    } catch (err) {
      return { ok: false, code: 'UNKNOWN', error: err instanceof Error ? err.message : 'native asr start failed' };
    }
  },
  async asrStop(sessionId?: string) {
    const fn = resolveHost()?.asrStop;
    if (typeof fn !== 'function') return { ok: false, error: 'native asr unavailable' };
    try { return await fn(sessionId); } catch (err) {
      return { ok: false, error: err instanceof Error ? err.message : 'native asr stop failed' };
    }
  },
  async asrCancel(sessionId?: string) {
    const fn = resolveHost()?.asrCancel;
    if (typeof fn !== 'function') return { ok: false, error: 'native asr unavailable' };
    try { return await fn(sessionId); } catch (err) {
      return { ok: false, error: err instanceof Error ? err.message : 'native asr cancel failed' };
    }
  },
  onAsrEvent(cb: (ev: NativeAsrEventPayload) => void) {
    const fn = resolveHost()?.onAsrEvent;
    return typeof fn === 'function' ? fn(cb) : () => undefined;
  },
  async downloadAndShareFile(req) {
    const fn = resolveHost()?.downloadAndShareFile;
    if (typeof fn !== 'function') return { ok: false, error: '当前运行环境不支持原生文件保存分享' };
    try {
      return await fn(req);
    } catch (err) {
      return { ok: false, error: err instanceof Error ? err.message : '原生文件保存失败' };
    }
  },
};

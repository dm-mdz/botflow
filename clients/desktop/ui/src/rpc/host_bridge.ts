import { clientDiagRing, extractDiagErr } from '../lib/client-diag-ring';
import type {
  BfHostApi,
  BrowserNavResult,
  HostOpResult,
  HostPlatformKind,
  NativeH264SurfaceHandle,
  WindowChromeStyle,
} from './host_bridge_types';

export type {
  AppUpdateCheckResponse,
  AppUpdateErrorCode,
  AppUpdateProvider,
  BfHostApi,
  BoundsRect,
  BrowserNavAction,
  BrowserNavResult,
  BrowserViewEventPayload,
  CoreRuntimeState,
  CoreStatePayload,
  HostOpResult,
  HostPlatformKind,
  NativeFileDownloadRequest,
  NativeH264SurfaceHandle,
  NativeHttpRequest,
  NativeHttpResponse,
  NativeLanDiscoverResult,
  NativeLanPeer,
  NativeLoginParams,
  NativeMicChunkPayload,
  NativePairOptions,
  NativePairResult,
  PluginLaunchResult,
  PluginManifestSummary,
  StorageDirInfo,
  StorageDirPrefResult,
  VoiceGlobalShortcutResult,
  WindowChromeStyle,
} from './host_bridge_types';

declare global {
  interface Window {
    bfHost?: Partial<BfHostApi>;
  }
}

const CAPTURE_TIMEOUT_MS = 80;
const SCHEME_PREFIX_RE = /^([a-zA-Z][a-zA-Z0-9+.-]*):/;
const DRIVE_PATH_RE = /^[a-zA-Z]:[\\/]/;
const TRAVERSAL_SEG_RE = /(^|[\\/])\.\.([\\/]|$)/;

/**
 * Strict protocol & path whitelist aligned with Electron P5-Shell:
 * Only http:/https: URLs or non-UNC, non-traversal local paths are allowed.
 */
export function validateSafeOpenTarget(targetPath: string): HostOpResult {
  const trimmed = targetPath.trim();
  if (!trimmed) {
    return { ok: false, error: 'empty target path' };
  }
  if (/[\0\r\n]/.test(trimmed)) {
    return { ok: false, error: 'control characters forbidden' };
  }
  if (trimmed.startsWith('\\\\') || trimmed.startsWith('//')) {
    return { ok: false, error: 'UNC network path forbidden' };
  }
  if (!DRIVE_PATH_RE.test(trimmed)) {
    const schemeMatch = SCHEME_PREFIX_RE.exec(trimmed);
    if (schemeMatch) {
      const scheme = schemeMatch[1].toLowerCase();
      if (scheme !== 'http' && scheme !== 'https') {
        return { ok: false, error: `scheme "${scheme}:" is not allowed` };
      }
      return { ok: true };
    }
  }
  if (TRAVERSAL_SEG_RE.test(trimmed)) {
    return { ok: false, error: 'path traversal ".." forbidden' };
  }
  return { ok: true };
}

function resolveHost(): Partial<BfHostApi> | undefined {
  return typeof window === 'undefined' ? undefined : window.bfHost;
}

function validateBrowserNavUrl(url?: string): { ok: true; url: string } | BrowserNavResult {
  const trimmed = (url ?? '').trim();
  if (!trimmed) {
    return { ok: false, code: 'EMPTY_URL', error: '请输入有效网址' };
  }
  if (trimmed.toLowerCase() !== 'about:blank') {
    const check = validateSafeOpenTarget(trimmed);
    if (!check.ok || !/^https?:/i.test(trimmed)) {
      return {
        ok: false,
        code: 'BLOCKED_SCHEME',
        error: check.error ?? 'only http/https URLs are allowed',
      };
    }
  }
  return { ok: true, url: trimmed };
}

export function getWindowChromeStyle(): WindowChromeStyle {
  const style = resolveHost()?.windowChromeStyle;
  if (style === 'mac' || style === 'win' || style === 'linux') {
    return style;
  }
  return 'linux';
}

function normalizeClipboardPaths(raw: unknown): string[] {
  if (!Array.isArray(raw)) return [];
  const out: string[] = [];
  for (const entry of raw) {
    if (typeof entry === 'string') {
      const trimmed = entry.trim();
      if (trimmed) out.push(trimmed);
    }
  }
  return out;
}

function readViteEnvString(val: unknown): string | undefined {
  if (typeof val !== 'string') return undefined;
  const trimmed = val.trim();
  return trimmed.length > 0 ? trimmed : undefined;
}

export function isControlOnlyHost(): boolean {
  return resolveHost()?.isControlOnly === true;
}

export function hasNativeFsDialog(): boolean {
  return !isControlOnlyHost() && typeof resolveHost()?.openDirDialog === 'function';
}

let lastOpenPathDiagMs = 0;
let suppressedOpenPathDiag = 0;

function recordOpenPathBridgeFail(err: unknown): void {
  const now = Date.now();
  if (lastOpenPathDiagMs > 0 && now - lastOpenPathDiagMs < 60_000) {
    suppressedOpenPathDiag += 1;
    return;
  }
  const { err_name } = extractDiagErr(err, 'BRIDGE_OPEN_FAIL');
  const fields =
    suppressedOpenPathDiag > 0
      ? { method: 'openPathSafe', err_name, suppressed: suppressedOpenPathDiag }
      : { method: 'openPathSafe', err_name };
  lastOpenPathDiagMs = now;
  suppressedOpenPathDiag = 0;
  clientDiagRing.record('CLI_IPC', 4, 'BRIDGE_FAIL', fields, { coalesceKey: 'b3a_open_path' });
}

export function getHostPlatform(): HostPlatformKind {
  const platform = resolveHost()?.hostPlatform;
  if (platform === 'ipad' || platform === 'android_tablet') return platform;
  return 'desktop';
}

export function isTouchTabletHost(): boolean {
  return getHostPlatform() !== 'desktop';
}

let runtimeEndpointsOverride: {
  apiBaseUrl?: string;
  wsUrl?: string;
  authToken?: string;
  primaryDeviceName?: string;
} | null = null;

export function getPrimaryDeviceName(): string {
  const name = runtimeEndpointsOverride?.primaryDeviceName ?? resolveHost()?.primaryDeviceName;
  return typeof name === 'string' && name.trim().length > 0 ? name.trim() : '';
}

export function setRuntimeCoreCredentials(creds: {
  apiBaseUrl?: string;
  wsUrl?: string;
  authToken?: string;
  primaryDeviceName?: string;
}): void {
  runtimeEndpointsOverride = {
    ...(runtimeEndpointsOverride ?? {}),
    ...(creds.apiBaseUrl ? { apiBaseUrl: creds.apiBaseUrl } : {}),
    ...(creds.wsUrl ? { wsUrl: creds.wsUrl } : {}),
    ...(typeof creds.authToken === 'string' && creds.authToken.length > 0
      ? { authToken: creds.authToken }
      : {}),
    ...(typeof creds.primaryDeviceName === 'string' && creds.primaryDeviceName.trim().length > 0
      ? { primaryDeviceName: creds.primaryDeviceName.trim() }
      : {}),
  };
}

export function resetRuntimeCoreCredentials(): void {
  runtimeEndpointsOverride = null;
}

export async function persistControlPrimaryCredentials(creds: {
  apiBaseUrl: string;
  wsUrl: string;
  authToken: string;
  primaryDeviceId?: string;
  primaryDeviceName?: string;
  spkiFingerprint?: string;
}): Promise<void> {
  setRuntimeCoreCredentials(creds);
  if (typeof window !== 'undefined') {
    const applyFn = (
      window as unknown as {
        __bfTabletApplyCredentials?: (c: Record<string, unknown>) => void;
      }
    ).__bfTabletApplyCredentials;
    if (typeof applyFn === 'function') {
      try {
        applyFn(creds);
      } catch {
        // Ignore bridge shim errors
      }
    }
  }
  const getFn = resolveHost()?.nativeSecureStorageGet;
  const setFn = resolveHost()?.nativeSecureStorageSet;
  if (typeof setFn !== 'function') return;
  let existing: Record<string, unknown> = {};
  if (typeof getFn === 'function') {
    try {
      const raw = await getFn('bf_paired_primary_v1');
      if (raw && raw.trim()) {
        const parsed = JSON.parse(raw) as unknown;
        if (parsed && typeof parsed === 'object') existing = parsed as Record<string, unknown>;
      }
    } catch {
      existing = {};
    }
  }
  const isPlainHttp = /^http:\/\//i.test(creds.apiBaseUrl);
  const merged: Record<string, unknown> = {
    ...existing,
    apiBaseUrl: creds.apiBaseUrl,
    wsUrl: creds.wsUrl,
    authToken: creds.authToken,
    ...(creds.primaryDeviceId ? { primaryDeviceId: creds.primaryDeviceId } : {}),
    ...(creds.primaryDeviceName ? { primaryDeviceName: creds.primaryDeviceName } : {}),
    spkiFingerprint: isPlainHttp ? '' : (creds.spkiFingerprint ?? existing.spkiFingerprint ?? ''),
  };
  try {
    await setFn('bf_paired_primary_v1', JSON.stringify(merged));
  } catch {
    // Ignore secure storage write failures
  }
}

export function hasHostCoreRestart(): boolean {
  return typeof resolveHost()?.coreRestart === 'function';
}

export function getCoreEndpoints(): { apiBaseUrl: string; wsUrl: string; authToken: string } {
  const host = resolveHost();
  const base = host
    ? {
        apiBaseUrl: host.apiBaseUrl ?? 'http://127.0.0.1:41680',
        wsUrl: host.wsUrl ?? 'ws://127.0.0.1:41680/ws',
        authToken: host.authToken ?? '',
      }
    : {
        apiBaseUrl: readViteEnvString(import.meta.env?.VITE_CORE_HTTP_URL) ?? 'http://127.0.0.1:41680',
        wsUrl: readViteEnvString(import.meta.env?.VITE_CORE_WS_URL) ?? 'ws://127.0.0.1:41680/ws',
        authToken: readViteEnvString(import.meta.env?.VITE_CORE_AUTH_TOKEN) ?? '',
      };
  if (!runtimeEndpointsOverride) return base;
  return {
    apiBaseUrl: runtimeEndpointsOverride.apiBaseUrl ?? base.apiBaseUrl,
    wsUrl: runtimeEndpointsOverride.wsUrl ?? base.wsUrl,
    authToken: runtimeEndpointsOverride.authToken ?? base.authToken,
  };
}

export const hostBridge: BfHostApi = {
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
  get nativeHttpRequest(): BfHostApi['nativeHttpRequest'] {
    const fn = resolveHost()?.nativeHttpRequest;
    return typeof fn === 'function' ? (req) => fn(req) : undefined;
  },

  async openFileDialog(opts) {
    return (await resolveHost()?.openFileDialog?.(opts)) ?? [];
  },

  async openDirDialog(opts) {
    return (await resolveHost()?.openDirDialog?.(opts)) ?? null;
  },

  getPathForFile(file) {
    try {
      const fn = resolveHost()?.getPathForFile;
      if (typeof fn === 'function') {
        const resolved = fn(file);
        if (typeof resolved === 'string' && resolved.trim()) return resolved.trim();
      }
      const legacyPath = (file as File & { path?: unknown }).path;
      if (typeof legacyPath === 'string' && legacyPath.trim()) return legacyPath.trim();
    } catch {
      // Ignore host errors and fall back to memory upload
    }
    return '';
  },

  readClipboardFilePathsSync() {
    try {
      const fn = resolveHost()?.readClipboardFilePathsSync;
      if (typeof fn === 'function') {
        return normalizeClipboardPaths(fn());
      }
    } catch {
      // Ignore host clipboard errors and fall back to browser paste
    }
    return [];
  },

  async readClipboardFilePaths() {
    try {
      const fn = resolveHost()?.readClipboardFilePaths;
      if (typeof fn === 'function') {
        return normalizeClipboardPaths(await fn());
      }
    } catch {
      // Ignore host clipboard errors and fall back to browser paste
    }
    return [];
  },

  async writeClipboardText(text: string): Promise<HostOpResult> {
    const fn = resolveHost()?.writeClipboardText;
    if (typeof fn !== 'function') {
      return { ok: false, error: 'host clipboard bridge unavailable' };
    }
    try {
      const res = await fn(text);
      return res && res.ok === true
        ? { ok: true }
        : { ok: false, error: res?.error || 'clipboard write rejected' };
    } catch (err) {
      return {
        ok: false,
        error: err instanceof Error ? err.message : 'clipboard write rejected',
      };
    }
  },

  async openPathSafe(targetPath) {
    const check = validateSafeOpenTarget(targetPath);
    if (!check.ok) return check;
    const host = resolveHost();
    const fn = host?.openPathSafe ?? host?.openExternalPath;
    if (!fn) return { ok: false, error: 'host bridge unavailable' };
    try {
      return await fn.call(host, targetPath);
    } catch (err) {
      recordOpenPathBridgeFail(err);
      return { ok: false, error: 'host bridge call failed' };
    }
  },

  async openExternalPath(targetPath) {
    return this.openPathSafe(targetPath);
  },

  async getStorageDirInfo() {
    const fn = resolveHost()?.getStorageDirInfo;
    if (fn) return fn();
    return { currentDir: './data', defaultDir: './data', isCustom: false };
  },

  async setStorageDirPref(nextDir) {
    const check = validateSafeOpenTarget(nextDir);
    if (!check.ok) {
      return { ok: false, needsRestart: false, error: check.error };
    }
    const fn = resolveHost()?.setStorageDirPref;
    if (fn) return fn(nextDir);
    return { ok: false, needsRestart: false, error: 'host bridge unavailable' };
  },

  async setZoomFactor(factor) {
    const clamped = Math.min(1.5, Math.max(0.7, Math.round(factor * 100) / 100));
    const fn = resolveHost()?.setZoomFactor;
    if (fn) {
      await fn(clamped);
    } else if (typeof document !== 'undefined') {
      document.documentElement.style.setProperty('--bf-zoom', String(clamped));
    }
  },

  async setMinimizeToTray(enabled) {
    const fn = resolveHost()?.setMinimizeToTray;
    if (fn) await fn(enabled);
  },

  async setWindowTheme(theme) {
    const fn = resolveHost()?.setWindowTheme;
    if (fn) await fn(theme);
  },

  async browserViewCaptureAndHide(projId) {
    const fn = resolveHost()?.browserViewCaptureAndHide;
    if (!fn) return null;
    try {
      let timerId: ReturnType<typeof setTimeout> | undefined;
      const result = await Promise.race<string | null>([
        fn(projId),
        new Promise<null>((resolve) => {
          timerId = setTimeout(() => resolve(null), CAPTURE_TIMEOUT_MS);
        }),
      ]);
      if (timerId !== undefined) clearTimeout(timerId);
      return result;
    } catch {
      return null;
    }
  },

  async browserViewShowAndSyncBounds(projId, rect) {
    const fn = resolveHost()?.browserViewShowAndSyncBounds;
    if (fn) await fn(projId, rect);
  },

  async browserViewNavigate(projId, url) {
    const validated = validateBrowserNavUrl(url);
    if (!validated.ok) return validated;
    const fn = resolveHost()?.browserViewNavigate;
    return fn ? fn(projId, validated.url!) : { ok: true, url: validated.url };
  },

  async browserViewAction(projId, action, url) {
    if (action === 'navigate') {
      const validated = validateBrowserNavUrl(url);
      if (!validated.ok) return validated;
      const actionFn = resolveHost()?.browserViewAction;
      return actionFn ? actionFn(projId, action, validated.url!) : this.browserViewNavigate(projId, validated.url!);
    }
    const fn = resolveHost()?.browserViewAction;
    return fn ? fn(projId, action) : { ok: true };
  },

  async browserViewCdp(projId, method, params) {
    const fn = resolveHost()?.browserViewCdp;
    return fn ? fn(projId, method, params ?? {}) : null;
  },

  async browserViewDestroy(projId) {
    await resolveHost()?.browserViewDestroy?.(projId);
  },

  async browserViewSetAcl(projId, rules) {
    await resolveHost()?.browserViewSetAcl?.(projId, rules);
  },

  onBrowserViewEvent(cb) {
    return resolveHost()?.onBrowserViewEvent?.(cb) ?? (() => {});
  },

  async pluginList() {
    return (await resolveHost()?.pluginList?.()) ?? [];
  },

  async pluginEnable(pluginId, enabled) {
    const fn = resolveHost()?.pluginEnable;
    return fn ? fn(pluginId, enabled) : { ok: false, error: 'host bridge unavailable' };
  },

  async pluginLaunch(pluginId) {
    const fn = resolveHost()?.pluginLaunch;
    return fn ? fn(pluginId) : { error: 'host bridge unavailable' };
  },

  async windowChromeAction(action) {
    await resolveHost()?.windowChromeAction?.(action);
  },

  onFullscreenChange(cb) {
    return resolveHost()?.onFullscreenChange?.(cb) ?? (() => {});
  },

  async checkAppUpdate(repo) {
    const fn = resolveHost()?.checkAppUpdate;
    if (typeof fn !== 'function') return null;
    try {
      const res = await fn(repo);
      if (!res || typeof res !== 'object' || Array.isArray(res)) return null;
      const rec = res as unknown as Record<string, unknown>;
      if (typeof rec.ok !== 'boolean') return null;
      const validProvider = rec.provider === 'gitea' || rec.provider === 'github';
      const unconfiguredError =
        rec.ok === false && rec.errorCode === 'config' && rec.provider === undefined;
      return validProvider || unconfiguredError ? res : null;
    } catch {
      return null;
    }
  },

  async coreRestart() {
    const fn = resolveHost()?.coreRestart;
    return typeof fn === 'function' ? fn() : { ok: false, error: '当前运行环境不支持重启核心服务' };
  },

  onCoreState(cb) {
    return typeof resolveHost()?.onCoreState === 'function'
      ? resolveHost()!.onCoreState!(cb)
      : () => {};
  },

  async setVoiceGlobalShortcut(accel) {
    if (isControlOnlyHost()) return { ok: false, code: 'UNSUPPORTED' };
    const fn = resolveHost()?.setVoiceGlobalShortcut;
    return typeof fn === 'function' ? fn(accel) : { ok: false, code: 'UNSUPPORTED' };
  },

  onVoiceHotkeyTriggered(cb) {
    if (isControlOnlyHost()) return () => {};
    const fn = resolveHost()?.onVoiceHotkeyTriggered;
    return typeof fn === 'function' ? fn(cb) : () => {};
  },

  onPowerVisibility(cb) {
    const fn = resolveHost()?.onPowerVisibility;
    return typeof fn === 'function' ? fn(cb) : () => {};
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

  async downloadAndShareFile(req) {
    const fn = resolveHost()?.downloadAndShareFile;
    if (typeof fn !== 'function') {
      return { ok: false, error: '当前运行环境不支持原生文件保存分享' };
    }
    try {
      return await fn(req);
    } catch (err) {
      return { ok: false, error: err instanceof Error ? err.message : '原生文件保存失败' };
    }
  },
};

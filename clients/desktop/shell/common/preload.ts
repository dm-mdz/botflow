import { IPC_CHANNELS, type AppUpdateCheckResult, type ChromeAction, type IpcChannelName, type VoiceGlobalShortcutResult } from './ipc-bridge.js';
import type { BoundsRect, BrowserNavAction, BrowserNavResult, BrowserViewEventPayload, ThemeMode, WindowChromeStyle } from './index.js';
import type { CoreRuntimeState } from './core-supervisor.js';
import type { StorageDirInfo } from './storage-dir-pref.js';
export type { CoreRuntimeState };
export interface CoreStatePayload { readonly state: CoreRuntimeState; readonly apiBaseUrl: string; readonly wsUrl: string; readonly authToken: string; }
export interface IpcRendererLike {
  invoke(channel: IpcChannelName, ...args: unknown[]): Promise<unknown>;
  sendSync?(channel: string, ...args: unknown[]): unknown;
  on?(channel: string, listener: (_event: unknown, ...args: unknown[]) => void): void;
  removeListener?(channel: string, listener: (_event: unknown, ...args: unknown[]) => void): void;
}
export interface ContextBridgeLike { exposeInMainWorld(apiKey: string, api: Record<string, unknown>): void; }
export interface WebUtilsLike { getPathForFile(file: unknown): string; }
export interface PreloadHostMeta { readonly windowChromeStyle: WindowChromeStyle; readonly apiBaseUrl: string; readonly wsUrl: string; readonly authToken: string; readonly isMainWindow: boolean; }
export interface BfHostApi {
  readonly windowChromeStyle: 'mac' | 'win' | 'linux'; readonly apiBaseUrl: string; readonly wsUrl: string; readonly authToken: string;
  openFileDialog(opts?: { multiple?: boolean; filters?: string[] }): Promise<string[]>; openDirDialog(): Promise<string | null>;
  getPathForFile(file: unknown): string; readClipboardFilePaths(): Promise<string[]>; readClipboardFilePathsSync(): string[];
  setWindowTheme(theme: ThemeMode): Promise<void>; openPathSafe(targetPath: string): Promise<{ ok: boolean; error?: string }>;
  getStorageDirInfo(): Promise<StorageDirInfo>; setStorageDirPref(nextDir: string | null): Promise<{ ok: boolean; needsRestart: boolean; error?: string }>;
  setZoomFactor(factor: number): Promise<void>; setMinimizeToTray(enabled: boolean): Promise<void>;
  browserViewCaptureAndHide(projId: number): Promise<string | null>; browserViewShowAndSyncBounds(projId: number, rect: BoundsRect): Promise<void>;
  browserViewNavigate(projId: number, url: string): Promise<BrowserNavResult>;
  browserViewAction(projId: number, action: BrowserNavAction, url?: string): Promise<BrowserNavResult>;
  browserViewCdp(projId: number, method: string, params?: Record<string, unknown>): Promise<unknown>;
  browserViewDestroy(projId: number): Promise<void>; browserViewSetAcl(projId: number, rules: unknown[]): Promise<void>;
  onBrowserViewEvent(cb: (ev: BrowserViewEventPayload) => void): () => void;
  pluginList(): Promise<unknown[]>; pluginEnable(pluginId: string, enabled: boolean): Promise<{ ok: boolean; error?: string }>;
  pluginLaunch(pluginId: string): Promise<{ pid?: number; port?: number; reused?: boolean; origin?: string; entryUrl?: string }>;
  windowChromeAction(action: ChromeAction): Promise<void>; onFullscreenChange(cb: (isFullscreen: boolean) => void): () => void;
  checkAppUpdate(repo?: string): Promise<AppUpdateCheckResult>;
  coreRestart(): Promise<{ ok: boolean; error?: string }>; onCoreState(cb: (ev: CoreStatePayload) => void): () => void;
  setVoiceGlobalShortcut(accel: string | null): Promise<VoiceGlobalShortcutResult>;
  onVoiceHotkeyTriggered(cb: () => void): () => void; onPowerVisibility(cb: (hidden: boolean) => void): () => void;
}
const INVOKE_KEYS: ReadonlyArray<keyof typeof IPC_CHANNELS> = [
  'openFileDialog', 'openDirDialog', 'readClipboardFilePaths', 'setWindowTheme', 'openPathSafe', 'getStorageDirInfo', 'setStorageDirPref',
  'setZoomFactor', 'setMinimizeToTray', 'browserViewCaptureAndHide', 'browserViewShowAndSyncBounds', 'browserViewNavigate', 'browserViewAction',
  'browserViewCdp', 'browserViewDestroy', 'browserViewSetAcl', 'pluginList', 'pluginEnable', 'pluginLaunch', 'windowChromeAction', 'checkAppUpdate', 'coreRestart', 'setVoiceGlobalShortcut',
];
export function createPreloadApi(ipc: IpcRendererLike, meta: PreloadHostMeta, webUtils?: WebUtilsLike): BfHostApi {
  if (!meta.isMainWindow) throw new Error('bfHost preload API is strictly restricted to main window');
  const onObj = <T>(ch: string) => (cb: (ev: T) => void) => {
    const fn = (_e: unknown, p: unknown) => { if (p && typeof p === 'object') cb(p as T); };
    ipc.on?.(ch, fn); return () => { ipc.removeListener?.(ch, fn); };
  };
  const invoked = Object.fromEntries(INVOKE_KEYS.map((k) => [k, (...a: unknown[]) => ipc.invoke(IPC_CHANNELS[k], ...a)]));
  const api = {
    windowChromeStyle: meta.windowChromeStyle, apiBaseUrl: meta.apiBaseUrl, wsUrl: meta.wsUrl, authToken: meta.authToken,
    ...invoked,
    getPathForFile: (f: unknown) => { try { return typeof webUtils?.getPathForFile === 'function' ? String(webUtils.getPathForFile(f) || '') : ''; } catch { return ''; } },
    readClipboardFilePathsSync: () => { try { const r = ipc.sendSync?.('bf:read-clipboard-file-paths-sync'); return Array.isArray(r) ? r.map(String) : []; } catch { return []; } },
    onBrowserViewEvent: onObj<BrowserViewEventPayload>('bf:browserViewEvent'),
    onCoreState: onObj<CoreStatePayload>('bf:core-state'),
    onVoiceHotkeyTriggered: (cb: () => void) => { const fn = () => { cb(); }; ipc.on?.('bf:voiceHotkeyTriggered', fn); return () => { ipc.removeListener?.('bf:voiceHotkeyTriggered', fn); }; },
    onPowerVisibility: (cb: (hidden: boolean) => void) => { const fn = (_e: unknown, p: unknown) => cb(Boolean((p as { hidden?: boolean })?.hidden)); ipc.on?.('bf:power-visibility', fn); return () => { ipc.removeListener?.('bf:power-visibility', fn); }; },
    onFullscreenChange: (cb: (isFullscreen: boolean) => void) => {
      const fn = (_e: unknown, p: unknown) => cb(typeof p === 'boolean' ? p : Boolean((p as { fullScreen?: boolean })?.fullScreen));
      ipc.on?.('bf:mac-fullscreen', fn); ipc.on?.('bf:fullscreen-change', fn);
      return () => { ipc.removeListener?.('bf:mac-fullscreen', fn); ipc.removeListener?.('bf:fullscreen-change', fn); };
    },
  } as unknown as BfHostApi;
  return Object.freeze(api);
}
export function exposeBfHost(contextBridge: ContextBridgeLike, ipc: IpcRendererLike, meta: PreloadHostMeta, webUtils?: WebUtilsLike): BfHostApi {
  const api = createPreloadApi(ipc, meta, webUtils);
  contextBridge.exposeInMainWorld('bfHost', api as unknown as Record<string, unknown>);
  return api;
}

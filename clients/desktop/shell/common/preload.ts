import { IPC_CHANNELS, type AppUpdateCheckResult, type ChromeAction, type IpcChannelName, type ReadLocalFileBase64Request, type ReadLocalFileBase64Result, type ShellBridgeHandlers, type VoiceGlobalShortcutResult, type WindowThemeSource } from './ipc-bridge.js';
import type { BoundsRect, BrowserViewEventPayload, WindowChromeStyle } from './index.js';
import type { CuaBorderToastPayload } from './cua-border-overlay.js';
import type { CoreRuntimeState } from './core-supervisor.js';
import type { RemoteDeskInputMode, RemoteDeskOpResult, RemoteDeskPresentationMode } from './remote-desk-host.js';
export type { CoreRuntimeState, AppUpdateCheckResult, ChromeAction, VoiceGlobalShortcutResult, WindowThemeSource };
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
const INVOKE_KEYS = [
  'openFileDialog', 'openDirDialog', 'readClipboardFilePaths', 'readLocalFileBase64', 'uploadLocalFile', 'setWindowTheme', 'openPathSafe', 'openSystemSettings', 'getStorageDirInfo', 'setStorageDirPref',
  'setZoomFactor', 'setMinimizeToTray', 'browserViewCaptureAndHide', 'browserViewShowAndSyncBounds', 'browserViewNavigate', 'browserViewAction',
  'browserViewCdp', 'browserViewDestroy', 'browserViewSetAcl', 'browserViewFocus', 'browserViewTabs', 'pluginList', 'pluginEnable', 'pluginLaunch', 'windowChromeAction', 'checkAppUpdate', 'coreRestart', 'setVoiceGlobalShortcut',
  'setActiveAccount', 'disposeAccountViews', 'wipeAccountPartitions', 'getVaultKek',
  'asrProbe', 'asrStart', 'asrStop', 'asrCancel',
] as const satisfies ReadonlyArray<keyof typeof IPC_CHANNELS>;
type DirectInvokeKey = Exclude<(typeof INVOKE_KEYS)[number], 'readLocalFileBase64'>;
export interface BfHostApi extends Required<Pick<ShellBridgeHandlers, DirectInvokeKey>> {
  readonly windowChromeStyle: WindowChromeStyle; readonly apiBaseUrl: string; readonly wsUrl: string; readonly authToken: string;
  getPathForFile(file: unknown): string; readClipboardFilePathsSync(): string[];
  readLocalFileBase64(pathOrReq: string | ReadLocalFileBase64Request, maxBytes?: number): Promise<ReadLocalFileBase64Result>;
  onBrowserViewEvent(cb: (ev: BrowserViewEventPayload) => void): () => void; onCuaBorderToast(cb: (ev: CuaBorderToastPayload) => void): () => void; onMemoryPressure(cb: (level: 'warning' | 'critical') => void): () => void;
  onFullscreenChange(cb: (isFullscreen: boolean) => void): () => void; onCoreState(cb: (ev: CoreStatePayload) => void): () => void;
  onVoiceHotkeyTriggered(cb: () => void): () => void; onPowerVisibility(cb: (hidden: boolean) => void): () => void;
  onAsrEvent(cb: (ev: Record<string, unknown>) => void): () => void;
  readonly nativeRemoteDesk?: {
    openSession(ticket: Record<string, unknown>, rect: BoundsRect): Promise<RemoteDeskOpResult>; closeSession(reason: string): Promise<RemoteDeskOpResult>;
    updateBounds(rect: BoundsRect): Promise<void>; setBounds(rect: BoundsRect): Promise<void>;
    setPresentationMode(mode: RemoteDeskPresentationMode): Promise<RemoteDeskOpResult>; setInputMode(mode: RemoteDeskInputMode): Promise<RemoteDeskOpResult>;
    setAudio(opts: { audioDown: boolean; audioUp: boolean }): Promise<RemoteDeskOpResult>; sendReleaseAll(): Promise<RemoteDeskOpResult>;
    onMetrics(cb: (m: Record<string, unknown>) => void): () => void; onFatalError(cb: (err: { code: string; message: string }) => void): () => void;
    onReady(cb: (info: Record<string, unknown>) => void): () => void; onState(cb: (state: Record<string, unknown>) => void): () => void; onDisplaySetRequested(cb: (req: Record<string, unknown>) => void): () => void;
    onPresentationRequested(cb: (ev: { mode: RemoteDeskPresentationMode; raw: Record<string, unknown> }) => void): () => void; onExitRequested(cb: (ev: { reason: string; raw: Record<string, unknown> }) => void): () => void;
  };
}
const REMOTE_DESK_MAP: ReadonlyArray<[string, IpcChannelName]> = [
  ['openSession', IPC_CHANNELS.remoteDeskOpen], ['closeSession', IPC_CHANNELS.remoteDeskClose],
  ['updateBounds', IPC_CHANNELS.remoteDeskUpdateBounds], ['setBounds', IPC_CHANNELS.remoteDeskUpdateBounds],
  ['setPresentationMode', IPC_CHANNELS.remoteDeskSetPresentationMode], ['setInputMode', IPC_CHANNELS.remoteDeskSetInputMode],
  ['setAudio', IPC_CHANNELS.remoteDeskSetAudio], ['sendReleaseAll', IPC_CHANNELS.remoteDeskSendReleaseAll],
];
export function createPreloadApi(ipc: IpcRendererLike, meta: PreloadHostMeta, webUtils?: WebUtilsLike): BfHostApi {
  if (!meta.isMainWindow) throw new Error('bfHost preload API is strictly restricted to main window');
  const onCh = (chs: readonly string[], fn: (_e: unknown, ...a: unknown[]) => void) => {
    for (const ch of chs) ipc.on?.(ch, fn);
    return () => { for (const ch of chs) ipc.removeListener?.(ch, fn); };
  };
  const onObj = <T>(ch: string) => (cb: (ev: T) => void) => onCh([ch], (_e, p) => { if (p && typeof p === 'object') cb(p as T); });
  const invoked = Object.fromEntries(INVOKE_KEYS.map((k) => [k, (...a: unknown[]) => ipc.invoke(IPC_CHANNELS[k], ...a)]));
  const rdInvoked = Object.fromEntries(REMOTE_DESK_MAP.map(([k, ch]) => [k, (...a: unknown[]) => ipc.invoke(ch, ...a)]));
  const api = {
    windowChromeStyle: meta.windowChromeStyle, apiBaseUrl: meta.apiBaseUrl, wsUrl: meta.wsUrl, authToken: meta.authToken, ...invoked,
    getPathForFile: (f: unknown) => { try { return typeof webUtils?.getPathForFile === 'function' ? String(webUtils.getPathForFile(f) || '') : ''; } catch { return ''; } },
    readClipboardFilePathsSync: () => { try { const r = ipc.sendSync?.('bf:read-clipboard-file-paths-sync'); return Array.isArray(r) ? r.map(String) : []; } catch { return []; } },
    onBrowserViewEvent: onObj<BrowserViewEventPayload>('bf:browserViewEvent'), onCuaBorderToast: onObj<CuaBorderToastPayload>('bf:cua-border-toast'), onCoreState: onObj<CoreStatePayload>('bf:core-state'), onAsrEvent: onObj<Record<string, unknown>>('bf:asr:event'),
    onMemoryPressure: (cb: (level: 'warning' | 'critical') => void) => onCh(['bf:memory-pressure'], (_e, p) => cb((p as { level?: string })?.level === 'critical' ? 'critical' : 'warning')),
    onVoiceHotkeyTriggered: (cb: () => void) => onCh(['bf:voiceHotkeyTriggered'], () => cb()),
    onPowerVisibility: (cb: (hidden: boolean) => void) => onCh(['bf:power-visibility'], (_e, p) => cb(Boolean((p as { hidden?: boolean })?.hidden))),
    onFullscreenChange: (cb: (isFullscreen: boolean) => void) => onCh(['bf:mac-fullscreen', 'bf:fullscreen-change'], (_e, p) => cb(typeof p === 'boolean' ? p : Boolean((p as { fullScreen?: boolean })?.fullScreen))),
    nativeRemoteDesk: Object.freeze({ ...rdInvoked, onMetrics: onObj<Record<string, unknown>>('bf:remoteDesk:metrics'), onFatalError: onObj<{ code: string; message: string }>('bf:remoteDesk:fatalError'), onReady: onObj<Record<string, unknown>>('bf:remoteDesk:ready'), onState: onObj<Record<string, unknown>>('bf:remoteDesk:state'), onPresentationRequested: onObj<{ mode: RemoteDeskPresentationMode; raw: Record<string, unknown> }>('bf:remoteDesk:presentationRequested'), onDisplaySetRequested: onObj<Record<string, unknown>>('bf:remoteDesk:displaySetRequested'), onExitRequested: onObj<{ reason: string; raw: Record<string, unknown> }>('bf:remoteDesk:exitRequested') }),
  } as unknown as BfHostApi;
  return Object.freeze(api);
}
export function exposeBfHost(contextBridge: ContextBridgeLike, ipc: IpcRendererLike, meta: PreloadHostMeta, webUtils?: WebUtilsLike): BfHostApi {
  const api = createPreloadApi(ipc, meta, webUtils);
  contextBridge.exposeInMainWorld('bfHost', api as unknown as Record<string, unknown>);
  return api;
}

import type {
  BoundsRect, HapticStyle, HostFormFactor, HostOpResult, HostThemeMode, LegacyHostPlatformKind,
  MemoryPressureLevel, MobileSixBridgesHostHandle, NativeAsrEngine, NativeAsrErrorCode,
  NativeAsrEventKind, NativeAsrEventPayload, NativeAsrPlatform, NativeAsrProbeResult,
  NativeAsrStartOptions, NativeAsrStartResult, NativeFileDownloadRequest, NativeH264SurfaceHandle,
  NativeHttpRequest, NativeHttpResponse, NativeMicChunkPayload, NativePreviewWebViewHandle,
  NativePreviewWebViewRequest, NativeRemoteDeskHandle, NativeRemoteDeskMetrics,
  NativeRemoteDeskTicket, NativeRemoteInputMode, NativeRemotePresentationMode,
  PreviewIsolationReport, ViewportMetricsPayload, WindowChromeStyle,
} from '@botflow/core/transport';

export type {
  BoundsRect, HapticStyle, HostFormFactor, HostOpResult, HostThemeMode, MemoryPressureLevel,
  MobileSixBridgesHostHandle, NativeAsrEngine, NativeAsrErrorCode, NativeAsrEventKind,
  NativeAsrEventPayload, NativeAsrPlatform, NativeAsrProbeResult, NativeAsrStartOptions,
  NativeAsrStartResult, NativeFileDownloadRequest, NativeH264SurfaceHandle, NativeHttpRequest,
  NativeHttpResponse, NativeMicChunkPayload, NativePreviewWebViewHandle,
  NativePreviewWebViewRequest, NativeRemoteDeskHandle, NativeRemoteDeskMetrics,
  NativeRemoteDeskTicket, NativeRemoteInputMode, NativeRemotePresentationMode,
  PreviewIsolationReport, ViewportMetricsPayload, WindowChromeStyle,
};
export type HostPlatformKind = LegacyHostPlatformKind;
export type CoreRuntimeState = 'starting' | 'running' | 'restarting' | 'tripped' | 'stopped';

export interface NativeLanPeer {
  readonly host: string;
  readonly port: number;
  readonly deviceName: string;
  readonly deviceId?: string;
  readonly role?: string;
  readonly roleTier?: number;
  readonly accountHint?: string;
  readonly spkiFingerprint?: string;
}

export interface NativeLanDiscoverResult {
  readonly ok: boolean;
  readonly peers: NativeLanPeer[];
  readonly error?: string;
}

export interface NativePairOptions {
  readonly fallbackHost?: string;
  readonly fallbackPort?: number;
}

export interface NativeLoginParams {
  readonly host: string;
  readonly port?: number;
  readonly accountName: string;
  readonly passphrase: string;
  readonly spkiFingerprint?: string;
}

export interface NativePairResult {
  readonly ok: boolean;
  readonly apiBaseUrl?: string;
  readonly wsUrl?: string;
  readonly authToken?: string;
  readonly accountName?: string;
  readonly primaryDeviceId?: string;
  readonly primaryDeviceName?: string;
  readonly spkiFingerprint?: string;
  readonly error?: string;
}

export interface CoreStatePayload {
  readonly state: CoreRuntimeState;
  readonly apiBaseUrl: string;
  readonly wsUrl: string;
  readonly authToken: string;
}

export interface VoiceGlobalShortcutResult {
  ok: boolean;
  code?: string;
  error?: string;
}

export type BrowserNavAction = 'navigate' | 'back' | 'forward' | 'reload' | 'stop';
export type BrowserTabAction = 'list' | 'new' | 'switch' | 'close';

export interface BrowserTabInfo {
  tabId: string;
  url: string;
  title: string;
  active: boolean;
  openerTabId?: string;
}

export interface BrowserTabsResult extends HostOpResult {
  activeTabId: string;
  tabs: BrowserTabInfo[];
}

export interface CuaBorderToastPayload {
  readonly reason: string;
  readonly message: string;
  readonly preemptCount: number;
  readonly projId?: number;
  readonly botId?: number;
}

export interface BrowserNavResult extends HostOpResult {
  code?: string;
  url?: string;
  canGoBack?: boolean;
  canGoForward?: boolean;
  tabId?: string;
}

export interface BrowserViewEventPayload {
  projId: number;
  kind: 'navigate' | 'fail' | 'title' | 'loading' | 'acl_blocked' | 'tab_opened' | 'tabs_changed';
  url?: string;
  title?: string;
  canGoBack?: boolean;
  canGoForward?: boolean;
  loading?: boolean;
  errorCode?: number;
  errorDescription?: string;
  reason?: string;
  rule?: string;
  tabId?: string;
  openerTabId?: string;
  tabs?: BrowserTabInfo[];
  activeTabId?: string;
}

export interface StorageDirInfo {
  currentDir: string;
  defaultDir: string;
  isCustom: boolean;
  configuredDataDir?: string | null;
  pendingRestart?: boolean;
}

export interface StorageDirPrefResult extends HostOpResult {
  needsRestart: boolean;
}

export interface PluginManifestSummary {
  id: string;
  name: string;
  version: string;
  description: string;
  origin: string;
  entryUrl: string;
  enabled: boolean;
  trusted: boolean;
  mode?: 'static' | 'loopback';
  healthPath?: string;
  hasCommand?: boolean;
  icon?: string;
}

export interface PluginLaunchResult {
  pid?: number;
  port?: number;
  reused?: boolean;
  origin?: string;
  entryUrl?: string;
  error?: string;
}

export type AppUpdateProvider = 'github' | 'gitea';
export type AppUpdateErrorCode =
  | 'not-found'
  | 'rate-limited'
  | 'login-required'
  | 'invalid-version'
  | 'redirect-blocked'
  | 'config'
  | 'ipc-unavailable'
  | 'network';

export interface AppUpdateCheckResponse {
  ok: boolean;
  provider?: AppUpdateProvider;
  tagName?: string;
  htmlUrl?: string;
  fallbackUrl?: string;
  notes?: string;
  status?: number;
  errorCode?: AppUpdateErrorCode;
  error?: string;
}

export interface ReadLocalFileBase64Request {
  readonly path: string;
  readonly maxBytes?: number;
}

export interface ReadLocalFileBase64Result {
  readonly ok: boolean;
  readonly base64?: string;
  readonly dataBase64?: string;
  readonly sizeBytes?: number;
  readonly mimeType?: string;
  readonly code?: string;
  readonly errorCode?: string;
  readonly error?: string;
}

export interface UploadLocalFileRequest {
  readonly path: string;
  readonly uploadUrl: string;
  readonly authToken?: string;
  readonly projId: number;
  readonly name?: string;
  readonly mime?: string;
}

export interface UploadLocalFileResult {
  readonly ok: boolean;
  readonly attachment_id?: string | number;
  readonly path?: string;
  readonly sha256?: string;
  readonly name?: string;
  readonly mime_type?: string;
  readonly size_bytes?: number;
  readonly delivery_mode?: 'inline' | 'path_ref';
  readonly errorCode?: string;
  readonly error?: string;
}

export interface BfHostApi {
  readonly windowChromeStyle: WindowChromeStyle;
  readonly apiBaseUrl: string;
  readonly wsUrl: string;
  readonly authToken: string;
  openFileDialog(opts?: { multiple?: boolean; accept?: string[] }): Promise<string[]>;
  openDirDialog(opts?: { title?: string }): Promise<string | null>;
  getPathForFile(file: File): string;
  readClipboardFilePathsSync(): string[];
  readClipboardFilePaths(): Promise<string[]>;
  readLocalFileBase64?(
    pathOrReq: string | ReadLocalFileBase64Request,
    maxBytes?: number,
  ): Promise<ReadLocalFileBase64Result>;
  uploadLocalFile?(req: UploadLocalFileRequest): Promise<UploadLocalFileResult>;
  writeClipboardText?(text: string): Promise<HostOpResult>;
  openPathSafe(targetPath: string): Promise<HostOpResult>;
  openExternalPath(targetPath: string): Promise<HostOpResult>;
  openSystemSettings?(pane: 'accessibility' | 'screen'): Promise<HostOpResult>;
  getStorageDirInfo(): Promise<StorageDirInfo>;
  setStorageDirPref(nextDir: string): Promise<StorageDirPrefResult>;
  setZoomFactor(factor: number): Promise<void> | void;
  setMinimizeToTray(enabled: boolean): Promise<void> | void;
  setWindowTheme(theme: HostThemeMode): Promise<void> | void;
  browserViewCaptureAndHide(projId: number): Promise<string | null>;
  browserViewShowAndSyncBounds(projId: number, rect: BoundsRect): Promise<void>;
  browserViewNavigate(projId: number, url: string): Promise<BrowserNavResult>;
  browserViewAction(projId: number, action: BrowserNavAction, url?: string): Promise<BrowserNavResult>;
  browserViewCdp(projId: number, method: string, params?: Record<string, unknown>): Promise<unknown>;
  browserViewDestroy(projId: number): Promise<void>;
  browserViewSetAcl(projId: number, rules: unknown[]): Promise<void>;
  browserViewFocus?(projId: number, tabId?: string): Promise<void>;
  browserViewTabs?(projId: number, op: BrowserTabAction, arg?: string): Promise<BrowserTabsResult>;
  onBrowserViewEvent(cb: (ev: BrowserViewEventPayload) => void): () => void;
  onCuaBorderToast?(cb: (ev: CuaBorderToastPayload) => void): () => void;
  pluginList(): Promise<PluginManifestSummary[]>;
  pluginEnable(pluginId: string, enabled: boolean): Promise<HostOpResult>;
  pluginLaunch(pluginId: string): Promise<PluginLaunchResult>;
  windowChromeAction(action: 'minimize' | 'maximize' | 'unmaximize' | 'close' | 'quit'): Promise<void> | void;
  onFullscreenChange(cb: (isFullscreen: boolean) => void): () => void;
  checkAppUpdate(repo?: string): Promise<AppUpdateCheckResponse | null>;
  coreRestart?(): Promise<HostOpResult>;
  onCoreState?(cb: (ev: CoreStatePayload) => void): () => void;
  setVoiceGlobalShortcut?(accel: string | null): Promise<VoiceGlobalShortcutResult>;
  onVoiceHotkeyTriggered?(cb: () => void): () => void;
  onPowerVisibility?(cb: (hidden: boolean) => void): () => void;
  onMemoryPressure?(cb: (level: MemoryPressureLevel) => void): () => void;
  onViewportMetrics?(cb: (metrics: ViewportMetricsPayload) => void): () => void;
  triggerHaptic?(style: HapticStyle): Promise<HostOpResult>;
  readonly isControlOnly?: boolean;
  readonly hostPlatform?: HostPlatformKind;
  readonly formFactor?: HostFormFactor;
  readonly primaryDeviceName?: string;
  nativePairPrimary?(opts?: NativePairOptions): Promise<NativePairResult>;
  nativeLoginPrimary?(params: NativeLoginParams): Promise<NativePairResult>;
  nativeDiscoverLan?(): Promise<NativeLanDiscoverResult>;
  nativeHttpRequest?(req: NativeHttpRequest): Promise<NativeHttpResponse>;
  downloadAndShareFile?(req: NativeFileDownloadRequest): Promise<HostOpResult>;
  nativeSecureStorageGet?(key: string): Promise<string | null>;
  nativeSecureStorageSet?(key: string, value: string): Promise<HostOpResult>;
  nativeMicStart?(onChunk: (p: NativeMicChunkPayload) => void): Promise<HostOpResult>;
  nativeMicStop?(): Promise<HostOpResult>;
  asrProbe?(): Promise<NativeAsrProbeResult>;
  asrStart?(opts?: NativeAsrStartOptions): Promise<NativeAsrStartResult>;
  asrStop?(sessionId?: string): Promise<HostOpResult>;
  asrCancel?(sessionId?: string): Promise<HostOpResult>;
  onAsrEvent?(cb: (ev: NativeAsrEventPayload) => void): () => void;
  nativeH264?: NativeH264SurfaceHandle;
  nativeRemoteDesk?: NativeRemoteDeskHandle;
  nativePreviewWebView?: NativePreviewWebViewHandle;
  mobileSixBridges?: MobileSixBridgesHostHandle;
  qrScan?(opts?: Record<string, unknown>): Promise<unknown>;
  mediaPickAndUpload?(req?: Record<string, unknown>): Promise<unknown>;
  systemShare?(req?: Record<string, unknown>): Promise<unknown>;
  notifLocal?(req?: Record<string, unknown>): Promise<unknown>;
  systemNetworkType?(): Promise<unknown>;
  lifecycleState?(): Promise<unknown>;
  onNetworkTypeChange?(cb: (networkType: unknown) => void): () => void;
  onLifecycleStateChange?(cb: (state: unknown) => void): () => void;
  onNotificationTap?(cb: (payload: Record<string, unknown>) => void): () => void;
}

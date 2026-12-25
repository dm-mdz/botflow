export type WindowChromeStyle = 'mac' | 'win' | 'linux';
export type CoreRuntimeState = 'starting' | 'running' | 'restarting' | 'tripped' | 'stopped';
export type HostPlatformKind = 'desktop' | 'ipad' | 'android_tablet';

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

export interface NativeHttpRequest {
  readonly url: string;
  readonly method?: string;
  readonly headers?: Record<string, string>;
  readonly bodyBase64?: string;
  readonly sensitive?: boolean;
  readonly timeoutMs?: number;
}

export interface NativeHttpResponse {
  readonly ok: boolean;
  readonly status: number;
  readonly bodyText?: string;
  readonly timeout?: boolean;
  readonly error?: string;
}

export interface NativeFileDownloadRequest {
  readonly url: string;
  readonly fileName: string;
  readonly mimeType?: string;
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

export interface NativeMicChunkPayload {
  readonly pcm16leBase64: string;
  readonly sampleRate: number;
  readonly rmsLevel: number;
  readonly elapsedMs: number;
  readonly meterOnly?: boolean;
}

export interface NativeH264SurfaceHandle {
  attach(targetDeviceId: string, rect: BoundsRect): Promise<HostOpResult>;
  updateBounds(rect: BoundsRect): Promise<void>;
  detach(): Promise<void>;
}

export interface CoreStatePayload {
  readonly state: CoreRuntimeState;
  readonly apiBaseUrl: string;
  readonly wsUrl: string;
  readonly authToken: string;
}

export interface BoundsRect {
  x: number;
  y: number;
  width: number;
  height: number;
}

export interface HostOpResult {
  ok: boolean;
  error?: string;
}

export interface VoiceGlobalShortcutResult {
  ok: boolean;
  code?: string;
  error?: string;
}

export type BrowserNavAction = 'navigate' | 'back' | 'forward' | 'reload' | 'stop';

export interface BrowserNavResult extends HostOpResult {
  code?: string;
  url?: string;
  canGoBack?: boolean;
  canGoForward?: boolean;
}

export interface BrowserViewEventPayload {
  projId: number;
  kind: 'navigate' | 'fail' | 'title' | 'loading' | 'acl_blocked';
  url?: string;
  title?: string;
  canGoBack?: boolean;
  canGoForward?: boolean;
  loading?: boolean;
  errorCode?: number;
  errorDescription?: string;
  reason?: string;
  rule?: string;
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
  writeClipboardText?(text: string): Promise<HostOpResult>;
  openPathSafe(targetPath: string): Promise<HostOpResult>;
  openExternalPath(targetPath: string): Promise<HostOpResult>;
  getStorageDirInfo(): Promise<StorageDirInfo>;
  setStorageDirPref(nextDir: string): Promise<StorageDirPrefResult>;
  setZoomFactor(factor: number): Promise<void> | void;
  setMinimizeToTray(enabled: boolean): Promise<void> | void;
  setWindowTheme(theme: 'dark' | 'light'): Promise<void> | void;
  browserViewCaptureAndHide(projId: number): Promise<string | null>;
  browserViewShowAndSyncBounds(projId: number, rect: BoundsRect): Promise<void>;
  browserViewNavigate(projId: number, url: string): Promise<BrowserNavResult>;
  browserViewAction(projId: number, action: BrowserNavAction, url?: string): Promise<BrowserNavResult>;
  browserViewCdp(projId: number, method: string, params?: Record<string, unknown>): Promise<unknown>;
  browserViewDestroy(projId: number): Promise<void>;
  browserViewSetAcl(projId: number, rules: unknown[]): Promise<void>;
  onBrowserViewEvent(cb: (ev: BrowserViewEventPayload) => void): () => void;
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
  readonly isControlOnly?: boolean;
  readonly hostPlatform?: HostPlatformKind;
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
  nativeH264?: NativeH264SurfaceHandle;
}

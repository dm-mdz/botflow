export type HostPlatformKind = 'desktop' | 'ios' | 'android' | 'harmonyos' | 'web';
export type LegacyHostPlatformKind = HostPlatformKind | 'ipad' | 'android_tablet';
export type HostFormFactor = 'desktop' | 'tablet' | 'phone' | 'foldable';
export type WindowChromeStyle = 'mac' | 'win' | 'linux';
export type MemoryPressureLevel = 'normal' | 'warning' | 'critical';
export type HapticStyle =
  | 'light'
  | 'medium'
  | 'heavy'
  | 'soft'
  | 'rigid'
  | 'selection'
  | 'success'
  | 'warning'
  | 'error';

export interface BoundsRect {
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
}

export interface HostOpResult {
  readonly ok: boolean;
  readonly error?: string;
  readonly errorCode?: string;
}

export interface LocalFileReadResult {
  readonly ok: boolean;
  readonly base64?: string;
  readonly dataBase64?: string;
  readonly sizeBytes?: number;
  readonly mimeType?: string;
  readonly code?: 'EXCEEDS_INLINE_LIMIT' | 'DM_PERM' | 'NOT_FOUND' | 'READ_ERROR' | string;
  readonly errorCode?: string;
  readonly error?: string;
}

export interface NativeClipboardImageResult {
  readonly ok: boolean;
  readonly empty?: boolean;
  readonly name?: string;
  readonly mime?: string;
  readonly dataBase64?: string;
  readonly sizeBytes?: number;
  readonly error?: string;
}

export interface NotificationTapPayload {
  readonly id?: string;
  readonly todoId?: string;
  readonly route?: string;
  readonly routeHint?: string;
  readonly convId?: number;
  readonly botId?: number;
  readonly projId?: number;
  readonly raw?: Readonly<Record<string, unknown>>;
}

export interface MobileSixBridgesHostHandle {
  scanQr?(opts?: Record<string, unknown>): Promise<unknown>;
  pickAndUploadMedia?(req: Record<string, unknown>): Promise<unknown>;
  shareSystem?(req: Record<string, unknown>): Promise<unknown>;
  notifyLocal?(req: Record<string, unknown>): Promise<unknown>;
  getNetworkType?(): Promise<unknown>;
  getLifecycleState?(): Promise<unknown>;
  onNetworkTypeChange?(cb: (networkType: unknown) => void): () => void;
  onLifecycleState?(cb: (state: unknown) => void): () => void;
  onNotificationTap?(cb: (payload: Record<string, unknown>) => void): () => void;
}

export interface ViewportMetricsPayload {
  readonly width: number;
  readonly height: number;
  readonly formFactor: HostFormFactor;
  readonly sizeClass: 'compact' | 'regular';
  readonly orientation: 'portrait' | 'landscape';
  readonly posture?: 'flat' | 'half-opened';
  readonly folded?: boolean;
  readonly safeAreaTop: number;
  readonly safeAreaBottom: number;
  readonly safeAreaLeft: number;
  readonly safeAreaRight: number;
  readonly keyboardHeight: number;
}

export interface NativePreviewWebViewRequest {
  readonly url: string;
  readonly title?: string;
  readonly presentation?: 'sheet' | 'split' | 'modal';
}

export interface PreviewIsolationReport {
  readonly ok: boolean;
  readonly bfHostUndefined: boolean;
  readonly nonPersistentStore: boolean;
  readonly bridgeAbsent: boolean;
  readonly rejectedScheme?: string;
}

export interface NativePreviewWebViewHandle {
  open(
    req: NativePreviewWebViewRequest,
  ): Promise<HostOpResult & { isolation?: PreviewIsolationReport }>;
  close(): Promise<HostOpResult>;
  verifyIsolation(): Promise<PreviewIsolationReport>;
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

export type HostThemeMode = 'system' | 'light' | 'dark';
export type NativeAsrEngine = 'harmony_core_speech' | 'apple_speech_analyzer' | 'apple_sf_speech' | 'android_speech_recognizer' | 'none';
export type NativeAsrErrorCode = 'PERMISSION_DENIED' | 'UNAVAILABLE' | 'BUSY' | 'NETWORK' | 'EMPTY' | 'UNKNOWN';
export type NativeAsrPlatform = LegacyHostPlatformKind | 'macos' | 'win' | 'linux';
export type NativeAsrEventKind = 'partial' | 'final' | 'level' | 'error' | 'end';

export interface NativeAsrProbeResult {
  readonly supported: boolean;
  readonly engine: NativeAsrEngine;
  readonly platform?: NativeAsrPlatform;
  readonly supportsStreamingPartial: boolean;
  readonly supportsOffline: boolean;
  readonly reason?: string;
}

export interface NativeAsrStartOptions {
  readonly language?: string;
  readonly locale?: string;
  readonly preferOffline?: boolean;
}

export interface NativeAsrStartResult extends HostOpResult {
  readonly sessionId?: string;
  readonly engine?: NativeAsrEngine;
  readonly code?: NativeAsrErrorCode;
}

export interface NativeAsrEventPayload {
  readonly sessionId: string;
  readonly kind: NativeAsrEventKind;
  readonly seq: number;
  readonly utteranceId?: string;
  readonly text?: string;
  readonly level?: number;
  readonly speechActive?: boolean;
  readonly errorCode?: NativeAsrErrorCode;
  readonly errorMessage?: string;
  readonly fallbackSuggested?: boolean;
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

export type NativeRemoteInputMode = 'human_exclusive' | 'shared_yield' | 'view_only';
export type NativeRemotePresentationMode = 'mini_centered' | 'fullscreen';
export type HostAccountSecureKey = 'bf_paired_primary_v1' | 'bf_accounts_vault_v2';

export interface HostAccountPartitionWipeResult extends HostOpResult {
  readonly wipedPartitions?: readonly string[];
  readonly pendingAccountIds?: readonly string[];
}

export interface RemoteDeskCapabilities {
  readonly ax_trusted?: boolean;
  readonly screen_capture?: boolean;
  readonly screen_locked?: boolean;
  readonly native_touch?: boolean;
  readonly virtual_display?: boolean;
  readonly audio_up_available?: boolean;
  readonly host_os?: string;
  readonly elevated?: boolean;
}

export interface NativeRemoteDeskTicket {
  readonly sessionId: string;
  readonly protocol: 'af_direct_proto_v6';
  readonly masterKeyB64: string;
  readonly ticketExpiresAtMs: number;
  readonly ticketTtlMs?: number;
  readonly hostAddrs: readonly string[];
  readonly videoPort: number;
  readonly inputPort: number;
  readonly audioPort: number;
  readonly width: number;
  readonly height: number;
  readonly fps: number;
  readonly audioDown: boolean;
  readonly audioUp: boolean;
  readonly audioUpAvailable?: boolean;
  readonly inputMode: NativeRemoteInputMode;
  readonly hostOs?: string;
  readonly hostDeviceId?: string;
  readonly hostName?: string;
  readonly deviceName?: string;
  readonly displayId?: number;
  readonly displays?: readonly Record<string, unknown>[];
  readonly chroma444?: boolean;
  readonly noCursor?: boolean;
  readonly nativeTouch?: boolean;
  readonly supportsVirtualDisplay?: boolean;
  readonly capabilities?: RemoteDeskCapabilities;
  readonly viewProfile?: 'mini' | 'full';
  readonly presentation?: NativeRemotePresentationMode;
  readonly clipboardSync?: boolean;
  readonly skipClipboardSync?: boolean;
  readonly transportMode?: string;
  readonly hybridRelay?: boolean;
  readonly relay?: Record<string, unknown>;
  readonly relaySubtype?: number;
  readonly locale?: string;
  readonly useChineseUI?: boolean;
}

export interface NativeRemoteDeskOpenResult extends HostOpResult {
  readonly sessionId?: string;
  readonly connectedAddr?: string;
  readonly presentation?: NativeRemotePresentationMode;
  readonly viewProfile?: 'mini' | 'full';
  readonly modalPresentation?: boolean;
}

export interface NativeRemoteDeskMetrics {
  readonly connectedAddr: string;
  readonly decodeFps: number;
  readonly rttMs: number;
  readonly packetLossPct: number;
  readonly audioActive: boolean;
}

export interface NativeRemoteDeskHandle {
  openSession(ticket: NativeRemoteDeskTicket, rect: BoundsRect): Promise<NativeRemoteDeskOpenResult>;
  updateBounds(rect: BoundsRect): Promise<void>;
  setPresentationMode?(mode: NativeRemotePresentationMode): Promise<HostOpResult>;
  setClipboardSync?(opts: { clipboardSync: boolean; skipClipboardSync?: boolean }): Promise<HostOpResult>;
  setInputMode(mode: NativeRemoteInputMode): Promise<HostOpResult>;
  setAudio(opts: { audioDown: boolean; audioUp: boolean }): Promise<HostOpResult>;
  sendReleaseAll(): Promise<HostOpResult>;
  closeSession(reason: string): Promise<HostOpResult>;
  setSoftKeyboard?(visible: boolean): Promise<HostOpResult>;
  pushKey?(keys: string): Promise<HostOpResult>;
  pushText?(text: string): Promise<HostOpResult>;
  pushClipboard?(text: string): Promise<HostOpResult>;
  setTouchMode?(mode: string): Promise<HostOpResult>;
  setOrientationMode?(mode: string): Promise<HostOpResult>;
  onMetrics?(cb: (m: NativeRemoteDeskMetrics) => void): () => void;
  onFatalError?(cb: (err: { code: string; message: string }) => void): () => void;
  onReady?(cb: (info: Record<string, unknown>) => void): () => void;
  onState?(cb: (state: Record<string, unknown>) => void): () => void;
  onPresentationRequested?(cb: (ev: { mode: NativeRemotePresentationMode; raw?: Record<string, unknown> }) => void): () => void;
  onDisplaySetRequested?(cb: (req: Record<string, unknown>) => void): () => void;
  onExitRequested?(cb: (ev: { reason: string; raw?: Record<string, unknown> }) => void): () => void;
  onSecInput?(cb: (ev: Record<string, unknown>) => void): () => void;
}

export interface HostCapabilities {
  readonly platform: HostPlatformKind;
  readonly formFactor: HostFormFactor;
  readonly isControlOnly: boolean;
  readonly hasLocalCore: boolean;
  readonly hasNativeFsDialog: boolean;
  readonly hasNativeHttpProxy: boolean;
  readonly hasH264Surface: boolean;
  readonly hasHaptics: boolean;
  readonly hasPreviewWebView: boolean;
  readonly hasEmbeddedBrowserView: boolean;
}

/**
 * Unified 5-host contract shared across Electron (desktop), iOS/iPadOS (WKWebView),
 * Android (WebView), HarmonyOS NEXT (ArkWeb), and headless Web.
 */
export interface BfUnifiedHostApi {
  readonly hostPlatform?: LegacyHostPlatformKind;
  readonly formFactor?: HostFormFactor;
  readonly windowChromeStyle?: WindowChromeStyle;
  readonly isControlOnly?: boolean;
  readonly apiBaseUrl?: string;
  readonly wsUrl?: string;
  readonly authToken?: string;
  readonly primaryDeviceName?: string;

  openPathSafe?(targetPath: string): Promise<HostOpResult>;
  readLocalFileBase64?(filePath: string, maxBytes?: number): Promise<LocalFileReadResult>;
  writeClipboardText?(text: string): Promise<HostOpResult>;
  nativeReadClipboardImage?(): Promise<NativeClipboardImageResult | null>;
  setWindowTheme?(theme: HostThemeMode): Promise<void> | void;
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
  onPowerVisibility?(cb: (hidden: boolean) => void): () => void;
  onMemoryPressure?(cb: (level: MemoryPressureLevel) => void): () => void;
  onViewportMetrics?(cb: (metrics: ViewportMetricsPayload) => void): () => void;
  triggerHaptic?(style: HapticStyle): Promise<HostOpResult>;
  openDirDialog?(opts?: { title?: string }): Promise<string | null>;
  browserViewNavigate?(projId: number, url: string): Promise<HostOpResult>;
  setActiveAccount?(accountId: string | null): Promise<HostOpResult>;
  disposeAccountBrowserPools?(clearStorage?: boolean): Promise<HostOpResult>;
  wipeAccountPartitions?(accountId: string): Promise<HostAccountPartitionWipeResult>;
  coreRestartForAccountSwitch?(accountId: string): Promise<HostOpResult>;
  coreRestart?(): Promise<HostOpResult>;
}

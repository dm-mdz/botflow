import fs from 'node:fs';
export const DESKTOP_SHELL_DEFAULT = { appName: 'BotFlow', version: '3.1.0', formFactor: 'desktop' } as const;
export const SURFACE_DARK = '#181b22', SURFACE_LIGHT = '#f6f7f9', CTRL_CHAR_RE = /[\x00-\x1f\x7f]/, WIN_DRIVE_RE = /^[a-zA-Z]:[\\/]/;
export const errMsg = (err: unknown): string => (err instanceof Error ? err.message : String(err));
export const readJsonFile = <T = Record<string, unknown>>(filePath: string): T | null => { try { return JSON.parse(fs.readFileSync(filePath, 'utf8')) as T; } catch { return null; } };
export type WindowChromeStyle = 'mac' | 'win' | 'linux';
export type ThemeMode = 'dark' | 'light';
export type CoreReadyWaiter = (apiBaseUrl: string, authToken: string, isCancelled: () => boolean) => Promise<void>;
export type BrowserNavAction = 'navigate' | 'back' | 'forward' | 'reload' | 'stop';
export type BrowserTabAction = 'list' | 'new' | 'switch' | 'close';
export interface BrowserTabInfo { tabId: string; url: string; title: string; active: boolean; openerTabId?: string; }
export interface BrowserNavResult { ok: boolean; error?: string; code?: string; url?: string; canGoBack?: boolean; canGoForward?: boolean; tabId?: string; }
export interface BrowserAclRule { ruleType: 'allow' | 'deny'; pattern: string; enabled?: boolean; }
export interface BrowserViewEventPayload { projId: number; kind: 'navigate' | 'fail' | 'title' | 'loading' | 'acl_blocked' | 'tab_opened' | 'tabs_changed'; url?: string; title?: string; canGoBack?: boolean; canGoForward?: boolean; loading?: boolean; errorCode?: number; errorDescription?: string; reason?: string; rule?: string; tabId?: string; openerTabId?: string; tabs?: BrowserTabInfo[]; activeTabId?: string; }
export interface BoundsRect { x: number; y: number; width: number; height: number; }
export interface SecureWebPreferences { readonly preload?: string; readonly partition?: string; readonly contextIsolation: true; readonly sandbox: true; readonly nodeIntegration: false; readonly webSecurity: true; readonly allowRunningInsecureContent: false; readonly backgroundThrottling: true; }
export function createSecureWebPreferences(opts?: { preload?: string; partition?: string }): SecureWebPreferences { return { ...(opts?.preload ? { preload: opts.preload } : {}), ...(opts?.partition ? { partition: opts.partition } : {}), contextIsolation: true, sandbox: true, nodeIntegration: false, webSecurity: true, allowRunningInsecureContent: false, backgroundThrottling: true }; }
export interface BrowserWindowOptions { width: number; height: number; minWidth?: number; minHeight?: number; x?: number; y?: number; show?: boolean; skipTaskbar?: boolean; frame?: boolean; title?: string; icon?: string; autoHideMenuBar?: boolean; transparent?: boolean; focusable?: boolean; alwaysOnTop?: boolean; hasShadow?: boolean; titleBarStyle?: 'default' | 'hidden' | 'hiddenInset' | 'customButtonsOnHover'; trafficLightPosition?: { x: number; y: number }; vibrancy?: string; backgroundColor?: string; webPreferences: SecureWebPreferences; }
export interface WebContentsLike {
  send(channel: string, ...args: unknown[]): void; setZoomFactor(factor: number): void; getZoomFactor(): number;
  getURL(): string; getTitle?(): string; loadURL(url: string): Promise<void> | void; focus?(): void; setBackgroundThrottling?(allowed: boolean): void;
  capturePage(rect?: { x?: number; y?: number; width?: number; height?: number }): Promise<{ getSize?: () => { width: number; height: number }; resize?: (o: { width?: number; height?: number }) => { toDataURL?: () => string; toJPEG?: (q: number) => Buffer }; toDataURL?: () => string; toJPEG?: (q: number) => Buffer }>;
  executeJavaScript(code: string, userGesture?: boolean): Promise<unknown>; on?(event: string, listener: (...args: unknown[]) => void): void;
  setWindowOpenHandler?(handler: (details: { url: string }) => { action: 'allow' | 'deny' }): void;
  canGoBack?(): boolean; canGoForward?(): boolean; goBack?(): void; goForward?(): void; reload?(): void; stop?(): void;
  debugger?: { isAttached(): boolean; attach(ver?: string): void; detach(): void; sendCommand(m: string, p?: Record<string, unknown>): Promise<unknown> };
  session?: { clearStorageData?: () => Promise<void>; webRequest?: { onBeforeRequest?: (fn: (d: { url: string; resourceType?: string }, cb: (r: { cancel?: boolean }) => void) => void) => void } }; destroy?(): void;
}
export interface WebContentsViewLike { readonly webContents: WebContentsLike; setBounds(b: BoundsRect): void; setVisible(v: boolean): void; }
export interface BrowserWindowLike {
  readonly webContents: WebContentsLike; readonly contentView?: { addChildView(v: WebContentsViewLike): void; removeChildView(v: WebContentsViewLike): void };
  show(): void; showInactive?(): void; hide(): void; focus(): void; restore(): void; minimize(): void; maximize(): void; unmaximize(): void;
  isMaximized(): boolean; isMinimized(): boolean; isVisible?(): boolean; isDestroyed?(): boolean; setSkipTaskbar?(skip: boolean): void; moveTop?(): void; getBounds?(): BoundsRect; getNativeWindowHandle?(): Buffer; setVisibleOnAllWorkspaces?(visible: boolean): void; close(): void; destroy(): void; on(e: string, fn: (...args: unknown[]) => void): void; loadURL?(url: string): Promise<void> | void; setBackgroundColor?(color: string): void;
}
export interface MenuItemSpec { label?: string; role?: string; enabled?: boolean; accelerator?: string; type?: 'normal' | 'separator' | 'submenu' | 'checkbox' | 'radio'; click?: () => void; submenu?: MenuItemSpec[]; }
export interface TrayLike { setToolTip(tip: string): void; setContextMenu(menu: unknown): void; on(event: string, listener: (...args: unknown[]) => void): void; destroy(): void; }
export interface AppLike { requestSingleInstanceLock(): boolean; on(e: string, fn: (...args: unknown[]) => void): void; quit(): void; getPath(name: string): string; commandLine?: { appendSwitch(sw: string, value?: string): void }; }
export interface ContextMenuParamsLike { isEditable?: boolean; selectionText?: string; editFlags?: { canCut?: boolean; canCopy?: boolean; canPaste?: boolean; canSelectAll?: boolean }; }
export interface PopupMenuLike { popup?(opts?: { window?: BrowserWindowLike }): void; }
export const getSurfaceBackgroundColor = (theme: ThemeMode): string => (theme === 'dark' ? SURFACE_DARK : SURFACE_LIGHT);
export const createBaseWindowOptions = (theme: ThemeMode, preloadPath: string, extra?: Partial<BrowserWindowOptions>): BrowserWindowOptions => ({ width: 1280, height: 820, minWidth: 960, minHeight: 640, show: true, backgroundColor: getSurfaceBackgroundColor(theme), webPreferences: createSecureWebPreferences({ preload: preloadPath }), ...extra });
export function attachStandardWindowEvents(win: BrowserWindowLike, onMetricsChanged?: () => void): void { const s = () => win.webContents.send('bf:window-state', { maximized: win.isMaximized() }); win.on('maximize', s); win.on('unmaximize', s); win.on('resized', () => onMetricsChanged?.()); }
export function revealWindow(win: BrowserWindowLike | null): void { if (!win || win.isDestroyed?.()) return; if (win.isMinimized()) win.restore(); win.show(); win.focus(); }
export function buildNativeContextMenuTemplate(params: ContextMenuParamsLike): MenuItemSpec[] {
  if (params.isEditable) { const f = params.editFlags; return [{ label: '剪切', role: 'cut', enabled: f?.canCut ?? true }, { label: '复制', role: 'copy', enabled: f?.canCopy ?? true }, { label: '粘贴', role: 'paste', enabled: f?.canPaste ?? true }, { type: 'separator' }, { label: '全选', role: 'selectAll', enabled: f?.canSelectAll ?? true }]; }
  return params.selectionText?.trim() ? [{ label: '复制', role: 'copy' }] : [];
}
export interface PlatformCheckResult { readonly ok: boolean; readonly warnings: string[]; readonly errors: string[]; readonly extraSwitches?: Array<{ name: string; value?: string }>; }
export interface PlatformAdapter {
  readonly chromeStyle: WindowChromeStyle; readonly coreBinaryName: string; readonly trayIconRelPath: string;
  supportsTray(env?: NodeJS.ProcessEnv): boolean; resolveCoreBinaryPath(resourcesDir: string, env?: NodeJS.ProcessEnv): string;
  prelaunchCheck(resourcesDir: string, env?: NodeJS.ProcessEnv): PlatformCheckResult; buildWindowOptions(theme: ThemeMode, preloadPath: string): BrowserWindowOptions;
  attachWindowEvents(win: BrowserWindowLike, onMetricsChanged?: () => void): void; buildApplicationMenu?(appName: string): MenuItemSpec[]; onTrayClick?(win: BrowserWindowLike): void; resolveTrayIconPath?(resourcesDir: string): string;
}

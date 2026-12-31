import path from 'node:path';
import { CTRL_CHAR_RE, WIN_DRIVE_RE, type BoundsRect, type BrowserNavAction, type BrowserNavResult, type BrowserTabAction, type BrowserTabInfo, type ThemeMode, type WindowChromeStyle } from './index.js';
import type { AutofillRequest } from './browser-view-host.js';
import type { RemoteDeskInputMode, RemoteDeskOpResult, RemoteDeskPresentationMode } from './remote-desk-host.js';
import type { MacOsAsrProbeResult, MacOsAsrStartOptions, MacOsAsrStartResult } from './macos-asr-host.js';
import type { StorageDirInfo } from './storage-dir-pref.js';
export const IPC_CHANNELS = {
  openFileDialog: 'bf:openFileDialog', openDirDialog: 'bf:openDirDialog', openPathSafe: 'bf:openPathSafe', openSystemSettings: 'bf:openSystemSettings', getStorageDirInfo: 'bf:getStorageDirInfo', setStorageDirPref: 'bf:setStorageDirPref',
  setZoomFactor: 'bf:setZoomFactor', setMinimizeToTray: 'bf:setMinimizeToTray', browserViewCaptureAndHide: 'bf:browserViewCaptureAndHide', browserViewShowAndSyncBounds: 'bf:browserViewShowAndSyncBounds',
  browserViewNavigate: 'bf:browserViewNavigate', browserViewAction: 'bf:browserViewAction', browserViewCdp: 'bf:browserViewCdp', browserViewAutofill: 'bf:browserViewAutofill', browserViewDestroy: 'bf:browserViewDestroy', browserViewSetAcl: 'bf:browserViewSetAcl', browserViewFocus: 'bf:browserViewFocus', browserViewTabs: 'bf:browserViewTabs',
  pluginList: 'bf:pluginList', pluginEnable: 'bf:pluginEnable', pluginLaunch: 'bf:pluginLaunch', pluginStop: 'bf:pluginStop',
  windowChromeAction: 'bf:windowChromeAction', getWindowChromeStyle: 'bf:getWindowChromeStyle', readClipboardFilePaths: 'bf:readClipboardFilePaths', readLocalFileBase64: 'bf:readLocalFileBase64', uploadLocalFile: 'bf:uploadLocalFile', setWindowTheme: 'bf:setWindowTheme', checkAppUpdate: 'app:checkUpdate', coreRestart: 'bf:coreRestart', setVoiceGlobalShortcut: 'bf:setVoiceGlobalShortcut',
  setActiveAccount: 'bf:setActiveAccount', disposeAccountViews: 'bf:disposeAccountViews', wipeAccountPartitions: 'bf:wipeAccountPartitions', getVaultKek: 'bf:getVaultKek',
  remoteDeskOpen: 'bf:remoteDesk:openSession', remoteDeskClose: 'bf:remoteDesk:closeSession', remoteDeskUpdateBounds: 'bf:remoteDesk:updateBounds', remoteDeskSetPresentationMode: 'bf:remoteDesk:setPresentationMode', remoteDeskSetInputMode: 'bf:remoteDesk:setInputMode', remoteDeskSetAudio: 'bf:remoteDesk:setAudio', remoteDeskSendReleaseAll: 'bf:remoteDesk:sendReleaseAll',
  asrProbe: 'bf:asr:probe', asrStart: 'bf:asr:start', asrStop: 'bf:asr:stop', asrCancel: 'bf:asr:cancel', asrEvent: 'bf:asr:event',
} as const;
export const MAX_LOCAL_FILE_READ_BYTES = 16 * 1024 * 1024;
export interface ReadLocalFileBase64Request { readonly path: string; readonly maxBytes?: number; }
export interface ReadLocalFileBase64Result { readonly ok: boolean; readonly base64?: string; readonly dataBase64?: string; readonly sizeBytes?: number; readonly mimeType?: string; readonly code?: string; readonly errorCode?: string; readonly error?: string; }
export interface UploadLocalFileRequest { readonly path: string; readonly uploadUrl: string; readonly authToken?: string; readonly projId: number; readonly name?: string; readonly mime?: string; }
export interface UploadLocalFileResult { readonly ok: boolean; readonly attachment_id?: string | number; readonly path?: string; readonly sha256?: string; readonly name?: string; readonly mime_type?: string; readonly size_bytes?: number; readonly delivery_mode?: 'inline' | 'path_ref'; readonly errorCode?: string; readonly error?: string; }
const SYSTEM_SETTINGS_URLS: Readonly<Record<string, string>> = { accessibility: 'x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility', screen: 'x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture' };
export interface VoiceGlobalShortcutResult { ok: boolean; code?: string; error?: string; }
const VOICE_ACCEL_RE = /^(?:(?:CommandOrControl|Control|Ctrl|Alt|Option|Shift|Super|Meta|Command|Cmd)\+)*(?:[A-Z0-9]|Space|F(?:[1-9]|10)|Comma|Period|Slash|Backquote|Minus|Equal|BracketLeft|BracketRight|Semicolon|Quote|Backslash)$/;
export const isValidVoiceGlobalAccelerator = (raw: unknown): raw is string => typeof raw === 'string' && raw.length > 0 && raw.length <= 64 && !CTRL_CHAR_RE.test(raw) && VOICE_ACCEL_RE.test(raw);
export type AppUpdateProvider = 'github' | 'gitea';
export type WindowThemeSource = ThemeMode | 'system';
export const normalizeWindowTheme = (raw: unknown): WindowThemeSource => (raw === 'light' || raw === 'system' ? raw : 'dark');
export type AppUpdateErrorCode = 'not-found' | 'rate-limited' | 'login-required' | 'invalid-version' | 'redirect-blocked' | 'config' | 'ipc-unavailable' | 'network';
export interface AppUpdateCheckResult { ok: boolean; provider?: AppUpdateProvider; tagName?: string; htmlUrl?: string; fallbackUrl?: string; notes?: string; status?: number; errorCode?: AppUpdateErrorCode; error?: string; }
export type IpcChannelName = (typeof IPC_CHANNELS)[keyof typeof IPC_CHANNELS];
export type ChromeAction = 'minimize' | 'maximize' | 'unmaximize' | 'close' | 'quit';
const SCHEME_RE = /^[a-zA-Z][a-zA-Z0-9+.-]*:/, BROWSER_NAV_ACTIONS: ReadonlySet<string> = new Set(['navigate', 'back', 'forward', 'reload', 'stop']);
const LOCAL_HOST_RE = /^(?:localhost|127\.0\.0\.1|\[::1\])(?::\d+)?(?:[/?#].*)?$/i, BARE_DOMAIN_RE = /^[a-zA-Z0-9-]+(?:\.[a-zA-Z0-9-]+)+(?::\d+)?(?:[/?#].*)?$/;
const GH_REPO_RE = /^[A-Za-z0-9_.-]+\/[A-Za-z0-9_.-]+$/, SEMVER_RE = /^v?(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?(?:\+[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?$/;
const isValidRepo = (r: string): boolean => GH_REPO_RE.test(r) && !r.split('/').some((s) => s === '.' || s === '..');
const parseHttpUrl = (raw: unknown): URL | null => {
  const s = typeof raw === 'string' ? raw.trim() : '';
  if (!s || CTRL_CHAR_RE.test(s)) return null;
  try { const u = new URL(s); return (u.protocol === 'http:' || u.protocol === 'https:') && u.origin !== 'null' ? u : null; } catch { return null; }
};
const parseUpdateOrigin = (raw: string): string | null => { const u = parseHttpUrl(raw); return u && !u.username && !u.password && (!u.pathname || u.pathname === '/') && !u.search && !u.hash ? u.origin : null; };
const parseTrustedReleaseUrl = (raw: unknown, origin: string, repo: string): string | undefined => { const u = typeof raw === 'string' && !/%2e%2e/i.test(raw) ? parseHttpUrl(raw) : null; return u && u.origin === origin && !u.username && !u.password && u.pathname.startsWith(`/${repo}/`) && !u.pathname.split('/').includes('..') ? (raw as string).trim() : undefined; };
export async function checkConfiguredLatestRelease(reqRepo?: string, env: NodeJS.ProcessEnv = process.env, fetchFn?: typeof fetch, timeoutMs = 8000): Promise<AppUpdateCheckResult> {
  const rawProv = (env.BOTFLOW_UPDATE_PROVIDER ?? '').trim().toLowerCase() || 'github', rawBase = (env.BOTFLOW_UPDATE_BASE_URL ?? '').trim(), rawEnvRepo = (env.BOTFLOW_UPDATE_REPO ?? '').trim(), rawGhRepo = (env.BOTFLOW_GITHUB_REPO ?? '').trim();
  if (rawProv !== 'gitea' && rawProv !== 'github') return { ok: false, errorCode: 'config', error: '更新源配置无效' };
  const provider: AppUpdateProvider = rawProv, isGitea = provider === 'gitea';
  const origin = isGitea ? parseUpdateOrigin(rawBase) : 'https://github.com';
  if ((isGitea && (!origin || !isValidRepo(rawEnvRepo))) || (!isGitea && rawEnvRepo && !isValidRepo(rawEnvRepo))) return { ok: false, provider, errorCode: 'config', error: '更新源配置无效' };
  const repo = isGitea ? rawEnvRepo : rawEnvRepo || (isValidRepo(rawGhRepo) ? rawGhRepo : '') || (typeof reqRepo === 'string' && isValidRepo(reqRepo.trim()) ? reqRepo.trim() : '') || 'dm-mdz/botflow';
  const apiOrigin = isGitea ? origin! : 'https://api.github.com', apiUrl = `${apiOrigin}${isGitea ? '/api/v1' : ''}/repos/${repo}/releases/latest`, fallbackUrl = `${origin}/${repo}/releases`;
  const impl = fetchFn ?? (typeof globalThis.fetch === 'function' ? globalThis.fetch : null);
  if (!impl) return { ok: false, provider, fallbackUrl, errorCode: 'network', error: 'fetch unavailable' };
  const ctrl = typeof AbortController !== 'undefined' ? new AbortController() : null, timer = ctrl && timeoutMs > 0 ? setTimeout(() => ctrl.abort(), timeoutMs) : null;
  try {
    const resp = await impl(apiUrl, { method: 'GET', redirect: 'manual', credentials: 'omit', headers: { Accept: isGitea ? 'application/json' : 'application/vnd.github+json', 'User-Agent': 'BotFlow' }, ...(ctrl ? { signal: ctrl.signal } : {}) });
    if (resp.type === 'opaqueredirect' || (resp.status >= 300 && resp.status < 400) || (resp.url && parseHttpUrl(resp.url)?.origin !== apiOrigin)) return { ok: false, provider, status: resp.status, errorCode: 'redirect-blocked', error: '更新源跳转已拦截' };
    if (!resp.ok) return { ok: false, provider, fallbackUrl, status: resp.status, errorCode: resp.status === 404 ? 'not-found' : resp.status === 429 || (resp.status === 403 && resp.headers?.get?.('x-ratelimit-remaining')?.trim() === '0') ? 'rate-limited' : resp.status === 401 || resp.status === 403 ? 'login-required' : 'network', error: `HTTP ${resp.status}` };
    const data = (await resp.json()) as { tag_name?: unknown; html_url?: unknown; body?: unknown } | null, tagName = typeof data?.tag_name === 'string' ? data.tag_name.trim() : '';
    if (!tagName || !(SEMVER_RE.exec(tagName)?.slice(1, 4).every((p) => Number.isSafeInteger(Number(p)) && Number(p) <= 2147483647) ?? false)) return { ok: false, provider, fallbackUrl, errorCode: 'invalid-version', error: 'invalid release payload' };
    const htmlUrl = parseTrustedReleaseUrl(data?.html_url, origin!, repo), notes = typeof data?.body === 'string' && data.body.trim() ? data.body : undefined;
    return { ok: true, provider, tagName, fallbackUrl, ...(htmlUrl ? { htmlUrl } : {}), ...(notes ? { notes } : {}) };
  } catch (err) {
    return { ok: false, provider, fallbackUrl, errorCode: 'network', error: err instanceof Error ? err.message : 'network error' };
  } finally { if (timer) clearTimeout(timer); }
}
export const checkGithubLatestRelease = (repo = 'dm-mdz/botflow', fetchFn?: typeof fetch, timeoutMs = 8000): Promise<AppUpdateCheckResult> => checkConfiguredLatestRelease(repo, { BOTFLOW_UPDATE_PROVIDER: 'github' }, fetchFn, timeoutMs);
export const isSafeHttpUrl = (raw: string): boolean => parseHttpUrl(raw) !== null;
export function normalizeBrowserUrl(raw: unknown): { ok: true; url: string } | { ok: false; code: string; error: string } {
  const trimmed = typeof raw === 'string' ? raw.trim() : '';
  if (!trimmed) return { ok: false, code: 'EMPTY_URL', error: '请输入有效网址' };
  if (CTRL_CHAR_RE.test(trimmed)) return { ok: false, code: 'INVALID_URL', error: 'Blocked unsafe URL' };
  if (trimmed.toLowerCase() === 'about:blank') return { ok: true, url: 'about:blank' };
  const candidate = LOCAL_HOST_RE.test(trimmed) ? `http://${trimmed}` : BARE_DOMAIN_RE.test(trimmed) ? `https://${trimmed}` : trimmed;
  if (!SCHEME_RE.test(candidate) || !isSafeHttpUrl(candidate)) return { ok: false, code: 'BLOCKED_SCHEME', error: 'Blocked non-http(s) URL' };
  const p = new URL(candidate);
  return p.protocol === 'https:' && p.hostname === 'localhost' && !p.port && (!p.pathname || p.pathname === '/') && !p.search && !p.hash ? { ok: false, code: 'BARE_HTTPS_LOCALHOST', error: '拒绝默认死链 https://localhost，请指定本地端口（如 http://localhost:3000）或有效网址' } : { ok: true, url: candidate };
}
export function isSafeExternalPath(target: string): boolean {
  const trimmed = typeof target === 'string' ? target.trim() : '';
  if (!trimmed || CTRL_CHAR_RE.test(trimmed) || trimmed.startsWith('\\\\') || trimmed.startsWith('//')) return false;
  if (SCHEME_RE.test(trimmed) && !WIN_DRIVE_RE.test(trimmed)) return isSafeHttpUrl(trimmed);
  return !(WIN_DRIVE_RE.test(trimmed) ? trimmed.slice(2) : trimmed).includes(':') && !path.normalize(trimmed).split(/[\\/]/).includes('..');
}
export const clampZoomFactor = (factor: number): number => (Number.isFinite(factor) ? Math.min(1.5, Math.max(0.7, Math.round(factor * 100) / 100)) : 1.0);
export interface IpcMainLike { handle(channel: string, listener: (event: unknown, ...args: unknown[]) => unknown): void; }
export interface ShellBridgeHandlers {
  openFileDialog(opts?: { multiple?: boolean; filters?: string[] }): Promise<string[]>; openDirDialog(): Promise<string | null>; openPathSafe(targetPath: string): Promise<{ ok: boolean; error?: string }>; getStorageDirInfo(): Promise<StorageDirInfo>;
  setStorageDirPref(nextDir: string | null): Promise<{ ok: boolean; needsRestart: boolean; error?: string }>; setZoomFactor(factor: number): Promise<void>; setMinimizeToTray(enabled: boolean): Promise<void>;
  browserViewCaptureAndHide(projId: number): Promise<string | null>; browserViewShowAndSyncBounds(projId: number, rect: BoundsRect): Promise<void>; browserViewNavigate(projId: number, url: string): Promise<BrowserNavResult>;
  browserViewAction?(projId: number, action: BrowserNavAction, url?: string): Promise<BrowserNavResult>; browserViewCdp?(projId: number, method: string, params?: Record<string, unknown>): Promise<unknown>;
  browserViewAutofill(projId: number, req: AutofillRequest): Promise<{ filled: number }>; browserViewDestroy(projId: number): Promise<void>; browserViewSetAcl?(projId: number, rules: unknown[]): Promise<void>;
  browserViewFocus?(projId: number, tabId?: string): Promise<void>; browserViewTabs?(projId: number, op: BrowserTabAction, arg?: string): Promise<{ ok: boolean; activeTabId: string; tabs: BrowserTabInfo[] }>;
  openSystemSettings?(pane: 'accessibility' | 'screen'): Promise<{ ok: boolean; error?: string }>;
  pluginList(): Promise<unknown[]>; pluginEnable(pluginId: string, enabled: boolean): Promise<{ ok: boolean; error?: string }>; pluginLaunch(pluginId: string): Promise<{ pid?: number; port?: number; reused?: boolean; origin?: string; entryUrl?: string }>; pluginStop(): Promise<void>;
  windowChromeAction(action: ChromeAction): Promise<void>; getWindowChromeStyle(): WindowChromeStyle; readClipboardFilePaths?(): Promise<string[]>; readLocalFileBase64?(req: ReadLocalFileBase64Request): Promise<ReadLocalFileBase64Result>; uploadLocalFile?(req: UploadLocalFileRequest): Promise<UploadLocalFileResult>; setWindowTheme?(theme: WindowThemeSource): Promise<void>; checkAppUpdate?(repo?: string): Promise<AppUpdateCheckResult>; coreRestart?(): Promise<{ ok: boolean; error?: string }>; setVoiceGlobalShortcut?(accel: string | null): Promise<VoiceGlobalShortcutResult>; isMainSender?(sender: unknown): boolean;
  setActiveAccount?(accountId: string | null): Promise<{ ok: boolean; activeAccountId?: string | null; error?: string }>; disposeAccountViews?(clearStorage?: boolean): Promise<{ ok: boolean; error?: string }>; wipeAccountPartitions?(accountId: string): Promise<{ ok: boolean; wipedPartitions?: string[]; error?: string }>; getVaultKek?(): Promise<{ ok: boolean; kekBase64?: string; error?: string }>;
  remoteDeskOpen?(ticket: Record<string, unknown>, rect: BoundsRect): Promise<RemoteDeskOpResult>; remoteDeskClose?(reason: string): Promise<RemoteDeskOpResult>; remoteDeskUpdateBounds?(rect: BoundsRect): Promise<void>; remoteDeskSetPresentationMode?(mode: RemoteDeskPresentationMode): Promise<RemoteDeskOpResult>; remoteDeskSetInputMode?(mode: RemoteDeskInputMode): Promise<RemoteDeskOpResult>; remoteDeskSetAudio?(opts: { audioDown: boolean; audioUp: boolean }): Promise<RemoteDeskOpResult>; remoteDeskSendReleaseAll?(): Promise<RemoteDeskOpResult>;
  asrProbe?(): Promise<MacOsAsrProbeResult>; asrStart?(opts?: MacOsAsrStartOptions): Promise<MacOsAsrStartResult>; asrStop?(sessionId?: string): Promise<{ ok: boolean; error?: string }>; asrCancel?(sessionId?: string): Promise<{ ok: boolean; error?: string }>;
}
export function registerIpcHandlers(ipcMain: IpcMainLike, h: ShellBridgeHandlers): void {
  const navWith = (id: unknown, u: unknown, viaAction: boolean) => { const n = normalizeBrowserUrl(u); return !n.ok ? Promise.resolve({ ok: false, code: n.code, error: n.error }) : (viaAction && h.browserViewAction ? h.browserViewAction(Number(id), 'navigate', n.url) : h.browserViewNavigate(Number(id), n.url)); };
  const handlers: Partial<Record<keyof typeof IPC_CHANNELS, (...a: unknown[]) => unknown>> = {
    openFileDialog: (o) => h.openFileDialog(o as { multiple?: boolean; filters?: string[] }), openDirDialog: () => h.openDirDialog(), getStorageDirInfo: () => h.getStorageDirInfo(), pluginList: () => h.pluginList(), pluginStop: () => h.pluginStop(), windowChromeAction: (a) => h.windowChromeAction(a as ChromeAction), getWindowChromeStyle: () => h.getWindowChromeStyle(),
    openPathSafe: (p) => (typeof p === 'string' && isSafeExternalPath(p) ? h.openPathSafe(p) : Promise.resolve({ ok: false, error: 'Blocked unsafe path or protocol' })),
    openSystemSettings: (pane) => { const k = String(pane ?? '').trim(); return !SYSTEM_SETTINGS_URLS[k] ? Promise.resolve({ ok: false, error: 'Unsupported settings pane' }) : (h.openSystemSettings ? h.openSystemSettings(k as 'accessibility' | 'screen') : h.openPathSafe(SYSTEM_SETTINGS_URLS[k]!)); },
    setStorageDirPref: (p) => (p === null || p === '' || (typeof p === 'string' && isSafeExternalPath(p)) ? h.setStorageDirPref(p === '' ? null : (p as string | null)) : Promise.resolve({ ok: false, needsRestart: false, error: 'Unsafe storage directory path' })),
    setZoomFactor: (f) => h.setZoomFactor(clampZoomFactor(Number(f))), setMinimizeToTray: (v) => h.setMinimizeToTray(Boolean(v)),
    browserViewCaptureAndHide: (id) => h.browserViewCaptureAndHide(Number(id)), browserViewShowAndSyncBounds: (id, r) => h.browserViewShowAndSyncBounds(Number(id), r as BoundsRect), browserViewNavigate: (id, u) => navWith(id, u, false),
    browserViewAction: (id, a, u) => { const act = String(a) as BrowserNavAction; return !BROWSER_NAV_ACTIONS.has(act) ? Promise.resolve({ ok: false, code: 'INVALID_ACTION', error: 'Unsupported browser action' }) : act === 'navigate' ? navWith(id, u, true) : (h.browserViewAction ? h.browserViewAction(Number(id), act) : Promise.resolve({ ok: false, error: 'Browser action handler unavailable' })); },
    browserViewCdp: (id, m, p) => (h.browserViewCdp ? h.browserViewCdp(Number(id), String(m), (p && typeof p === 'object' ? p : {}) as Record<string, unknown>) : Promise.reject(new Error('CDP handler unavailable'))),
    browserViewAutofill: (id, req) => h.browserViewAutofill(Number(id), req as AutofillRequest), browserViewDestroy: (id) => h.browserViewDestroy(Number(id)),
    browserViewSetAcl: (id, r) => (h.browserViewSetAcl ? h.browserViewSetAcl(Number(id), Array.isArray(r) ? r : []) : Promise.resolve()),
    browserViewFocus: (id, tid) => (h.browserViewFocus ? h.browserViewFocus(Number(id), typeof tid === 'string' ? tid : undefined) : Promise.resolve()),
    browserViewTabs: (id, op, arg) => (h.browserViewTabs ? h.browserViewTabs(Number(id), String(op) as BrowserTabAction, typeof arg === 'string' ? arg : undefined) : Promise.resolve({ ok: false, activeTabId: '', tabs: [] })),
    pluginEnable: (id, en) => h.pluginEnable(String(id), Boolean(en)), pluginLaunch: (id) => h.pluginLaunch(String(id)),
    readClipboardFilePaths: () => (h.readClipboardFilePaths ? h.readClipboardFilePaths() : Promise.resolve([])),
    setWindowTheme: (t) => (h.setWindowTheme ? h.setWindowTheme(normalizeWindowTheme(t)) : Promise.resolve()),
    checkAppUpdate: (r) => { const repo = typeof r === 'string' ? r : undefined; return h.checkAppUpdate ? h.checkAppUpdate(repo) : checkConfiguredLatestRelease(repo); },
    setVoiceGlobalShortcut: (a) => a === null || a === '' ? (h.setVoiceGlobalShortcut ? h.setVoiceGlobalShortcut(null) : Promise.resolve({ ok: false, code: 'UNSUPPORTED' })) : !isValidVoiceGlobalAccelerator(a) ? Promise.resolve({ ok: false, code: 'INVALID_ACCELERATOR', error: 'Invalid voice shortcut accelerator' }) : (h.setVoiceGlobalShortcut ? h.setVoiceGlobalShortcut(a) : Promise.resolve({ ok: false, code: 'UNSUPPORTED' })),
  };
  for (const [k, fn] of Object.entries(handlers)) ipcMain.handle(IPC_CHANNELS[k as keyof typeof IPC_CHANNELS], (_e, ...a) => fn!(...a));
  const checkMain = (ev: unknown): boolean => { const s = (ev as { sender?: unknown } | null)?.sender; return s === undefined || !h.isMainSender || h.isMainSender(s); };
  const perm = (error: string) => Promise.resolve({ ok: false, code: 'DM_PERM', errorCode: 'DM_PERM', error });
  const regMain = (ch: IpcChannelName, fn: (...a: unknown[]) => unknown, onDeny: () => unknown = () => perm('DM_PERM: main window only')) => {
    ipcMain.handle(ch, (ev, ...a) => (checkMain(ev) ? fn(...a) : onDeny()));
  };
  const callOr = (fn: ((...a: never[]) => unknown) | undefined, fallback: string, ...args: unknown[]) => (fn ? (fn as (...a: unknown[]) => unknown)(...args) : perm(fallback));
  const acctRe = /^[a-zA-Z0-9_-]{1,64}$/;
  regMain(IPC_CHANNELS.coreRestart, () => (h.coreRestart ? h.coreRestart() : Promise.resolve({ ok: false, error: 'Core restart handler unavailable' })), () => Promise.resolve({ ok: false, error: 'Forbidden: main window only' }));
  regMain(IPC_CHANNELS.readLocalFileBase64, (a0, a1) => {
    const isStr = typeof a0 === 'string', obj = !isStr && a0 && typeof a0 === 'object' ? (a0 as { path?: unknown; maxBytes?: unknown }) : null;
    const filePath = typeof (isStr ? a0 : obj?.path) === 'string' ? String(isStr ? a0 : obj?.path).trim() : '', rawMax = isStr ? a1 : obj?.maxBytes, parsed = rawMax === undefined ? MAX_LOCAL_FILE_READ_BYTES : Number(rawMax);
    if (!filePath || !isSafeExternalPath(filePath) || !Number.isFinite(parsed) || parsed <= 0) return perm('path not session-allowlisted');
    return callOr(h.readLocalFileBase64, 'local file read unavailable', { path: filePath, maxBytes: Math.min(Math.floor(parsed), MAX_LOCAL_FILE_READ_BYTES) });
  }, () => perm('main window only'));
  regMain(IPC_CHANNELS.uploadLocalFile, (rawReq) => {
    const r = (rawReq && typeof rawReq === 'object' ? rawReq : {}) as Partial<UploadLocalFileRequest>, filePath = typeof r.path === 'string' ? r.path.trim() : '', uploadUrl = typeof r.uploadUrl === 'string' ? r.uploadUrl.trim() : '', projId = Number(r.projId);
    if (!filePath || !isSafeExternalPath(filePath) || !isSafeHttpUrl(uploadUrl) || !Number.isInteger(projId) || projId <= 0) return perm('DM_PERM: invalid local upload request');
    return callOr(h.uploadLocalFile, 'DM_PERM: local file upload unavailable', { path: filePath, uploadUrl, projId, ...(typeof r.authToken === 'string' ? { authToken: r.authToken } : {}), ...(typeof r.name === 'string' ? { name: r.name } : {}), ...(typeof r.mime === 'string' ? { mime: r.mime } : {}) });
  });
  const rdCall = (fn: ((...a: never[]) => unknown) | undefined, ...args: unknown[]) => callOr(fn, 'remoteDesk unavailable', ...args);
  const mainTable: Array<[IpcChannelName, (...a: unknown[]) => unknown]> = [
    [IPC_CHANNELS.setActiveAccount, (id) => (id !== null && id !== '' && (typeof id !== 'string' || !acctRe.test(id.trim())) ? perm('invalid accountId') : callOr(h.setActiveAccount, 'setActiveAccount unavailable', id === null || id === '' ? null : id.trim()))],
    [IPC_CHANNELS.disposeAccountViews, (c) => callOr(h.disposeAccountViews, 'disposeAccountViews unavailable', Boolean(c))],
    [IPC_CHANNELS.wipeAccountPartitions, (id) => (typeof id !== 'string' || !acctRe.test(id.trim()) ? perm('invalid accountId') : callOr(h.wipeAccountPartitions, 'wipeAccountPartitions unavailable', id.trim()))],
    [IPC_CHANNELS.getVaultKek, () => callOr(h.getVaultKek, 'vault kek unavailable')],
    [IPC_CHANNELS.remoteDeskOpen, (tk, r) => (!tk || typeof tk !== 'object' ? perm('invalid remote desk ticket') : rdCall(h.remoteDeskOpen, tk, r ?? {}))],
    [IPC_CHANNELS.remoteDeskClose, (r) => rdCall(h.remoteDeskClose, typeof r === 'string' ? r : 'user_close')],
    [IPC_CHANNELS.remoteDeskSetPresentationMode, (m) => rdCall(h.remoteDeskSetPresentationMode, String(m))],
    [IPC_CHANNELS.remoteDeskSetInputMode, (m) => rdCall(h.remoteDeskSetInputMode, String(m))],
    [IPC_CHANNELS.remoteDeskSetAudio, (o) => rdCall(h.remoteDeskSetAudio, o ?? {})],
    [IPC_CHANNELS.remoteDeskSendReleaseAll, () => rdCall(h.remoteDeskSendReleaseAll)],
    [IPC_CHANNELS.asrProbe, () => (h.asrProbe ? h.asrProbe() : Promise.resolve({ supported: false, engine: 'none', platform: process.platform === 'darwin' ? 'macos' : (process.platform === 'win32' ? 'win' : 'linux'), supportsStreamingPartial: false, supportsOffline: false, reason: 'UNAVAILABLE' }))],
    [IPC_CHANNELS.asrStart, (o) => callOr(h.asrStart, 'asr unavailable', o && typeof o === 'object' ? o : undefined)],
    [IPC_CHANNELS.asrStop, (sid) => callOr(h.asrStop, 'asr unavailable', typeof sid === 'string' ? sid : undefined)],
    [IPC_CHANNELS.asrCancel, (sid) => callOr(h.asrCancel, 'asr unavailable', typeof sid === 'string' ? sid : undefined)],
  ];
  for (const [ch, fn] of mainTable) regMain(ch, fn);
  regMain(IPC_CHANNELS.remoteDeskUpdateBounds, (r) => (h.remoteDeskUpdateBounds ? h.remoteDeskUpdateBounds((r ?? {}) as BoundsRect) : Promise.resolve()), () => Promise.resolve());
}

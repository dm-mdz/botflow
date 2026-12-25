import fs from 'node:fs';
import http from 'node:http';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { bootstrapShell, type RunningShell } from './main.js';
import { readClipboardFilePaths, type ClipboardLike } from './clipboard-files.js';
import { delayUnref } from './dao-runtime.js';
import { createPluginProtocolHandler, PLUGIN_PROTOCOL } from './plugin-host.js';
import { resolvePlatformAdapter } from '../plat/index.js';
import type { SpawnCoreFn } from './core-supervisor.js';
import { buildNativeContextMenuTemplate, type AppLike, type BrowserWindowLike, type BrowserWindowOptions, type ContextMenuParamsLike, type CoreReadyWaiter, type MenuItemSpec, type PopupMenuLike, type TrayLike, type WebContentsViewLike } from './index.js';
import type { PreloadHostMeta } from './preload.js';

export { buildNativeContextMenuTemplate, type ContextMenuParamsLike, type PopupMenuLike };
export interface WebFrameMainLike { readonly url?: string; readonly origin?: string; executeJavaScript(code: string): Promise<unknown>; }
export interface PermissionDetailsLike { mediaTypes?: ReadonlyArray<string>; mediaType?: string; requestingUrl?: string; isMainFrame?: boolean; }
export interface ElectronModuleLike {
  app: AppLike & { whenReady(): Promise<void>; setPath?(name: string, value: string): void; disableHardwareAcceleration?(): void; isPackaged?: boolean };
  BrowserWindow: new (opts: BrowserWindowOptions) => BrowserWindowLike;
  WebContentsView?: new (opts: { webPreferences: BrowserWindowOptions['webPreferences'] }) => WebContentsViewLike;
  screen?: { getPrimaryDisplay(): { workAreaSize?: { width: number; height: number } } };
  ipcMain: { handle(ch: string, fn: (e: unknown, ...a: unknown[]) => unknown): void; on?(ch: string, fn: (e: { sender?: unknown; returnValue?: unknown }) => void): void };
  Menu: { buildFromTemplate(t: MenuItemSpec[]): PopupMenuLike | unknown; setApplicationMenu(m: unknown): void };
  Tray: new (icon: string) => TrayLike;
  dialog: { showErrorBox(t: string, c: string): void; showOpenDialog(o: Record<string, unknown>): Promise<{ canceled: boolean; filePaths: string[] }> };
  shell: { openExternal(u: string): Promise<void>; openPath(p: string): Promise<string> };
  clipboard?: ClipboardLike; nativeTheme?: { themeSource: 'system' | 'light' | 'dark' }; net?: { fetch?: typeof fetch };
  globalShortcut?: { register(accelerator: string, callback: () => void): boolean; unregister(accelerator: string): void; unregisterAll(): void };
  powerMonitor?: { on(event: string, listener: () => void): void };
  webFrameMain?: { fromId(processId: number, routingId: number): WebFrameMainLike | null | undefined };
  session?: { defaultSession?: { setPermissionRequestHandler?(fn: (wc: unknown, p: string, cb: (ok: boolean) => void, d?: PermissionDetailsLike) => void): void; setPermissionCheckHandler?(fn: (wc: unknown, p: string, origin: string, d?: PermissionDetailsLike) => boolean): void } };
  systemPreferences?: {
    askForMediaAccess?(mediaType: 'microphone' | 'camera'): Promise<boolean>;
    getMediaAccessStatus?(mediaType: 'microphone' | 'camera' | 'screen'): string;
    isTrustedAccessibilityClient?(prompt: boolean): boolean;
  };
  protocol?: {
    registerSchemesAsPrivileged?(schemes: ReadonlyArray<{ scheme: string; privileges: Record<string, boolean> }>): void;
    handle?(scheme: string, handler: (request: Request) => Promise<Response> | Response): void;
  };
}
const LOCAL_SUBFRAME_ORIGIN_RE = /^http:\/\/(?:127\.0\.0\.1|localhost):\d+$/;
function resolveSubframeOrigin(frame?: WebFrameMainLike | null): string | null {
  const raw = frame?.origin && frame.origin !== 'null' ? frame.origin : frame?.url;
  if (!raw) return null;
  try { const u = new URL(raw), origin = `${u.protocol}//${u.host}`; return LOCAL_SUBFRAME_ORIGIN_RE.test(origin) ? origin : null; } catch { return null; }
}
export function attachPluginSubframeAuth(win: BrowserWindowLike, getToken: (origin: string) => string | null, webFrameMain?: ElectronModuleLike['webFrameMain']): void {
  const wc = win.webContents;
  const inject = (isMain: unknown, pid: unknown, rid: unknown) => {
    if (isMain === true || typeof pid !== 'number' || typeof rid !== 'number') return;
    const frame = webFrameMain?.fromId(pid, rid), origin = resolveSubframeOrigin(frame), token = origin ? getToken(origin) : null;
    if (!frame || !token) return;
    const code = `(()=>{try{window.sessionStorage.setItem('dao-token',${JSON.stringify(token)});if(!window.__bfDaoAuthRetried){let n=0;const tick=()=>{if(window.__bfDaoAuthRetried)return;const b=document.querySelector('#dk-alert.on [data-a="retry"]');if(b){window.__bfDaoAuthRetried=true;b.click();return;}if(++n<20)setTimeout(tick,100);};tick();}return true;}catch(_){return false;}})()`;
    void Promise.resolve(frame.executeJavaScript(code)).catch(() => undefined);
  };
  wc.on?.('did-frame-navigate', (_ev, _url, _code, _text, isMain, pid, rid) => inject(isMain, pid, rid));
  wc.on?.('did-frame-finish-load', (_ev, isMain, pid, rid) => inject(isMain, pid, rid));
}
export function attachNativeContextMenu(win: BrowserWindowLike, menuApi: ElectronModuleLike['Menu']): void {
  win.webContents.on?.('context-menu', (_event: unknown, rawParams: unknown) => {
    const template = buildNativeContextMenuTemplate((rawParams ?? {}) as ContextMenuParamsLike);
    if (template.length > 0) (menuApi.buildFromTemplate(template) as PopupMenuLike | null | undefined)?.popup?.({ window: win });
  });
}
export interface MacTccStatus { microphone: string; screen: string; accessibility: boolean; }
export function queryMacTccStatus(sysPrefs?: ElectronModuleLike['systemPreferences'], platform: NodeJS.Platform = process.platform): MacTccStatus {
  if (platform !== 'darwin') return { microphone: 'granted', screen: 'granted', accessibility: true };
  return { microphone: sysPrefs?.getMediaAccessStatus?.('microphone') ?? 'unknown', screen: sysPrefs?.getMediaAccessStatus?.('screen') ?? 'unknown', accessibility: Boolean(sysPrefs?.isTrustedAccessibilityClient?.(false)) };
}
export function attachMainAudioPermissions(el: Pick<ElectronModuleLike, 'session' | 'systemPreferences'>, getMainWindow: () => BrowserWindowLike | null, platform: NodeJS.Platform = process.platform): void {
  const sess = el.session?.defaultSession;
  if (!sess) return;
  let inFlightMicPrompt: Promise<boolean> | null = null;
  const isMainFile = (wc: unknown, d?: PermissionDetailsLike, origin?: string): boolean => {
    const win = getMainWindow(), mainWc = win && !win.isDestroyed?.() ? win.webContents : null;
    return Boolean(mainWc && wc === mainWc && d?.isMainFrame !== false && (d?.requestingUrl || (origin && origin !== 'null' ? origin : '') || mainWc.getURL?.() || '').startsWith('file://'));
  };
  const isAudio = (perm: string, d?: PermissionDetailsLike): boolean => perm === 'media' && !(d?.mediaType && d.mediaType !== 'audio' && d.mediaType !== 'unknown') && !d?.mediaTypes?.some((t) => t !== 'audio');
  const isClip = (perm: string): boolean => perm === 'clipboard-sanitized-write' || perm === 'clipboard-read';
  sess.setPermissionCheckHandler?.((wc, perm, origin, d) => isMainFile(wc, d, origin) && (isClip(perm) || (isAudio(perm, d) && (platform !== 'darwin' || !['denied', 'restricted'].includes(el.systemPreferences?.getMediaAccessStatus?.('microphone') ?? '')))));
  sess.setPermissionRequestHandler?.((wc, perm, cb, d) => {
    if (!isMainFile(wc, d) || (!isClip(perm) && !isAudio(perm, d))) { cb(false); return; }
    if (isClip(perm) || platform !== 'darwin' || !el.systemPreferences?.askForMediaAccess) { cb(true); return; }
    if (!inFlightMicPrompt) {
      try {
        inFlightMicPrompt = Promise.resolve(el.systemPreferences.askForMediaAccess('microphone'))
          .then((ok) => Boolean(ok), () => false)
          .finally(() => { inFlightMicPrompt = null; });
      } catch {
        inFlightMicPrompt = null;
        cb(false);
        return;
      }
    }
    void inFlightMicPrompt.then((ok) => cb(ok), () => cb(false));
  });
}
export function clampWindowOptionsToWorkArea(wOpts: BrowserWindowOptions, workArea?: { width: number; height: number } | null): BrowserWindowOptions {
  if (!workArea || workArea.width <= 0 || workArea.height <= 0) return wOpts;
  const width = Math.min(wOpts.width, Math.floor(workArea.width)), height = Math.min(wOpts.height, Math.floor(workArea.height));
  return { ...wOpts, width, height, ...(wOpts.minWidth != null ? { minWidth: Math.min(wOpts.minWidth, width) } : {}), ...(wOpts.minHeight != null ? { minHeight: Math.min(wOpts.minHeight, height) } : {}) };
}
export function resolveElectronPaths(resourcesDir: string, entryDir: string) {
  const pick = (candidates: string[]) => candidates.find((p) => fs.existsSync(p)) ?? candidates[0]!;
  const uiIdx = pick([['app', 'ui', 'index.html'], ['app.asar', 'ui', 'index.html'], ['app.asar', 'ui', 'dist', 'index.html'], ['ui', 'index.html']].map((s) => path.join(resourcesDir, ...s)).concat(path.resolve(entryDir, '..', '..', 'ui', 'index.html')));
  const preloadPath = pick([path.join(entryDir, 'preload-entry.cjs'), ...[['app', 'shell', 'common'], ['app.asar', 'shell', 'common'], ['app.asar', 'dist', 'common'], ['shell', 'common']].map((s) => path.join(resourcesDir, ...s, 'preload-entry.cjs'))]);
  return { resourcesDir, preloadPath, uiEntryUrl: pathToFileURL(uiIdx).href };
}
export function buildLaunchArgv(rawArgv: readonly string[], env: NodeJS.ProcessEnv = process.env): string[] {
  const argv = [...rawArgv];
  if (env.BOTFLOW_DATA_DIR && !argv.some((a) => a === '--data-dir' || a.startsWith('--data-dir='))) argv.push('--data-dir', env.BOTFLOW_DATA_DIR);
  if (env.BOTFLOW_PORT && !argv.includes('--port')) argv.push('--port', env.BOTFLOW_PORT);
  if (!argv.includes('--http-port')) {
    const i = argv.indexOf('--port'), tcp = i >= 0 && argv[i + 1] ? Number(argv[i + 1]) || 41688 : 41688;
    argv.push('--http-port', env.BOTFLOW_HTTP_PORT || String(tcp + 1));
  }
  return argv;
}
export async function waitForLocalCoreReady(
  apiBaseUrl: string, authToken: string, isCancelled: () => boolean, opts?: { timeoutMs?: number; pollMs?: number },
): Promise<void> {
  const deadline = Date.now() + Math.max(0, opts?.timeoutMs ?? 5000), pollMs = Math.max(5, opts?.pollMs ?? 25);
  let url: URL;
  try { url = new URL('/rpc', apiBaseUrl); } catch { return; }
  const payload = '{"jsonrpc":"2.0","id":1,"method":"dm.ping","params":{}}';
  const headers: http.OutgoingHttpHeaders = { 'Content-Type': 'application/json', 'Content-Length': Buffer.byteLength(payload), ...(authToken ? { Authorization: `Bearer ${authToken}` } : {}) };
  const probe = (maxMs: number): Promise<boolean> => new Promise((resolve) => {
    let settled = false;
    const done = (ok: boolean) => { if (!settled) { settled = true; resolve(ok); } };
    const req = http.request({ hostname: url.hostname, port: url.port, path: url.pathname, method: 'POST', timeout: Math.max(50, maxMs), headers }, (res) => { res.resume(); done((res.statusCode ?? 0) > 0); });
    req.on('error', () => done(false));
    req.on('timeout', () => { req.destroy(); done(false); });
    req.end(payload);
  });
  while (!isCancelled()) {
    const rem = deadline - Date.now();
    if (rem <= 0 || await probe(Math.min(500, rem)) || isCancelled()) return;
    const wait = Math.min(pollMs, deadline - Date.now());
    if (wait <= 0) return;
    await delayUnref(wait);
  }
}
export async function launchElectronRuntime(el: ElectronModuleLike, opts?: { resourcesDir?: string; entryDir?: string; argv?: readonly string[]; env?: NodeJS.ProcessEnv; skipManifestCheck?: boolean; spawnCoreFn?: SpawnCoreFn; waitForCoreReady?: CoreReadyWaiter; platform?: NodeJS.Platform }): Promise<RunningShell | null> {
  const env = opts?.env ?? process.env;
  if (env.BOTFLOW_USER_DATA_DIR) el.app.setPath?.('userData', path.resolve(env.BOTFLOW_USER_DATA_DIR));
  try { el.protocol?.registerSchemesAsPrivileged?.([{ scheme: PLUGIN_PROTOCOL, privileges: { standard: true, secure: true, supportFetchAPI: true, corsEnabled: true } }]); } catch { /* ignore */ }
  const entryDir = opts?.entryDir ?? path.dirname(fileURLToPath(import.meta.url));
  const envResDir = !el.app.isPackaged && env.BOTFLOW_RESOURCES_DIR ? path.resolve(env.BOTFLOW_RESOURCES_DIR) : undefined;
  const resDir = opts?.resourcesDir ?? envResDir ?? ((process as NodeJS.Process & { resourcesPath?: string }).resourcesPath || path.resolve(entryDir, '..', '..'));
  const paths = resolveElectronPaths(resDir, entryDir), platform = opts?.platform ?? process.platform, adapter = resolvePlatformAdapter(platform);
  const rawArgv = opts?.argv ?? process.argv.slice(1);
  if (env.BOTFLOW_DISABLE_GPU === '1') el.app.disableHardwareAcceleration?.();
  if (platform === 'linux') {
    const hasOzoneArg = rawArgv.some((a) => /^--ozone-platform(?:-hint)?(?:=|$)/.test(a));
    for (const sw of adapter.prelaunchCheck(resDir, env).extraSwitches ?? []) if (!hasOzoneArg || !sw.name.startsWith('ozone-platform')) el.app.commandLine?.appendSwitch(sw.name, sw.value);
  }
  el.app.on('child-process-gone', (_ev, d) => { const det = (d ?? {}) as { type?: string; reason?: string; exitCode?: number }; console.warn(`[botflow-shell] child-process-gone type=${det.type ?? '?'} reason=${det.reason ?? '?'} code=${det.exitCode ?? '?'}`); });
  await el.app.whenReady();
  let activeWin: BrowserWindowLike | null = null, activeMeta: PreloadHostMeta | null = null, runningRef: RunningShell | null = null;
  attachMainAudioPermissions(el, () => activeWin, platform);
  el.ipcMain.on?.('bf:host-meta-sync', (ev) => { ev.returnValue = activeWin && ev.sender === activeWin.webContents ? activeMeta : null; });
  el.ipcMain.on?.('bf:read-clipboard-file-paths-sync', (ev) => { ev.returnValue = activeWin && ev.sender === activeWin.webContents ? readClipboardFilePaths(el.clipboard, { platform }) : []; });
  const running = bootstrapShell({
    app: el.app, ipcMain: el.ipcMain, globalShortcut: el.globalShortcut, resourcesDir: paths.resourcesDir, preloadPath: paths.preloadPath, uiEntryUrl: paths.uiEntryUrl,
    adapter: opts?.platform ? adapter : undefined, env, argv: buildLaunchArgv(rawArgv, env),
    skipManifestCheck: opts?.skipManifestCheck ?? !el.app.isPackaged, spawnCoreFn: opts?.spawnCoreFn,
    waitForCoreReady: opts?.waitForCoreReady ?? (opts?.spawnCoreFn ? undefined : waitForLocalCoreReady),
    createWindow: (wOpts, meta) => {
      activeMeta = meta;
      const iconPath = platform === 'linux' ? path.join(paths.resourcesDir, adapter.trayIconRelPath) : '';
      const clamped = clampWindowOptionsToWorkArea(wOpts, el.screen?.getPrimaryDisplay?.()?.workAreaSize);
      const isE2eBg = env.BOTFLOW_E2E_BACKGROUND === '1';
      const winOpts: BrowserWindowOptions = {
        ...clamped,
        ...(iconPath && fs.existsSync(iconPath) ? { icon: iconPath } : {}),
        ...(isE2eBg ? { x: -10000, y: -10000, show: false, skipTaskbar: true } : {}),
      };
      activeWin = new el.BrowserWindow(winOpts);
      if (isE2eBg) activeWin.showInactive?.();
      attachNativeContextMenu(activeWin, el.Menu);
      attachPluginSubframeAuth(activeWin, (o) => runningRef?.plugins.getSubframeAuthToken(o) ?? null, el.webFrameMain);
      return activeWin;
    },
    createView: (wp) => { if (!el.WebContentsView) throw new Error('WebContentsView unavailable in Electron runtime'); return new el.WebContentsView(wp); },
    createTray: (ico) => (fs.existsSync(ico) ? new el.Tray(ico) : null),
    buildMenu: (t) => el.Menu.buildFromTemplate(t), setApplicationMenu: (m) => el.Menu.setApplicationMenu(m), showErrorBox: (t, c) => el.dialog.showErrorBox(t, c),
    openFileDialog: async (o) => { const r = await el.dialog.showOpenDialog({ properties: o?.multiple ? ['openFile', 'multiSelections'] : ['openFile'] }); return r.canceled ? [] : r.filePaths; },
    openDirDialog: async () => { const r = await el.dialog.showOpenDialog({ properties: ['openDirectory'] }); return r.canceled ? null : (r.filePaths[0] ?? null); },
    openExternalPath: async (p) => { if (/^https?:/i.test(p)) await el.shell.openExternal(p); else await el.shell.openPath(p); },
    readClipboardFilePaths: () => readClipboardFilePaths(el.clipboard, { platform }),
    setNativeTheme: (t) => { if (el.nativeTheme) el.nativeTheme.themeSource = t; },
    updateFetchFn: el.net?.fetch ? (u, i) => el.net!.fetch!(u, i) : undefined,
    onHostMetaUpdate: (m) => { activeMeta = m; },
  });
  runningRef = running;
  if (running) {
    el.protocol?.handle?.(PLUGIN_PROTOCOL, createPluginProtocolHandler(running.plugins));
    el.app.on('window-all-closed', () => { if (platform !== 'darwin' || env.BOTFLOW_QUIT_ON_CLOSE === '1' || !running.tray.shouldHideOnClose) el.app.quit(); });
    let isScreenLocked = false, isSystemSuspended = false, lastPowerHidden = false;
    const syncPowerVis = () => { const nextHidden = isScreenLocked || isSystemSuspended; if (nextHidden === lastPowerHidden) return; lastPowerHidden = nextHidden; if (activeWin && !activeWin.isDestroyed?.()) activeWin.webContents.send('bf:power-visibility', { hidden: nextHidden }); };
    el.powerMonitor?.on('lock-screen', () => { isScreenLocked = true; syncPowerVis(); }); el.powerMonitor?.on('unlock-screen', () => { isScreenLocked = false; syncPowerVis(); });
    el.powerMonitor?.on('suspend', () => { isSystemSuspended = true; syncPowerVis(); }); el.powerMonitor?.on('resume', () => { isSystemSuspended = false; syncPowerVis(); });
    for (const sig of ['SIGINT', 'SIGTERM'] as const) process.once(sig, () => { el.app.quit(); });
  }
  return running;
}
if (process.versions?.electron && process.env.BOTFLOW_DISABLE_AUTO_LAUNCH !== '1') {
  void import('electron' as string).then((m) => launchElectronRuntime(m as unknown as ElectronModuleLike));
}

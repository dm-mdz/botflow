import path from 'node:path';
import {
  DESKTOP_SHELL_DEFAULT, errMsg, getSurfaceBackgroundColor, revealWindow, type AppLike, type BrowserWindowLike,
  type BrowserWindowOptions, type CoreReadyWaiter, type MenuItemSpec, type PlatformAdapter, type PopupMenuLike, type ThemeMode, type TrayLike,
} from './index.js';
import { acquireSingleInstanceLock, parseShellArgs, type InstanceLockHandle } from './single-instance.js';
import { CoreSupervisor, type CoreRuntimeState, type SpawnCoreFn } from './core-supervisor.js';
import { preventDefaultEvent, TrayManager } from './tray-manager.js';
import { BrowserViewHost, buildBrowserContextMenuTemplate, type CreateViewFn } from './browser-view-host.js';
import { CoreBrowserBridge, type FetchLike, type WsLike } from './browser-cdp-bridge.js';
import { PluginHost } from './plugin-host.js';
import { discoverAndLoadPlugins, savePluginEnabledConfig } from './plugin-loader.js';
import { checkConfiguredLatestRelease, registerIpcHandlers, type ChromeAction, type IpcMainLike } from './ipc-bridge.js';
import type { PreloadHostMeta } from './preload.js';
import { resolvePlatformAdapter } from '../plat/index.js';
import { buildStorageDirInfo, readStorageDirPref, readThemePref, writeStorageDirPref, writeThemePref } from './storage-dir-pref.js';

export interface GlobalShortcutLike {
  register(accelerator: string, callback: () => void): boolean;
  unregister(accelerator: string): void;
  unregisterAll(): void;
}
export interface ElectronRuntimeDeps {
  readonly app: AppLike; readonly ipcMain: IpcMainLike; readonly globalShortcut?: GlobalShortcutLike;
  readonly createWindow: (opts: BrowserWindowOptions, mainHostMeta: PreloadHostMeta) => BrowserWindowLike;
  readonly createView: CreateViewFn; readonly createTray: (iconPath: string) => TrayLike | null;
  readonly buildMenu: (template: MenuItemSpec[]) => unknown; readonly setApplicationMenu?: (menu: unknown) => void;
  readonly showErrorBox: (title: string, content: string) => void;
  readonly openFileDialog: (opts?: { multiple?: boolean; filters?: string[] }) => Promise<string[]>;
  readonly openDirDialog: () => Promise<string | null>; readonly openExternalPath: (targetPath: string) => Promise<void>;
  readonly readClipboardFilePaths?: () => string[]; readonly setNativeTheme?: (theme: ThemeMode) => void;
  readonly resourcesDir: string; readonly preloadPath: string; readonly uiEntryUrl: string;
  readonly theme?: ThemeMode; readonly env?: NodeJS.ProcessEnv; readonly argv?: readonly string[];
  readonly adapter?: PlatformAdapter; readonly spawnCoreFn?: SpawnCoreFn; readonly skipManifestCheck?: boolean;
  readonly extraPluginDirs?: readonly string[]; readonly disableBrowserBridge?: boolean;
  readonly bridgeWsFactory?: (url: string) => WsLike; readonly bridgeFetchFn?: FetchLike; readonly updateFetchFn?: typeof fetch;
  readonly waitForCoreReady?: CoreReadyWaiter;
  readonly onHostMetaUpdate?: (meta: PreloadHostMeta) => void;
}
export interface RunningShell {
  readonly adapter: PlatformAdapter; readonly window: BrowserWindowLike; readonly supervisor: CoreSupervisor;
  readonly tray: TrayManager; readonly browserViews: BrowserViewHost; readonly browserBridge: CoreBrowserBridge;
  readonly plugins: PluginHost; readonly lock: InstanceLockHandle; readonly mainHostMeta: PreloadHostMeta;
  shutdown(): Promise<void>;
}
const TRAY_CORE_STATUS_LABELS: Record<CoreRuntimeState, string> = { starting: '本机服务 · 启动中', running: '本机服务 · 运行中', restarting: '本机服务 · 重启中', tripped: '本机服务 · 异常熔断', stopped: '本机服务 · 已停止' };
export function bootstrapShell(deps: ElectronRuntimeDeps): RunningShell | null {
  const rawArgv = deps.argv ?? process.argv.slice(1);
  const adapter = deps.adapter ?? resolvePlatformAdapter(), args = parseShellArgs(rawArgv);
  let mainWindow: BrowserWindowLike | null = null, currentMeta: PreloadHostMeta | null = null, browserBridge: CoreBrowserBridge | null = null;
  let trayRef: TrayManager | null = null, latestCoreState: CoreRuntimeState = 'starting';
  const revealMain = (): void => (mainWindow && adapter.onTrayClick ? adapter.onTrayClick(mainWindow) : revealWindow(mainWindow));
  const lock = acquireSingleInstanceLock(deps.app, args, revealMain);
  if (!lock.acquired) { deps.app.quit(); return null; }
  const precheck = adapter.prelaunchCheck(deps.resourcesDir, deps.env);
  const skipOzone = rawArgv.some((a) => /^--ozone-platform(?:-hint)?(?:=|$)/.test(a));
  for (const sw of precheck.extraSwitches ?? []) if (!skipOzone || !sw.name.startsWith('ozone-platform')) deps.app.commandLine?.appendSwitch(sw.name, sw.value);
  if (!precheck.ok) { deps.showErrorBox('BotFlow 运行环境检查失败', precheck.errors.join('\n')); lock.release(); deps.app.quit(); return null; }

  const userDataDir = deps.app.getPath('userData'), defaultDir = path.join(userDataDir, 'data'), isolatedDataDir = Boolean(args.dataDir);
  const activeDir = path.resolve(args.dataDir ?? (isolatedDataDir ? null : readStorageDirPref(userDataDir)) ?? defaultDir);
  const storageInfo = (isolated: boolean) => buildStorageDirInfo({ activeDataDir: activeDir, userDataDir, defaultDataDir: defaultDir, isolated });
  const sendMain = (ch: string, payload?: unknown) => {
    if (mainWindow && !mainWindow.isDestroyed?.()) mainWindow.webContents.send(ch, ...(payload !== undefined ? [payload] : []));
  };
  const supervisor = new CoreSupervisor({
    coreBinaryPath: adapter.resolveCoreBinaryPath(deps.resourcesDir, deps.env),
    resourcesDir: deps.resourcesDir, dataDir: activeDir, port: args.port, httpPort: args.httpPort,
    ipcPath: args.ipcPath, deviceId: args.deviceId, skipManifestCheck: deps.skipManifestCheck,
    logPath: path.join(activeDir, 'logs', 'botflow-core.log'), onErrorDialog: deps.showErrorBox, spawnFn: deps.spawnCoreFn,
    onStateChange: (state) => {
      latestCoreState = state;
      if (trayRef && mainWindow && !mainWindow.isDestroyed?.()) trayRef.setRoleStatus(TRAY_CORE_STATUS_LABELS[state], mainWindow);
      if (!currentMeta) return;
      const nextToken = supervisor.authToken;
      currentMeta = Object.freeze({ ...currentMeta, authToken: nextToken });
      deps.onHostMetaUpdate?.(currentMeta);
      if (state === 'running' && nextToken) browserBridge?.updateAuthToken(nextToken);
      sendMain('bf:core-state', { state, apiBaseUrl: currentMeta.apiBaseUrl, wsUrl: currentMeta.wsUrl, authToken: state === 'running' ? nextToken : '' });
    },
  });
  if (!supervisor.start().ok) { lock.release(); deps.app.quit(); return null; }

  const apiPort = args.httpPort || args.port;
  let currentTheme: ThemeMode = deps.theme ?? readThemePref(userDataDir) ?? 'light';
  deps.setNativeTheme?.(currentTheme);
  const winOpts = adapter.buildWindowOptions(currentTheme, deps.preloadPath);
  currentMeta = Object.freeze({
    windowChromeStyle: adapter.chromeStyle, apiBaseUrl: `http://127.0.0.1:${apiPort}`,
    wsUrl: `ws://127.0.0.1:${apiPort}/ws`, authToken: supervisor.authToken, isMainWindow: true,
  });
  mainWindow = deps.createWindow(winOpts, currentMeta);
  const browserViews = new BrowserViewHost(mainWindow, deps.createView, undefined, {
    onEvent: (ev) => sendMain('bf:browserViewEvent', ev),
    onContextMenu: (view, params) => {
      if (!mainWindow || mainWindow.isDestroyed?.()) return;
      const tpl = buildBrowserContextMenuTemplate(view.webContents, params);
      if (tpl.length) (deps.buildMenu(tpl) as PopupMenuLike | null | undefined)?.popup?.({ window: mainWindow });
    },
  });
  browserBridge = new CoreBrowserBridge({
    apiBaseUrl: currentMeta.apiBaseUrl, wsUrl: currentMeta.wsUrl, authToken: currentMeta.authToken,
    browserViews, wsFactory: deps.bridgeWsFactory, fetchFn: deps.bridgeFetchFn,
  });
  const activeBridge = browserBridge;
  const plugins = new PluginHost({ reservedPorts: [args.port, apiPort] });
  discoverAndLoadPlugins(plugins, { resourcesDir: deps.resourcesDir, dataDir: activeDir, extraDirs: deps.extraPluginDirs });
  adapter.attachWindowEvents(mainWindow, () => mainWindow?.webContents.send('bf:display-metrics-changed'));
  if (deps.setApplicationMenu) deps.setApplicationMenu(adapter.buildApplicationMenu ? deps.buildMenu(adapter.buildApplicationMenu(DESKTOP_SHELL_DEFAULT.appName)) : null);
  let shuttingDown: Promise<void> | null = null, quittingDone = false;
  let registeredVoiceGlobalAccel: string | null = null;
  const clearVoiceGlobalShortcut = (): void => {
    if (!registeredVoiceGlobalAccel) return;
    try { deps.globalShortcut?.unregister(registeredVoiceGlobalAccel); } catch { /* ignore */ }
    registeredVoiceGlobalAccel = null;
  };
  const forceQuitOnClose = deps.env?.BOTFLOW_QUIT_ON_CLOSE === '1';
  const shutdown = (): Promise<void> => (shuttingDown ??= (async () => {
    clearVoiceGlobalShortcut();
    try { deps.globalShortcut?.unregisterAll(); } catch { /* ignore */ }
    activeBridge.stop(); tray.markQuitting(); await supervisor.stop(() => plugins.shutdownAll()); tray.destroy(); lock.release();
  })());
  const quitAfterShutdown = (): void => { void shutdown().finally(() => { quittingDone = true; deps.app.quit(); }); };
  const tray = new TrayManager({
    supportsTray: adapter.supportsTray(deps.env), initialMinimizeToTray: !forceQuitOnClose,
    createTray: () => deps.createTray(path.join(deps.resourcesDir, adapter.trayIconRelPath)),
    buildMenu: deps.buildMenu, onQuit: quitAfterShutdown, onTrayClick: adapter.onTrayClick,
  });
  tray.attach(mainWindow);
  trayRef = tray; tray.setRoleStatus(TRAY_CORE_STATUS_LABELS[latestCoreState], mainWindow);
  deps.app.on('activate', revealMain);

  registerIpcHandlers(deps.ipcMain, {
    openFileDialog: deps.openFileDialog, openDirDialog: deps.openDirDialog,
    openPathSafe: async (p) => { await deps.openExternalPath(p); return { ok: true }; },
    getStorageDirInfo: async () => storageInfo(isolatedDataDir),
    setStorageDirPref: async (nextDir) => {
      if (isolatedDataDir) return { ok: false, needsRestart: false, error: '当前为隔离启动模式（--data-dir），不可修改默认存储目录配置' };
      try { writeStorageDirPref(userDataDir, nextDir, defaultDir); return { ok: true, needsRestart: Boolean(storageInfo(false).pendingRestart) }; }
      catch (err) { return { ok: false, needsRestart: false, error: errMsg(err) }; }
    },
    setZoomFactor: async (f) => { mainWindow?.webContents.setZoomFactor(f); }, setMinimizeToTray: async (v) => { tray.setMinimizeToTray(forceQuitOnClose ? false : v); },
    browserViewCaptureAndHide: (id) => browserViews.captureAndHide(id), browserViewShowAndSyncBounds: async (id, r) => browserViews.showAndSyncBounds(id, r),
    browserViewNavigate: (id, u) => browserViews.navigate(id, u), browserViewAction: (id, a, u) => browserViews.performNavAction(id, a, u),
    browserViewCdp: (id, m, p) => browserViews.sendCdpCommand(id, m, p), browserViewAutofill: (id, req) => browserViews.autofill(id, req),
    browserViewDestroy: (id) => browserViews.destroyProjectView(id), browserViewSetAcl: async (id, rules) => browserViews.setProjectAcl(id, rules),
    pluginList: async () => plugins.listPlugins(), pluginLaunch: (id) => plugins.ensureLoopback(id), pluginStop: () => plugins.shutdownAll(),
    pluginEnable: async (id, en) => { const res = plugins.setEnabled(id, en); if (res.ok) { try { savePluginEnabledConfig(activeDir, plugins.getEnabledMap()); } catch { /* ignore */ } } return res; },
    getWindowChromeStyle: () => adapter.chromeStyle, readClipboardFilePaths: async () => (deps.readClipboardFilePaths ? deps.readClipboardFilePaths() : []),
    coreRestart: async () => { try { await supervisor.manualRestart(); return { ok: true }; } catch (err) { return { ok: false, error: errMsg(err) }; } },
    isMainSender: (sender) => Boolean(mainWindow && sender === mainWindow.webContents),
    setWindowTheme: async (t) => {
      currentTheme = t === 'light' ? 'light' : 'dark';
      writeThemePref(userDataDir, currentTheme);
      deps.setNativeTheme?.(currentTheme);
      mainWindow?.setBackgroundColor?.(adapter.buildWindowOptions(currentTheme, deps.preloadPath).backgroundColor ?? getSurfaceBackgroundColor(currentTheme));
    },
    checkAppUpdate: (r) => checkConfiguredLatestRelease(r, deps.env ?? process.env, deps.updateFetchFn),
    setVoiceGlobalShortcut: async (accel) => {
      clearVoiceGlobalShortcut();
      if (!accel) return { ok: true };
      if (!deps.globalShortcut) return { ok: false, code: 'UNSUPPORTED' };
      try {
        const ok = deps.globalShortcut.register(accel, () => { revealMain(); sendMain('bf:voiceHotkeyTriggered'); });
        if (!ok) return { ok: false, code: 'GLOBAL_SHORTCUT_CONFLICT' };
        registeredVoiceGlobalAccel = accel;
        return { ok: true };
      } catch (err) {
        return { ok: false, code: 'GLOBAL_SHORTCUT_CONFLICT', error: errMsg(err) };
      }
    },
    windowChromeAction: async (act: ChromeAction) => {
      if (act === 'quit') { tray.markQuitting(); quitAfterShutdown(); return; }
      if (!mainWindow) return;
      if (act === 'minimize') mainWindow.minimize(); else if (act === 'maximize') (mainWindow.isMaximized() ? mainWindow.unmaximize() : mainWindow.maximize()); else if (act === 'unmaximize') mainWindow.unmaximize(); else if (act === 'close') mainWindow.close();
    },
  });
  deps.app.on('will-quit', () => { clearVoiceGlobalShortcut(); try { deps.globalShortcut?.unregisterAll(); } catch { /* ignore */ } });
  deps.app.on('before-quit', (ev: unknown) => { if (quittingDone) return; preventDefaultEvent(ev); quitAfterShutdown(); });
  const startUiAndBridge = (): void => {
    if (shuttingDown || mainWindow?.isDestroyed?.()) return;
    if (!deps.disableBrowserBridge) activeBridge.start();
    void mainWindow?.loadURL?.(deps.uiEntryUrl);
  };
  if (deps.waitForCoreReady) {
    const meta = currentMeta, wait = deps.waitForCoreReady;
    void (async () => { try { await wait(meta.apiBaseUrl, meta.authToken, () => Boolean(shuttingDown || mainWindow?.isDestroyed?.() || supervisor.isCircuitTripped)); } catch { /* fallback to UI load */ } startUiAndBridge(); })();
  } else startUiAndBridge();
  return { adapter, window: mainWindow, supervisor, tray, browserViews, browserBridge: activeBridge, plugins, lock, get mainHostMeta() { return currentMeta!; }, shutdown };
}

import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { CoreChildLike } from '../common/core-supervisor.js';
import {
  attachMainAudioPermissions,
  launchElectronRuntime,
  type ElectronModuleLike,
  type PermissionDetailsLike,
} from '../common/electron-entry.js';
import type { BrowserWindowLike, WebContentsLike } from '../common/index.js';

const tmpDirs: string[] = [];
const mkTmp = (prefix: string) => {
  const d = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(d);
  return d;
};
afterEach(() => {
  while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true });
});

function makeWebContents(url: string): WebContentsLike {
  return {
    send: vi.fn(),
    setZoomFactor: vi.fn(),
    getZoomFactor: () => 1,
    getURL: () => url,
    loadURL: vi.fn(),
    capturePage: vi.fn(),
    executeJavaScript: vi.fn(),
  };
}

function makeWindow(url = 'file:///Applications/BotFlow.app/Contents/Resources/app/ui/index.html', destroyed = false): BrowserWindowLike {
  const em = new EventEmitter();
  return {
    webContents: makeWebContents(url),
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(),
    minimize: vi.fn(), maximize: vi.fn(), unmaximize: vi.fn(),
    isMaximized: () => false, isMinimized: () => false, isDestroyed: () => destroyed,
    close: vi.fn(), destroy: vi.fn(),
    on: (e, fn) => { em.on(e, fn); },
  };
}

function makeSessionHarness() {
  let reqHandler: ((wc: unknown, p: string, cb: (ok: boolean) => void, d?: PermissionDetailsLike) => void) | null = null;
  let chkHandler: ((wc: unknown, p: string, origin: string, d?: PermissionDetailsLike) => boolean) | null = null;
  const setPermissionRequestHandler = vi.fn((fn: NonNullable<typeof reqHandler>) => { reqHandler = fn; });
  const setPermissionCheckHandler = vi.fn((fn: NonNullable<typeof chkHandler>) => { chkHandler = fn; });
  const request = (wc: unknown, p: string, d?: PermissionDetailsLike): Promise<boolean> =>
    new Promise((resolve) => {
      if (!reqHandler) throw new Error('request handler not registered');
      reqHandler(wc, p, (ok) => resolve(ok), d);
    });
  const check = (wc: unknown, p: string, origin: string, d?: PermissionDetailsLike): boolean => {
    if (!chkHandler) throw new Error('check handler not registered');
    return chkHandler(wc, p, origin, d);
  };
  return {
    session: { defaultSession: { setPermissionRequestHandler, setPermissionCheckHandler } },
    setPermissionRequestHandler,
    setPermissionCheckHandler,
    request,
    check,
  };
}

function makeChild(pid: number): CoreChildLike {
  const em = new EventEmitter();
  return {
    pid,
    stdin: { write: vi.fn(), end: vi.fn() },
    kill: () => { queueMicrotask(() => em.emit('exit', 0, 'SIGTERM')); return true; },
    on: (ev, cb) => em.on(ev, cb),
    once: (ev, cb) => em.once(ev, cb),
  };
}

describe('BF-506 Shell: Electron main-window microphone permission chain', () => {
  it('grants/denies main file:// audio media requests according to macOS askForMediaAccess("microphone")', async () => {
    const win = makeWindow();
    const h = makeSessionHarness();
    const askForMediaAccess = vi.fn<((t: 'microphone' | 'camera') => Promise<boolean>)>()
      .mockResolvedValueOnce(true)
      .mockResolvedValueOnce(false)
      .mockResolvedValueOnce(true)
      .mockRejectedValueOnce(new Error('tcc error'));
    const getMediaAccessStatus = vi.fn<((t: 'microphone' | 'camera' | 'screen') => string)>()
      .mockReturnValueOnce('not-determined')
      .mockReturnValueOnce('granted')
      .mockReturnValueOnce('denied')
      .mockReturnValueOnce('restricted');

    attachMainAudioPermissions(
      { session: h.session, systemPreferences: { askForMediaAccess, getMediaAccessStatus } },
      () => win,
      'darwin',
    );

    // 1. Audio-only request -> asks macOS microphone permission and grants
    await expect(h.request(win.webContents, 'media', { mediaTypes: ['audio'], requestingUrl: 'file:///app/ui/index.html', isMainFrame: true })).resolves.toBe(true);
    expect(askForMediaAccess).toHaveBeenNthCalledWith(1, 'microphone');

    // 2. User denies in macOS prompt -> callback(false)
    await expect(h.request(win.webContents, 'media', { mediaTypes: ['audio'] })).resolves.toBe(false);
    expect(askForMediaAccess).toHaveBeenNthCalledWith(2, 'microphone');

    // 3. Unspecified mediaTypes (no video) -> asks microphone permission and grants
    await expect(h.request(win.webContents, 'media', {})).resolves.toBe(true);
    expect(askForMediaAccess).toHaveBeenNthCalledWith(3, 'microphone');

    // 4. askForMediaAccess rejection -> fails closed with callback(false)
    await expect(h.request(win.webContents, 'media', { mediaTypes: ['audio'] })).resolves.toBe(false);

    // 5. Permission check handler respects macOS TCC status & opaque file:// origin ("null")
    expect(h.check(win.webContents, 'media', 'null', { mediaType: 'audio', isMainFrame: true })).toBe(true);
    expect(h.check(win.webContents, 'media', 'file://', { mediaType: 'unknown' })).toBe(true);
    expect(h.check(win.webContents, 'media', 'file://', { mediaType: 'audio' })).toBe(false);
    expect(h.check(win.webContents, 'media', 'file://', { mediaType: 'audio' })).toBe(false);
  });

  it('allows main file:// audio requests on non-darwin platforms without calling askForMediaAccess', async () => {
    const win = makeWindow('file:///C:/Program%20Files/BotFlow/resources/app/ui/index.html');
    const h = makeSessionHarness();
    const askForMediaAccess = vi.fn(async () => false);
    attachMainAudioPermissions(
      { session: h.session, systemPreferences: { askForMediaAccess } },
      () => win,
      'win32',
    );

    await expect(h.request(win.webContents, 'media', { mediaTypes: ['audio'] })).resolves.toBe(true);
    expect(h.check(win.webContents, 'media', 'file://', { mediaType: 'audio' })).toBe(true);
    expect(askForMediaAccess).not.toHaveBeenCalled();
  });

  it('strictly rejects embedded WebContentsView, subframes, external origins, video/camera, and non-media permissions', async () => {
    const mainWin = makeWindow();
    const browserViewWc = makeWebContents('https://meet.example.com/');
    const anotherFileWc = makeWebContents('file:///other/page.html');
    const h = makeSessionHarness();
    const askForMediaAccess = vi.fn(async () => true);

    attachMainAudioPermissions(
      { session: h.session, systemPreferences: { askForMediaAccess } },
      () => mainWin,
      'darwin',
    );

    // Embedded browser WebContentsView or foreign webContents -> strictly denied
    await expect(h.request(browserViewWc, 'media', { mediaTypes: ['audio'], requestingUrl: 'https://meet.example.com/' })).resolves.toBe(false);
    await expect(h.request(anotherFileWc, 'media', { mediaTypes: ['audio'], requestingUrl: 'file:///other/page.html' })).resolves.toBe(false);
    await expect(h.request(null, 'media', { mediaTypes: ['audio'] })).resolves.toBe(false);
    expect(h.check(browserViewWc, 'media', 'https://meet.example.com', { mediaType: 'audio' })).toBe(false);
    expect(h.check(anotherFileWc, 'media', 'file://', { mediaType: 'audio' })).toBe(false);
    expect(h.check(null, 'media', 'file://', { mediaType: 'audio' })).toBe(false);

    // Subframe or non-file:// URL inside main window -> strictly denied
    await expect(h.request(mainWin.webContents, 'media', { mediaTypes: ['audio'], isMainFrame: false, requestingUrl: 'file:///app/ui/index.html' })).resolves.toBe(false);
    await expect(h.request(mainWin.webContents, 'media', { mediaTypes: ['audio'], isMainFrame: true, requestingUrl: 'http://127.0.0.1:49860/' })).resolves.toBe(false);
    expect(h.check(mainWin.webContents, 'media', 'https://evil.example.com', { mediaType: 'audio', isMainFrame: true })).toBe(false);
    expect(h.check(mainWin.webContents, 'media', 'file://', { mediaType: 'audio', isMainFrame: false })).toBe(false);

    // Video / camera requests from main window -> strictly denied
    await expect(h.request(mainWin.webContents, 'media', { mediaTypes: ['video'] })).resolves.toBe(false);
    await expect(h.request(mainWin.webContents, 'media', { mediaTypes: ['audio', 'video'] })).resolves.toBe(false);
    expect(h.check(mainWin.webContents, 'media', 'file://', { mediaType: 'video' })).toBe(false);

    // Non-media permissions from main window -> strictly denied
    for (const perm of ['geolocation', 'notifications', 'openExternal', 'midi', 'display-capture']) {
      await expect(h.request(mainWin.webContents, perm, { requestingUrl: 'file:///app/ui/index.html' })).resolves.toBe(false);
      expect(h.check(mainWin.webContents, perm, 'file://', { requestingUrl: 'file:///app/ui/index.html' })).toBe(false);
    }

    // Destroyed main window -> strictly denied
    const destroyedWin = makeWindow('file:///app/ui/index.html', true);
    const h2 = makeSessionHarness();
    attachMainAudioPermissions({ session: h2.session, systemPreferences: { askForMediaAccess } }, () => destroyedWin, 'darwin');
    await expect(h2.request(destroyedWin.webContents, 'media', { mediaTypes: ['audio'] })).resolves.toBe(false);
    expect(h2.check(destroyedWin.webContents, 'media', 'file://', { mediaType: 'audio' })).toBe(false);

    // Zero privilege escalation: askForMediaAccess was never called for any denied case
    expect(askForMediaAccess).not.toHaveBeenCalled();
  });

  it('allows clipboard-sanitized-write and clipboard-read only for live main file:// frame and rejects them everywhere else', async () => {
    const mainWin = makeWindow();
    const browserViewWc = makeWebContents('https://docs.example.com/');
    const h = makeSessionHarness();
    const askForMediaAccess = vi.fn(async () => true);

    attachMainAudioPermissions(
      { session: h.session, systemPreferences: { askForMediaAccess, getMediaAccessStatus: () => 'denied' } },
      () => mainWin,
      'darwin',
    );

    // Main window file:// frame -> clipboard read/write granted without triggering microphone prompt or TCC check
    for (const perm of ['clipboard-sanitized-write', 'clipboard-read'] as const) {
      await expect(h.request(mainWin.webContents, perm, { requestingUrl: 'file:///app/ui/index.html', isMainFrame: true })).resolves.toBe(true);
      expect(h.check(mainWin.webContents, perm, 'null', { isMainFrame: true })).toBe(true);
      // Embedded WebContentsView, subframes, and non-file:// URLs -> strictly denied
      await expect(h.request(browserViewWc, perm, { requestingUrl: 'https://docs.example.com/' })).resolves.toBe(false);
      expect(h.check(browserViewWc, perm, 'https://docs.example.com', {})).toBe(false);
      await expect(h.request(mainWin.webContents, perm, { isMainFrame: false, requestingUrl: 'file:///app/ui/index.html' })).resolves.toBe(false);
      expect(h.check(mainWin.webContents, perm, 'file://', { isMainFrame: false })).toBe(false);
      await expect(h.request(mainWin.webContents, perm, { requestingUrl: 'http://127.0.0.1:49860/' })).resolves.toBe(false);
      expect(h.check(mainWin.webContents, perm, 'https://evil.example.com', {})).toBe(false);
    }

    // Destroyed main window -> clipboard also denied
    const destroyedWin = makeWindow('file:///app/ui/index.html', true);
    const h2 = makeSessionHarness();
    attachMainAudioPermissions({ session: h2.session, systemPreferences: { askForMediaAccess } }, () => destroyedWin, 'darwin');
    await expect(h2.request(destroyedWin.webContents, 'clipboard-read', { isMainFrame: true })).resolves.toBe(false);
    expect(h2.check(destroyedWin.webContents, 'clipboard-sanitized-write', 'file://', { isMainFrame: true })).toBe(false);

    expect(askForMediaAccess).not.toHaveBeenCalled();
  });

  it('registers permission handlers before creating the main window in launchElectronRuntime', async () => {
    const resDir = mkTmp('bf506-res-');
    const dataDir = mkTmp('bf506-data-');
    const entryDir = path.join(resDir, 'app', 'shell', 'common');
    fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true });
    fs.mkdirSync(entryDir, { recursive: true });
    fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ui</h1>');
    fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');

    const order: string[] = [];
    const h = makeSessionHarness();
    const origReq = h.session.defaultSession.setPermissionRequestHandler;
    const origChk = h.session.defaultSession.setPermissionCheckHandler;
    h.session.defaultSession.setPermissionRequestHandler = vi.fn((fn) => { order.push('req'); origReq(fn); });
    h.session.defaultSession.setPermissionCheckHandler = vi.fn((fn) => { order.push('chk'); origChk(fn); });

    const rtWin = makeWindow(`file://${path.join(resDir, 'ui', 'index.html')}`);
    const askForMediaAccess = vi.fn(async () => true);
    class FakeWin {
      constructor() {
        order.push('win');
        return rtWin as unknown as FakeWin;
      }
    }
    const fakeEl: ElectronModuleLike = {
      app: {
        isPackaged: false, whenReady: async () => {}, requestSingleInstanceLock: () => true,
        on: vi.fn(), quit: vi.fn(), getPath: () => mkTmp('bf506-ud-'), setPath: vi.fn(),
      },
      BrowserWindow: FakeWin as unknown as ElectronModuleLike['BrowserWindow'],
      ipcMain: { handle: vi.fn(), on: vi.fn() },
      Menu: { buildFromTemplate: (t) => t, setApplicationMenu: vi.fn() },
      Tray: vi.fn() as unknown as ElectronModuleLike['Tray'],
      dialog: { showErrorBox: vi.fn(), showOpenDialog: async () => ({ canceled: true, filePaths: [] }) },
      shell: { openExternal: async () => {}, openPath: async () => '' },
      session: h.session,
      systemPreferences: { askForMediaAccess, getMediaAccessStatus: () => 'granted' },
    };

    const running = await launchElectronRuntime(fakeEl, {
      resourcesDir: resDir, entryDir, argv: ['--port', '42295'],
      env: { BOTFLOW_DATA_DIR: dataDir }, skipManifestCheck: true,
      spawnCoreFn: () => makeChild(7506),
      platform: 'darwin',
    });
    expect(running).not.toBeNull();
    // Both permission handlers registered BEFORE BrowserWindow creation
    expect(order.indexOf('chk')).toBeGreaterThanOrEqual(0);
    expect(order.indexOf('req')).toBeGreaterThanOrEqual(0);
    expect(order.indexOf('chk')).toBeLessThan(order.indexOf('win'));
    expect(order.indexOf('req')).toBeLessThan(order.indexOf('win'));

    // Main window file:// audio is granted; embedded browser WebContentsView is denied
    await expect(h.request(rtWin.webContents, 'media', { mediaTypes: ['audio'] })).resolves.toBe(true);
    expect(h.check(rtWin.webContents, 'media', 'file://', { mediaType: 'audio' })).toBe(true);
    const foreignWc = makeWebContents('https://external.example.com/');
    await expect(h.request(foreignWc, 'media', { mediaTypes: ['audio'] })).resolves.toBe(false);
    expect(h.check(foreignWc, 'media', 'https://external.example.com', { mediaType: 'audio' })).toBe(false);
    // D-P1-05: opts.platform ('darwin') is forwarded to attachMainAudioPermissions even on Windows/Linux hosts
    expect(askForMediaAccess).toHaveBeenCalledTimes(1);
    expect(askForMediaAccess).toHaveBeenCalledWith('microphone');

    await running!.shutdown();
  });
});

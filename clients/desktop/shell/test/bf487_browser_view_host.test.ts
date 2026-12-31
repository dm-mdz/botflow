import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { BrowserViewHost, buildBrowserContextMenuTemplate } from '../common/browser-view-host.js';
import { executeBrowserBridgeRequest, parseBrowserBridgeRequest, TOPIC_TOOL_STATE } from '../common/browser-cdp-bridge.js';
import type { BrowserViewEventPayload, BrowserWindowLike, MenuItemSpec, WebContentsViewLike } from '../common/index.js';
import { IPC_CHANNELS, normalizeBrowserUrl } from '../common/ipc-bridge.js';
import { bootstrapShell } from '../common/main.js';
import { exposeBfHost } from '../common/preload.js';
import { macPlatformAdapter } from '../plat/mac/window_mac.js';
import type { CoreChildLike } from '../common/core-supervisor.js';

const tmpDirs: string[] = [];
const mkTmp = (p: string) => { const d = fs.mkdtempSync(path.join(os.tmpdir(), p)); tmpDirs.push(d); return d; };
afterEach(() => { while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true }); });

function makeInteractiveView(initialUrl = 'about:blank') {
  const wcEv = new EventEmitter();
  let curUrl = initialUrl;
  let canBack = false;
  let canFwd = false;
  let windowOpenHandler: ((details: { url: string }) => { action: 'allow' | 'deny' }) | null = null;
  const dbgSend = vi.fn(async () => ({ ok: true }));
  const loadURL = vi.fn(async (u: string) => { curUrl = u; });
  const goBack = vi.fn();
  const goForward = vi.fn();
  const reload = vi.fn();
  const stop = vi.fn();
  const setBounds = vi.fn();
  const setVisible = vi.fn();

  const view: WebContentsViewLike = {
    setBounds,
    setVisible,
    webContents: {
      send: vi.fn(),
      setZoomFactor: vi.fn(),
      getZoomFactor: () => 1,
      getURL: () => curUrl,
      loadURL,
      capturePage: vi.fn(async () => ({ toDataURL: () => 'data:image/png;base64,AA==' })),
      executeJavaScript: vi.fn(async () => 0),
      on: (ev, fn) => { wcEv.on(ev, fn); },
      setWindowOpenHandler: (fn) => { windowOpenHandler = fn; },
      canGoBack: () => canBack,
      canGoForward: () => canFwd,
      goBack,
      goForward,
      reload,
      stop,
      debugger: { isAttached: () => true, attach: vi.fn(), detach: vi.fn(), sendCommand: dbgSend },
    },
  };
  return {
    view, wcEv, dbgSend, loadURL, goBack, goForward, reload, stop, setBounds, setVisible,
    setState(s: { url?: string; back?: boolean; fwd?: boolean }) {
      if (s.url !== undefined) curUrl = s.url;
      if (s.back !== undefined) canBack = s.back;
      if (s.fwd !== undefined) canFwd = s.fwd;
    },
    invokeWindowOpen: (url: string) => windowOpenHandler?.({ url }),
  };
}

function makeHostWindow(destroyed = false) {
  let isDestroyed = destroyed;
  const sent: Array<[string, unknown[]]> = [];
  const win: BrowserWindowLike = {
    webContents: {
      send: (ch, ...a) => { sent.push([ch, a]); },
      setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => 'file:///ui/index.html',
      loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(),
    },
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(),
    maximize: vi.fn(), unmaximize: vi.fn(), isMaximized: () => false, isMinimized: () => false,
    isDestroyed: () => isDestroyed, close: vi.fn(), destroy: vi.fn(), on: vi.fn(),
  };
  return { win, sent, setDestroyed: (v: boolean) => { isDestroyed = v; } };
}

describe('BF-487: Electron BrowserViewHost 4-root-cause fixes & host_bridge IPC', () => {
  it('normalizes URLs, rejects bare https://localhost dead link, catches loadURL errors, and ignores ERR_ABORTED', async () => {
    expect(normalizeBrowserUrl('')).toMatchObject({ ok: false, code: 'EMPTY_URL' });
    expect(normalizeBrowserUrl('https://localhost')).toMatchObject({ ok: false, code: 'BARE_HTTPS_LOCALHOST' });
    expect(normalizeBrowserUrl('https://localhost/')).toMatchObject({ ok: false, code: 'BARE_HTTPS_LOCALHOST' });
    expect(normalizeBrowserUrl('about:blank')).toEqual({ ok: true, url: 'about:blank' });
    expect(normalizeBrowserUrl('localhost:3000')).toEqual({ ok: true, url: 'http://localhost:3000' });
    expect(normalizeBrowserUrl('example.com/docs')).toEqual({ ok: true, url: 'https://example.com/docs' });
    expect(normalizeBrowserUrl('javascript:alert(1)')).toMatchObject({ ok: false, code: 'BLOCKED_SCHEME' });
    expect(normalizeBrowserUrl('file:///etc/passwd')).toMatchObject({ ok: false, code: 'BLOCKED_SCHEME' });

    const { win } = makeHostWindow();
    const iv = makeInteractiveView();
    const host = new BrowserViewHost(win, () => iv.view);
    host.setActiveAccount('acct_test');

    expect(await host.navigate(1, 'https://localhost')).toMatchObject({ ok: false, code: 'BARE_HTTPS_LOCALHOST' });
    expect(await host.navigate(1, 'about:blank')).toEqual({ ok: true, url: 'about:blank' });
    expect(iv.loadURL).toHaveBeenCalledWith('about:blank');

    // loadURL failure returns structured error without throwing
    iv.loadURL.mockRejectedValueOnce(Object.assign(new Error('ERR_CONNECTION_REFUSED'), { code: 'ERR_CONNECTION_REFUSED' }));
    const failRes = await host.navigate(1, 'http://127.0.0.1:1');
    expect(failRes).toMatchObject({ ok: false, code: 'ERR_CONNECTION_REFUSED' });

    // ERR_ABORTED (-3) is treated as benign redirect/cancel
    iv.loadURL.mockRejectedValueOnce(Object.assign(new Error('Navigation aborted'), { code: 'ERR_ABORTED', errno: -3 }));
    expect(await host.navigate(1, 'https://example.com/a')).toEqual({ ok: true, url: 'https://example.com/a' });
  });

  it('guards 0-size bounds and destroyed hostWindow without creating ghost views or throwing', async () => {
    const { win, setDestroyed } = makeHostWindow();
    const createView = vi.fn(() => makeInteractiveView().view);
    const host = new BrowserViewHost(win, createView);
    host.setActiveAccount('acct_test');

    // 0-size bounds before view creation must not mount a view
    host.showAndSyncBounds(1, { x: 0, y: 0, width: 0, height: 0 });
    expect(createView).not.toHaveBeenCalled();

    // Valid bounds mounts and shows view; subsequent 0-size bounds hides it
    host.showAndSyncBounds(1, { x: 10, y: 20, width: 640, height: 480 });
    expect(createView).toHaveBeenCalledTimes(1);
    const createdView = createView.mock.results[0]!.value as WebContentsViewLike;
    expect(createdView.setVisible).toHaveBeenLastCalledWith(true);

    host.showAndSyncBounds(1, { x: 10, y: 20, width: 0, height: 480 });
    expect(createdView.setVisible).toHaveBeenLastCalledWith(false);

    // Destroyed hostWindow safely guards navigate / action / bounds
    setDestroyed(true);
    expect(await host.navigate(1, 'https://example.com')).toMatchObject({ ok: false, code: 'HOST_DESTROYED' });
    expect(await host.performNavAction(1, 'reload')).toMatchObject({ ok: false, code: 'HOST_DESTROYED' });
    expect(() => host.showAndSyncBounds(2, { x: 0, y: 0, width: 400, height: 300 })).not.toThrow();
    expect(createView).toHaveBeenCalledTimes(1);
  });

  it('forwards WebContentsView lifecycle events, opens _blank in-place with deny, and builds context menu', async () => {
    const { win } = makeHostWindow();
    const iv = makeInteractiveView('https://example.com/start');
    const events: BrowserViewEventPayload[] = [];
    const ctxMenus: MenuItemSpec[][] = [];
    const host = new BrowserViewHost(win, () => iv.view, 80, {
      onEvent: (ev) => events.push(ev),
      onContextMenu: (v, params) => ctxMenus.push(buildBrowserContextMenuTemplate(v.webContents, params)),
    });
    host.setActiveAccount('acct_test');

    host.getOrCreateView(5);
    iv.setState({ url: 'https://example.com/page2', back: true, fwd: false });
    iv.wcEv.emit('did-navigate');
    iv.wcEv.emit('did-start-loading');
    iv.wcEv.emit('page-title-updated', {}, 'Example Page 2');
    iv.wcEv.emit('did-stop-loading');
    // Subframe error & ERR_ABORTED (-3) must be ignored
    iv.wcEv.emit('did-fail-load', {}, -105, 'ERR_NAME_NOT_RESOLVED', 'https://sub.invalid', false);
    iv.wcEv.emit('did-fail-load', {}, -3, 'ERR_ABORTED', 'https://example.com/x', true);
    // Main-frame real error must be forwarded
    iv.wcEv.emit('did-fail-load', {}, -102, 'ERR_CONNECTION_REFUSED', 'http://127.0.0.1:9', true);

    expect(events).toEqual([
      { projId: 5, kind: 'navigate', url: 'https://example.com/page2', canGoBack: true, canGoForward: false },
      { projId: 5, kind: 'loading', url: 'https://example.com/page2', canGoBack: true, canGoForward: false, loading: true },
      { projId: 5, kind: 'title', title: 'Example Page 2' },
      { projId: 5, kind: 'loading', url: 'https://example.com/page2', canGoBack: true, canGoForward: false, loading: false },
      { projId: 5, kind: 'fail', url: 'http://127.0.0.1:9', errorCode: -102, errorDescription: 'ERR_CONNECTION_REFUSED' },
    ]);

    // setWindowOpenHandler always denies popup and opens valid http(s) URL in same view
    expect(iv.invokeWindowOpen('https://docs.example.com/guide')).toEqual({ action: 'deny' });
    await Promise.resolve();
    expect(iv.loadURL).toHaveBeenCalledWith('https://docs.example.com/guide');

    iv.loadURL.mockClear();
    expect(iv.invokeWindowOpen('javascript:alert(1)')).toEqual({ action: 'deny' });
    await Promise.resolve();
    expect(iv.loadURL).not.toHaveBeenCalled();

    // Context menu includes nav + editable actions
    iv.wcEv.emit('context-menu', {}, { isEditable: true, editFlags: { canCut: true, canCopy: true, canPaste: false, canSelectAll: true } });
    expect(ctxMenus[0]?.map((m) => m.label ?? m.type)).toEqual(['后退', '前进', '刷新', 'separator', '剪切', '复制', '粘贴', 'separator', '全选']);
  });

  it('wires unified browserViewAction & bf:browserViewEvent end-to-end via main/ipc/preload without touching CDP', async () => {
    const handlers = new Map<string, (e: unknown, ...a: unknown[]) => unknown>();
    const mainEvBus = new EventEmitter();
    const { win, sent } = makeHostWindow();
    const origSend = win.webContents.send;
    win.webContents.send = (ch, ...args) => { origSend(ch, ...args); mainEvBus.emit(ch, {}, ...args); };
    const iv = makeInteractiveView('https://app.example.com');
    const menuPopup = vi.fn();
    const childEv = new EventEmitter();
    const fakeChild: CoreChildLike = {
      pid: 9001, stdin: { write: vi.fn(), end: vi.fn() },
      kill: () => { queueMicrotask(() => childEv.emit('exit', 0, 'SIGTERM')); return true; },
      on: (e, cb) => childEv.on(e, cb), once: (e, cb) => childEv.once(e, cb),
    };

    const running = bootstrapShell({
      app: { requestSingleInstanceLock: () => true, on: vi.fn(), quit: vi.fn(), getPath: () => mkTmp('bf487-ud-') },
      ipcMain: { handle: (ch, fn) => { handlers.set(ch, fn); } },
      createWindow: () => win,
      createView: () => iv.view,
      createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: () => ({ popup: menuPopup }),
      showErrorBox: vi.fn(), openFileDialog: async () => [], openDirDialog: async () => null, openExternalPath: async () => {},
      resourcesDir: mkTmp('bf487-res-'), preloadPath: '/p/preload.js', uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: macPlatformAdapter, skipManifestCheck: true, spawnCoreFn: () => fakeChild, argv: [], disableBrowserBridge: true, initialAccountId: 'acct_test',
    });
    expect(running).not.toBeNull();

    const ipcStub = {
      invoke: async (ch: string, ...a: unknown[]) => handlers.get(ch)?.({}, ...a),
      on: (c: string, fn: (_e: unknown, ...a: unknown[]) => void) => { mainEvBus.on(c, fn); },
      removeListener: (c: string, fn: (_e: unknown, ...a: unknown[]) => void) => { mainEvBus.off(c, fn); },
    };
    const api = exposeBfHost(
      { exposeInMainWorld: vi.fn() }, ipcStub,
      { windowChromeStyle: 'mac', apiBaseUrl: 'http://127.0.0.1:41689', wsUrl: 'ws://127.0.0.1:41689/ws', authToken: 't', isMainWindow: true },
    );

    const received: BrowserViewEventPayload[] = [];
    const off = api.onBrowserViewEvent((ev) => received.push(ev));

    // Unified single-channel native actions work with ZERO CDP invocations
    expect(await api.browserViewAction(7, 'navigate', 'example.com/start')).toEqual({ ok: true, url: 'https://example.com/start' });
    iv.setState({ url: 'https://example.com/start', back: true, fwd: true });
    expect(await api.browserViewAction(7, 'back')).toMatchObject({ ok: true, canGoBack: true, canGoForward: true });
    expect(await api.browserViewAction(7, 'forward')).toMatchObject({ ok: true });
    expect(await api.browserViewAction(7, 'reload')).toMatchObject({ ok: true });
    expect(await api.browserViewAction(7, 'stop')).toMatchObject({ ok: true });
    expect([iv.goBack.mock.calls.length, iv.goForward.mock.calls.length, iv.reload.mock.calls.length, iv.stop.mock.calls.length]).toEqual([1, 1, 1, 1]);
    expect(iv.dbgSend).not.toHaveBeenCalled();

    // Unsupported action is rejected cleanly
    expect(await handlers.get(IPC_CHANNELS.browserViewAction)?.({}, 7, 'exec_eval')).toMatchObject({ ok: false, code: 'INVALID_ACTION' });

    // Events forwarded to preload listener and cleaned up on unsubscribe
    iv.wcEv.emit('did-navigate-in-page');
    expect(received).toHaveLength(1);
    expect(received[0]).toMatchObject({ projId: 7, kind: 'navigate', url: 'https://example.com/start' });
    off();
    iv.wcEv.emit('did-navigate');
    expect(received).toHaveLength(1);
    expect(sent.some(([ch]) => ch === 'bf:browserViewEvent')).toBe(true);

    // Context menu triggers native popup
    iv.wcEv.emit('context-menu', {}, { isEditable: false, selectionText: 'hello' });
    expect(menuPopup).toHaveBeenCalledTimes(1);

    await running!.shutdown();
  });

  it('returns structured error codes in CoreBrowserBridge bridge_reply for CDP errors', async () => {
    const { win } = makeHostWindow();
    const iv = makeInteractiveView('https://example.com');
    const host = new BrowserViewHost(win, () => iv.view);
    host.setActiveAccount('acct_test');
    const replies: Array<{ ok: boolean; code?: string; req_id: string }> = [];

    const badReq = parseBrowserBridgeRequest({
      topic: TOPIC_TOOL_STATE,
      payload: { kind: 'browser_cdp_req', req_id: 'r-deny', proj_id: 2, method: 'Network.getCookies', params: {} },
    });
    expect(badReq).not.toBeNull();
    await executeBrowserBridgeRequest(badReq!, host, async (r) => { replies.push(r); });
    expect(replies[0]).toMatchObject({ req_id: 'r-deny', ok: false, code: 'CDP_METHOD_DENIED' });
  });
});

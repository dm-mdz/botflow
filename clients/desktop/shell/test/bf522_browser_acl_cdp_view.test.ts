import { EventEmitter } from 'node:events';
import { describe, expect, it, vi } from 'vitest';
import { ALLOWED_CDP_METHODS, BrowserViewHost, normalizeAclRules } from '../common/browser-view-host.js';
import { CoreBrowserBridge, executeBrowserBridgeRequest, parseBrowserBridgeRequest, TOPIC_TOOL_STATE, type WsLike } from '../common/browser-cdp-bridge.js';
import type { BrowserViewEventPayload, BrowserWindowLike, WebContentsViewLike } from '../common/index.js';
import { IPC_CHANNELS } from '../common/ipc-bridge.js';
import { exposeBfHost } from '../common/preload.js';
import { TrayManager } from '../common/tray-manager.js';

function makeHostWindow(): BrowserWindowLike {
  return {
    webContents: { send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => 'file:///ui/index.html', loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn() },
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(), maximize: vi.fn(), unmaximize: vi.fn(),
    isMaximized: () => false, isMinimized: () => false, isDestroyed: () => false, close: vi.fn(), destroy: vi.fn(), on: vi.fn(),
  };
}

function makeMockView(initialUrl = 'https://allowed.example.com/app') {
  const wcEv = new EventEmitter();
  let curUrl = initialUrl;
  let winOpen: ((d: { url: string }) => { action: 'allow' | 'deny' }) | null = null;
  let beforeReq: ((d: { url: string; resourceType?: string }, cb: (r: { cancel?: boolean }) => void) => void) | null = null;
  const capturePage = vi.fn(async () => ({
    getSize: () => ({ width: 1200, height: 800 }),
    resize: vi.fn(({ width }: { width?: number }) => ({ toJPEG: (q: number) => Buffer.from(`jpg:${width}:${q}`) })),
    toJPEG: () => Buffer.from('raw'),
  }));
  const dbgSend = vi.fn(async () => ({ ok: true }));
  const loadURL = vi.fn(async (u: string) => { curUrl = u; });
  const destroy = vi.fn();
  const clearStorageData = vi.fn(async () => {});
  const view: WebContentsViewLike = {
    setBounds: vi.fn(),
    setVisible: vi.fn(),
    webContents: {
      send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => curUrl, loadURL,
      capturePage, executeJavaScript: vi.fn(async () => 0),
      on: (ev, fn) => { wcEv.on(ev, fn); },
      setWindowOpenHandler: (fn) => { winOpen = fn; },
      debugger: { isAttached: () => true, attach: vi.fn(), detach: vi.fn(), sendCommand: dbgSend },
      session: { clearStorageData, webRequest: { onBeforeRequest: (fn) => { beforeReq = fn; } } },
      destroy,
    },
  };
  return {
    view, wcEv, capturePage, dbgSend, loadURL, destroy, clearStorageData,
    setUrl: (u: string) => { curUrl = u; },
    invokeWindowOpen: (url: string) => winOpen?.({ url }),
    invokeBeforeRequest: (url: string, resourceType = 'mainFrame') => {
      let out: { cancel?: boolean } = {};
      beforeReq?.({ url, resourceType }, (r) => { out = r; });
      return out;
    },
  };
}

describe('BF-522 & BF-531 Shell: capturePage resize, 12 CDP whitelist, ACL pre-guards, destroy & TrayManager default', () => {
  it('TC-L1-01: captureAndHide calls capturePage() with zero args, resizes image, and degrades safely on error/timeout', async () => {
    const win = makeHostWindow();
    const mv = makeMockView();
    const host = new BrowserViewHost(win, () => mv.view, 30);
    host.setActiveAccount('acct_test');
    host.getOrCreateView(7);

    const dataUrl = await host.captureAndHide(7);
    expect(mv.capturePage).toHaveBeenCalledTimes(1);
    expect(mv.capturePage.mock.calls[0]).toEqual([]);
    expect(dataUrl).toBe(`data:image/jpeg;base64,${Buffer.from('jpg:600:70').toString('base64')}`);
    expect(mv.view.setVisible).toHaveBeenLastCalledWith(false);

    // Reject path returns null and still hides view
    mv.capturePage.mockRejectedValueOnce(new Error('capture failed'));
    expect(await host.captureAndHide(7)).toBeNull();
    expect(mv.view.setVisible).toHaveBeenLastCalledWith(false);

    // Timeout path after a prior good capture falls back to last-good frame and still hides view
    // Old expectation: timeout degraded to null; BF-762 Phase-2 falls back to last-good frame (cold timeout still returns null).
    mv.capturePage.mockImplementationOnce(() => new Promise(() => {}));
    expect(await host.captureAndHide(7)).toBe(dataUrl);
    expect(mv.view.setVisible).toHaveBeenLastCalledWith(false);

    // Cold timeout with no prior capture returns null
    const mvCold = makeMockView();
    const hostCold = new BrowserViewHost(win, () => mvCold.view, 25);
    hostCold.setActiveAccount('acct_test');
    hostCold.getOrCreateView(8);
    mvCold.capturePage.mockImplementationOnce(() => new Promise(() => {}));
    expect(await hostCold.captureAndHide(8)).toBeNull();
    expect(mvCold.view.setVisible).toHaveBeenLastCalledWith(false);
  });

  it('TC-L1-03: ALLOWED_CDP_METHODS includes the unified Phase-2 whitelist and rejects dangerous methods', () => {
    const expected = [
      'Page.navigate', 'Page.reload', 'Page.captureScreenshot', 'Page.getLayoutMetrics',
      'Page.startScreencast', 'Page.stopScreencast', 'Page.screencastFrameAck',
      'DOM.getDocument', 'DOM.querySelector', 'DOM.getOuterHTML', 'DOM.describeNode', 'DOM.getBoxModel', 'DOM.resolveNode',
      'Accessibility.getFullAXTree', 'Runtime.evaluate', 'Runtime.callFunctionOn',
      'Input.dispatchMouseEvent', 'Input.dispatchKeyEvent', 'Input.insertText', 'Emulation.setDeviceMetricsOverride',
    ];
    // Old expectation: 12 methods (19 in R1); BF-762 R2 adds DOM.resolveNode for AXTree @eN fill/select (20 total).
    expect(ALLOWED_CDP_METHODS.size).toBe(20);
    for (const m of expected) expect(ALLOWED_CDP_METHODS.has(m)).toBe(true);
    for (const bad of ['Network.getCookies', 'Storage.getCookies', 'Fetch.enable']) {
      expect(ALLOWED_CDP_METHODS.has(bad)).toBe(false);
    }
  });

  it('TC-L1-04 & TC-L1-05: blocks will-navigate, will-redirect, windowOpen, webRequest & Runtime.evaluate on denied origins while allowing about:blank', async () => {
    const events: BrowserViewEventPayload[] = [];
    const win = makeHostWindow();
    const mv = makeMockView('https://allowed.example.com/page');
    const host = new BrowserViewHost(win, () => mv.view, 80, { onEvent: (e) => events.push(e) });
    host.setActiveAccount('acct_test');
    host.setProjectAcl(5, [
      { ruleType: 'deny', pattern: '*evil.test', enabled: true },
      { ruleType: 'allow', pattern: 'allowed.example.com', enabled: true },
    ]);
    host.getOrCreateView(5);

    // 1. will-navigate denied
    const navEv = { preventDefault: vi.fn() };
    mv.wcEv.emit('will-navigate', navEv, 'https://sub.evil.test/x');
    expect(navEv.preventDefault).toHaveBeenCalledTimes(1);

    // 2. will-redirect denied
    const redirEv = { preventDefault: vi.fn() };
    mv.wcEv.emit('will-redirect', redirEv, 'https://sub.evil.test/y');
    expect(redirEv.preventDefault).toHaveBeenCalledTimes(1);

    // 3. setWindowOpenHandler denied without navigating
    expect(mv.invokeWindowOpen('https://other.org/popup')).toEqual({ action: 'deny' });
    await Promise.resolve();
    expect(mv.loadURL).not.toHaveBeenCalled();

    // 4. webRequest.onBeforeRequest cancels mainFrame & subFrame, allows about:blank
    expect(mv.invokeBeforeRequest('https://sub.evil.test/frame', 'subFrame')).toEqual({ cancel: true });
    expect(mv.invokeBeforeRequest('https://other.org/main', 'mainFrame')).toEqual({ cancel: true });
    expect(mv.invokeBeforeRequest('about:blank', 'mainFrame')).toEqual({});
    expect(mv.invokeBeforeRequest('https://allowed.example.com/ok', 'mainFrame')).toEqual({});

    expect(events.filter((e) => e.kind === 'acl_blocked').length).toBeGreaterThanOrEqual(4);

    // 5. Runtime.evaluate allowed on allowed origin, blocked on denied origin
    await expect(host.sendCdpCommand(5, 'Runtime.evaluate', { expression: 'document.title' })).resolves.toEqual({ ok: true });
    mv.setUrl('https://sub.evil.test/bad');
    await expect(host.sendCdpCommand(5, 'Runtime.evaluate', { expression: '1' })).rejects.toMatchObject({ code: 'ACL_BLOCKED' });

    // 6. QA-W2-05: 302 redirect ACL block suppresses follow-up ERR_FAILED (-2) fail event and returns ACL_BLOCKED, while real -102 errors still emit fail
    events.length = 0;
    mv.loadURL.mockImplementationOnce(async () => {
      mv.wcEv.emit('did-start-loading');
      mv.wcEv.emit('will-redirect', { preventDefault: vi.fn() }, 'https://sub.evil.test/redir-target');
      mv.wcEv.emit('did-fail-load', {}, -2, 'ERR_FAILED', 'https://sub.evil.test/redir-target', true);
      throw Object.assign(new Error('ERR_FAILED (-2)'), { code: 'ERR_FAILED', errno: -2 });
    });
    const redirRes = await host.navigate(5, 'https://allowed.example.com/redir-blocked');
    expect(redirRes).toMatchObject({ ok: false, code: 'ACL_BLOCKED' });
    expect(events.some((e) => e.kind === 'acl_blocked')).toBe(true);
    expect(events.some((e) => e.kind === 'fail')).toBe(false);

    // Real network error on next allowed navigation still emits fail
    events.length = 0;
    mv.wcEv.emit('did-start-loading');
    mv.wcEv.emit('did-fail-load', {}, -102, 'ERR_CONNECTION_REFUSED', 'https://allowed.example.com/down', true);
    expect(events.some((e) => e.kind === 'fail' && e.errorCode === -102)).toBe(true);
  });

  it('TC-L1-06: syncs ACL over CoreBrowserBridge WS, exposes browserViewDestroy/SetAcl via preload, and destroys view cleanly', async () => {
    const win = makeHostWindow();
    const mv = makeMockView('https://allowed.example.com');
    const host = new BrowserViewHost(win, () => mv.view);
    host.setActiveAccount('acct_test');
    let fakeWs: WsLike | null = null;
    const bridge = new CoreBrowserBridge({
      apiBaseUrl: 'http://127.0.0.1:41689', wsUrl: 'ws://127.0.0.1:41689/ws', authToken: 'tok', browserViews: host,
      wsFactory: () => {
        fakeWs = { onopen: null, onmessage: null, onclose: null, onerror: null, send: vi.fn(), close: vi.fn() };
        return fakeWs;
      },
    });
    bridge.start();
    fakeWs!.onmessage?.({ data: JSON.stringify({ topic: TOPIC_TOOL_STATE, payload: { kind: 'browser_acl_sync', proj_id: 9, rules: [{ rule_type: 'deny', pattern: '*blocked.test', enabled: true }] } }) });
    expect(host.checkUrlAcl(9, 'https://a.blocked.test').allowed).toBe(false);

    // Legacy rule_type & C core browser_acl_sync raw payload { id, mode: 'whitelist'|'blacklist', pattern, enabled } + UI action: 'allow'
    expect(
      normalizeAclRules([
        { id: 1, mode: 'whitelist', pattern: 'http://127.0.0.1:50783/*', enabled: true },
        { id: 2, mode: 'blacklist', pattern: '*evil.test', enabled: true },
        { id: 3, action: 'allow', pattern: 'docs.example.com', enabled: true },
        { id: 4, action: 'deny', pattern: '*ads.example.com', enabled: 1 },
        { id: 5, mode: 'whitelist', pattern: 'disabled.example.com', enabled: 0 },
      ]),
    ).toEqual([
      { ruleType: 'allow', pattern: 'http://127.0.0.1:50783/*', enabled: true },
      { ruleType: 'deny', pattern: '*evil.test', enabled: true },
      { ruleType: 'allow', pattern: 'docs.example.com', enabled: true },
      { ruleType: 'deny', pattern: '*ads.example.com', enabled: true },
      { ruleType: 'allow', pattern: 'disabled.example.com', enabled: false },
    ]);

    fakeWs!.onmessage?.({
      data: JSON.stringify({
        topic: TOPIC_TOOL_STATE,
        payload: {
          kind: 'browser_acl_sync',
          proj_id: 10,
          rules: [
            { id: 1, mode: 'whitelist', pattern: 'http://127.0.0.1:50783/*', enabled: true },
            { id: 2, mode: 'blacklist', pattern: 'http://127.0.0.1:50783/blocked*', enabled: true },
          ],
        },
      }),
    });
    expect(host.checkUrlAcl(10, 'http://127.0.0.1:50783/bf560-live-check')).toEqual({ allowed: true });
    expect(host.checkUrlAcl(10, 'http://127.0.0.1:50783/blocked-secret').allowed).toBe(false);
    expect(host.checkUrlAcl(10, 'https://unlisted.example.org/').allowed).toBe(false);

    // Bridge replies ACL_BLOCKED for denied Page.navigate
    const replies: Array<{ ok: boolean; code?: string }> = [];
    const req = parseBrowserBridgeRequest({ topic: TOPIC_TOOL_STATE, payload: { kind: 'browser_cdp_req', req_id: 'r1', proj_id: 9, method: 'Page.navigate', params: { url: 'https://a.blocked.test' } } });
    await executeBrowserBridgeRequest(req!, host, async (r) => { replies.push(r); });
    expect(replies[0]).toMatchObject({ ok: false, code: 'ACL_BLOCKED' });
    bridge.stop();

    // Destroy cleans up view & preload exposes browserViewDestroy + browserViewSetAcl
    host.getOrCreateView(9);
    await host.destroyProjectView(9);
    expect(win.contentView!.removeChildView).toHaveBeenCalledWith(mv.view);
    expect(mv.clearStorageData).toHaveBeenCalledTimes(1);
    expect(mv.destroy).toHaveBeenCalledTimes(1);

    const invoked: Array<[string, unknown[]]> = [];
    const api = exposeBfHost(
      { exposeInMainWorld: vi.fn() },
      { invoke: async (ch, ...a) => { invoked.push([ch, a]); } },
      { windowChromeStyle: 'mac', apiBaseUrl: 'http://127.0.0.1:1', wsUrl: 'ws://127.0.0.1:1/ws', authToken: 't', isMainWindow: true },
    );
    await api.browserViewDestroy(9);
    await api.browserViewSetAcl(9, [{ ruleType: 'deny', pattern: '*evil.test' }]);
    expect(invoked).toEqual([
      [IPC_CHANNELS.browserViewDestroy, [9]],
      [IPC_CHANNELS.browserViewSetAcl, [9, [{ ruleType: 'deny', pattern: '*evil.test' }]]],
    ]);
  });

  it('TC-L1-30: TrayManager defaults initialMinimizeToTray to true', () => {
    const win = makeHostWindow();
    const tray = new TrayManager({
      supportsTray: true,
      createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: vi.fn(),
      onQuit: vi.fn(),
    });
    tray.attach(win);
    expect(tray.shouldHideOnClose).toBe(true);
    tray.setMinimizeToTray(false);
    expect(tray.shouldHideOnClose).toBe(false);
  });
});

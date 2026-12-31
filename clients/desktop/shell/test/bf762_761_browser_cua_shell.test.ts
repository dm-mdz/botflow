import { EventEmitter } from 'node:events';
import { describe, expect, it, vi } from 'vitest';
import { BrowserViewHost, CAPTURE_TIMEOUT_MS, MAX_TABS_PER_PROJECT, OFFSCREEN_PARK_BOUNDS } from '../common/browser-view-host.js';
import { executeBrowserAct } from '../common/browser-act-runner.js';
import { CoreBrowserBridge, executeBrowserBridgeRequest, parseBrowserBridgeRequest, TOPIC_TOOL_STATE, type WsLike } from '../common/browser-cdp-bridge.js';
import { CuaBorderOverlay, parseCuaBorderState, type CuaBorderToastPayload, type OverlayWindowLike } from '../common/cua-border-overlay.js';
import type { BrowserViewEventPayload, BrowserWindowLike, WebContentsViewLike } from '../common/index.js';

function makeHostWin(): BrowserWindowLike {
  return {
    webContents: { send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => '', loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn() },
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(), maximize: vi.fn(), unmaximize: vi.fn(),
    isMaximized: () => false, isMinimized: () => false, isDestroyed: () => false, close: vi.fn(), destroy: vi.fn(), on: vi.fn(),
  };
}

function makeMockTabView(initialUrl = 'https://app.example.com') {
  let curUrl = initialUrl;
  let winOpen: ((d: { url: string }) => { action: 'allow' | 'deny' }) | null = null;
  const ev = new EventEmitter();
  const dbgSend = vi.fn(async (method: string, params?: Record<string, unknown>) => {
    if (method === 'Accessibility.getFullAXTree') {
      return {
        nodes: [
          { ignored: false, role: { value: 'textbox' }, name: { value: 'Email' }, backendDOMNodeId: 101 },
          { ignored: false, role: { value: 'textbox' }, name: { value: 'Password' }, backendDOMNodeId: 102, properties: [{ name: 'type', value: { value: 'password' } }] },
          { ignored: false, role: { value: 'button' }, name: { value: 'Sign In' }, backendDOMNodeId: 103 },
          { ignored: false, role: { value: 'combobox' }, name: { value: 'Plan' }, backendDOMNodeId: 104 },
        ],
      };
    }
    if (method === 'DOM.resolveNode') return { object: { objectId: `obj-${String(params?.backendNodeId ?? 0)}` } };
    if (method === 'Runtime.callFunctionOn') {
      const fn = String(params?.functionDeclaration ?? '');
      const oid = String(params?.objectId ?? '');
      if (fn.includes('filled:true')) return { result: { value: { filled: true, redacted: oid === 'obj-102' } } };
      if (fn.includes('SELECT')) return { result: { value: true } };
      return { result: { value: true } };
    }
    if (method === 'DOM.getBoxModel') return { model: { content: [10, 20, 110, 20, 110, 60, 10, 60] } };
    if (method === 'Runtime.evaluate') {
      const expr = String(params?.expression ?? '');
      if (expr.includes('document.querySelector("")')) throw new Error('SyntaxError: empty selector');
      if (expr.includes('location.href')) return { result: { value: { url: curUrl, title: 'Login' } } };
      if (expr.includes('document.querySelector')) return { result: { value: expr.includes('redacted') ? { filled: true, redacted: true } : true } };
      return { result: { value: 'ok-ro' } };
    }
    return { ok: true };
  });
  const setBackgroundThrottling = vi.fn();
  const focus = vi.fn();
  const loadURL = vi.fn(async (u: string) => { curUrl = u; });
  const setBounds = vi.fn();
  const setVisible = vi.fn();
  const view: WebContentsViewLike = {
    setBounds,
    setVisible,
    webContents: {
      send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1,
      getURL: () => curUrl, loadURL, focus, setBackgroundThrottling,
      capturePage: vi.fn(async () => ({ toDataURL: () => 'data:image/png;base64,QUJD' })),
      executeJavaScript: vi.fn(async () => 1),
      on: (name, fn) => { ev.on(name, fn); },
      setWindowOpenHandler: (fn) => { winOpen = fn; },
      debugger: { isAttached: () => true, attach: vi.fn(), detach: vi.fn(), sendCommand: dbgSend },
      destroy: vi.fn(),
    },
  };
  return { view, dbgSend, setBackgroundThrottling, focus, loadURL, setBounds, setVisible, invokeOpen: (u: string) => winOpen?.({ url: u }) };
}

describe('BF-762 & BF-761 Shell: multi-tab pool, warm parking, 9 browser-act verbs, bridge timeout/fallback & CUA border overlay', () => {
  it('opens OAuth popups in child tab without overwriting opener and enforces 8-tab LRU cap', async () => {
    const win = makeHostWin();
    const events: BrowserViewEventPayload[] = [];
    const created: ReturnType<typeof makeMockTabView>[] = [];
    const host = new BrowserViewHost(win, () => { const mv = makeMockTabView(); created.push(mv); return mv.view; }, CAPTURE_TIMEOUT_MS, { onEvent: (e) => events.push(e) });
    host.setActiveAccount('acct_test');

    await host.navigate(1, 'https://app.example.com/login');
    expect(created).toHaveLength(1);
    const openerTab = host.getActiveTabId(1);
    expect(created[0]!.invokeOpen('https://accounts.example.com/oauth')).toEqual({ action: 'deny' });
    await new Promise((r) => setTimeout(r, 10));

    expect(created).toHaveLength(2);
    expect(created[0]!.loadURL).toHaveBeenCalledTimes(1); // opener NOT overwritten!
    expect(created[1]!.loadURL).toHaveBeenCalledWith('https://accounts.example.com/oauth');
    expect(events.some((e) => e.kind === 'tab_opened' && e.openerTabId === openerTab)).toBe(true);

    for (let i = 0; i < 10; i++) await host.createTab(1, `https://app.example.com/t${i}`);
    expect(host.listTabs(1).length).toBeLessThanOrEqual(MAX_TABS_PER_PROJECT);
  });

  it('parks hidden views offscreen at 1280x800 with backgroundThrottling=false and runs all 9 browser-act actions with password redaction', async () => {
    const win = makeHostWin();
    const created: ReturnType<typeof makeMockTabView>[] = [];
    const host = new BrowserViewHost(win, () => { const mv = makeMockTabView(); created.push(mv); return mv.view; });
    host.setActiveAccount('acct_test');

    const nav = await executeBrowserAct(host, { proj_id: 2, action: 'navigate', url: 'https://shop.example.com' });
    expect(nav.url).toBe('https://shop.example.com');

    const snap = await executeBrowserAct(host, { proj_id: 2, action: 'snapshot' });
    const refs = snap.refs as Array<{ ref: string; name: string; redacted?: boolean }>;
    expect(refs.map((r) => r.ref)).toEqual(['@e1', '@e2', '@e3', '@e4']);
    expect(refs[1]!.name).toBe('[REDACTED]');
    expect(refs[1]!.redacted).toBe(true);
    expect(created[0]!.setBounds).toHaveBeenCalledWith(OFFSCREEN_PARK_BOUNDS);
    expect(created[0]!.setBackgroundThrottling).toHaveBeenCalledWith(false);

    const clk = await executeBrowserAct(host, { proj_id: 2, action: 'click', params: { ref: '@e3' } });
    expect(clk.clicked).toBe(true);
    // R-2: AXTree @eN refs (with backendDOMNodeId, no CSS selector) MUST resolve via DOM.resolveNode + Runtime.callFunctionOn (0 querySelector(""))
    const fillAxEmail = await executeBrowserAct(host, { proj_id: 2, action: 'fill', params: { ref: '@e1', value: 'user@example.com' } });
    expect(fillAxEmail).toMatchObject({ filled: true, redacted: false, ref: '@e1' });
    const fillAxPwd = await executeBrowserAct(host, { proj_id: 2, action: 'fill', params: { ref: '@e2', value: 's3cr3t' } });
    expect(fillAxPwd).toMatchObject({ filled: true, redacted: true, ref: '@e2' });
    const selAx = await executeBrowserAct(host, { proj_id: 2, action: 'select', params: { ref: '@e4', value: 'pro' } });
    expect(selAx).toMatchObject({ selected: true, value: 'pro', ref: '@e4' });
    expect(created[0]!.dbgSend).toHaveBeenCalledWith('DOM.resolveNode', { backendNodeId: 101 });
    expect(created[0]!.dbgSend).toHaveBeenCalledWith('DOM.resolveNode', { backendNodeId: 102 });
    expect(created[0]!.dbgSend).toHaveBeenCalledWith('DOM.resolveNode', { backendNodeId: 104 });
    const fill = await executeBrowserAct(host, { proj_id: 2, action: 'fill', params: { selector: 'input[type="password"]', value: 's3cr3t' } });
    expect(fill.redacted).toBe(true);
    const sel = await executeBrowserAct(host, { proj_id: 2, action: 'select', params: { selector: '#plan', value: 'pro' } });
    expect(sel.selected).toBe(true);
    const wait = await executeBrowserAct(host, { proj_id: 2, action: 'wait', params: { ms: 5 } });
    expect(wait.waited_ms).toBe(5);
    const shot = await executeBrowserAct(host, { proj_id: 2, action: 'screenshot' });
    expect(String(shot.data_url)).toContain('data:image/png;base64,');
    const ro = await executeBrowserAct(host, { proj_id: 2, action: 'eval_ro', params: { expression: 'document.title' } });
    expect(ro.value).toBe('ok-ro');
    await expect(executeBrowserAct(host, { proj_id: 2, action: 'eval_ro', params: { expression: 'document.cookie = "x=1"' } })).rejects.toThrow(/mutating/);
    await expect(executeBrowserAct(host, { proj_id: 2, action: 'bogus' as never })).rejects.toMatchObject({ code: 'ACT_ACTION_DENIED' });
    const tabs = await executeBrowserAct(host, { proj_id: 2, action: 'tabs', params: { op: 'list' } });
    expect(Array.isArray(tabs.tabs)).toBe(true);
  });

  it('handles browser_act_req timeout -> CDP_TIMEOUT, echoes req_id/tab_id/peer_id, and falls back from WS to HTTP +1 retry', async () => {
    const win = makeHostWin();
    const mv = makeMockTabView();
    mv.dbgSend.mockImplementationOnce(() => new Promise(() => {}));
    const host = new BrowserViewHost(win, () => mv.view);
    host.setActiveAccount('acct_test');

    const parsed = parseBrowserBridgeRequest({
      topic: TOPIC_TOOL_STATE,
      payload: { kind: 'browser_act_req', req_id: 'r-timeout', proj_id: 3, bot_id: 9, tab_id: 'tab_1', peer_id: 'dev_remote', timeout_ms: 1000, action: 'eval_ro', params: { expression: '1+1' } },
    });
    expect(parsed?.kind).toBe('browser_act_req');

    const replies: Array<{ reply: unknown; method: string }> = [];
    const res = await executeBrowserBridgeRequest(parsed!, host, async (reply, method) => { replies.push({ reply, method }); }, 35);
    expect(res).toMatchObject({ bridge_reply: true, req_id: 'r-timeout', tab_id: 'tab_1', peer_id: 'dev_remote', ok: false, code: 'CDP_TIMEOUT' });
    expect(replies[0]!.method).toBe('tool.browser.act');

    // WS failure -> HTTP fallback with 1 retry
    let httpCalls = 0;
    const fetchFn = vi.fn(async (_url: string, _init: { method: string; headers: Record<string, string>; body: string }) => {
      httpCalls += 1;
      if (httpCalls === 1) throw new Error('ECONNRESET');
      return { ok: true };
    });
    let wsInst: WsLike | null = null;
    let wsSendCount = 0;
    const bridge = new CoreBrowserBridge({
      apiBaseUrl: 'http://127.0.0.1:41689',
      wsUrl: 'ws://127.0.0.1:41689/ws',
      authToken: 'tok-x',
      browserViews: host,
      httpRetryDelayMs: 10,
      fetchFn,
      wsFactory: () => {
        wsInst = { onopen: null, onmessage: null, onclose: null, onerror: null, send: () => { if (++wsSendCount > 1) throw new Error('ws broken'); }, close: vi.fn() };
        return wsInst;
      },
    });
    bridge.start();
    wsInst!.onopen?.();
    await bridge.postReply({ bridge_reply: true, req_id: 'r-http', tab_id: 'tab_1', peer_id: 'dev_remote', ok: true, result: { ok: true } }, 'tool.browser.act');
    expect(fetchFn).toHaveBeenCalledTimes(2);
    expect(String(fetchFn.mock.calls[0]![0])).toBe('http://127.0.0.1:41689/rpc');
    bridge.stop();
  });

  it('CuaBorderOverlay shows ONLY on foreground active/paused_human, 0 border on background/none, and auto-destroys + toasts on HUMAN_PREEMPTED_EXIT', () => {
    const overlays: Array<{ win: OverlayWindowLike; urls: string[] }> = [];
    const toasts: CuaBorderToastPayload[] = [];
    const ctrl = new CuaBorderOverlay({
      createOverlayWindow: () => {
        const urls: string[] = [];
        let destroyed = false;
        const win: OverlayWindowLike = {
          show: vi.fn(), showInactive: vi.fn(), hide: vi.fn(),
          destroy: vi.fn(() => { destroyed = true; }),
          isDestroyed: () => destroyed,
          setBounds: vi.fn(), setIgnoreMouseEvents: vi.fn(), setAlwaysOnTop: vi.fn(),
          loadURL: vi.fn((u: string) => { urls.push(u); }),
        };
        overlays.push({ win, urls });
        return win;
      },
      onToast: (t) => toasts.push(t),
    });

    // Background control_mode MUST NEVER show a border
    ctrl.applyState(parseCuaBorderState({ kind: 'cua_border_state', cua_border_state: 'active', control_mode: 'background', proj_id: 1, bot_id: 2 })!);
    expect(ctrl.isVisible).toBe(false);
    expect(overlays).toHaveLength(0);

    // Foreground active -> click-through overlay visible
    ctrl.applyState(parseCuaBorderState({ kind: 'cua_border_state', cua_border_state: 'active', control_mode: 'foreground', proj_id: 1, bot_id: 2 })!);
    expect(ctrl.isVisible).toBe(true);
    expect(overlays[0]!.win.setIgnoreMouseEvents).toHaveBeenCalledWith(true, { forward: true });

    // Paused human -> amber countdown from retry_delay_ms / next_retry_at_ms
    ctrl.applyState(parseCuaBorderState({ kind: 'cua_border_state', cua_border_state: 'paused_human', control_mode: 'foreground', proj_id: 1, bot_id: 2, retry_base_sec: 3, retry_delay_ms: 6000, preempt_count: 2, auto_exited: false, reason: 'human_preempt' })!);
    expect(ctrl.currentMode).toBe('paused_human');
    expect(decodeURIComponent(overlays[0]!.urls.at(-1)!)).toContain('6s');

    // auto_exited:true / >3 preempt -> HUMAN_PREEMPTED_EXIT auto-destroys & emits toast
    ctrl.applyState(parseCuaBorderState({ kind: 'cua_border_state', cua_border_state: 'none', control_mode: 'foreground', proj_id: 1, bot_id: 2, reason: 'HUMAN_PREEMPTED_EXIT', preempt_count: 4, auto_exited: true })!);
    expect(ctrl.isVisible).toBe(false);
    expect(overlays[0]!.win.destroy).toHaveBeenCalledTimes(1);
    expect(toasts).toHaveLength(1);
    expect(toasts[0]).toMatchObject({ reason: 'HUMAN_PREEMPTED_EXIT', projId: 1, botId: 2, preemptCount: 4 });
  });
});

import { EventEmitter } from 'node:events';
import vm from 'node:vm';
import { describe, expect, it, vi } from 'vitest';
import {
  CoreBrowserBridge,
  TOPIC_TOOL_STATE,
  type WsLike,
} from '../common/browser-cdp-bridge.js';
import { BrowserViewHost } from '../common/browser-view-host.js';
import type { BrowserWindowLike, WebContentsViewLike } from '../common/index.js';

function makeFakeWindow(): BrowserWindowLike {
  const emitter = new EventEmitter();
  return {
    webContents: {
      send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1,
      getURL: () => 'file:///ui/index.html', loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(),
    },
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(),
    minimize: vi.fn(), maximize: vi.fn(), unmaximize: vi.fn(),
    isMaximized: () => false, isMinimized: () => false, close: vi.fn(), destroy: vi.fn(),
    on: (e, fn) => { emitter.on(e, fn); },
  };
}

describe('BF-349: Electron shell zero-plaintext autofill bridge hardening', () => {
  it('defaults empty selector to input[type="password"], uses native HTMLInputElement setter for controlled inputs, and zeroizes bytes', async () => {
    const win = makeFakeWindow();
    const nativeSetterCalls: string[] = [];
    const instanceSetterCalls: string[] = [];
    const dispatchedEvents: string[] = [];
    let focused = false;
    let queriedSelector = '';

    class FakeHTMLInputElement {
      private _val = '';
      focus() { focused = true; }
      dispatchEvent(ev: { type: string }) { dispatchedEvents.push(ev.type); }
      get value() { return this._val; }
      set value(v: string) {
        nativeSetterCalls.push(v);
        this._val = v;
      }
    }
    const pwdInput = new FakeHTMLInputElement();
    // Simulate React/Vue controlled input overriding instance value property
    Object.defineProperty(pwdInput, 'value', {
      configurable: true,
      get: () => nativeSetterCalls.at(-1) ?? '',
      set: (v: string) => { instanceSetterCalls.push(v); },
    });

    const plainFallbackEl = {
      value: '',
      focus: vi.fn(),
      dispatchEvent: vi.fn(),
    };

    const execJs = vi.fn(async (code: string) => {
      const ctx = vm.createContext({
        window: { location: { origin: 'https://login.example.com' } },
        HTMLInputElement: FakeHTMLInputElement,
        Event: class { constructor(public readonly type: string, public readonly init?: unknown) {} },
        document: {
          querySelector: (sel: string) => {
            queriedSelector = sel;
            if (sel === 'input[type="password"]') return pwdInput;
            if (sel === '#custom-el') return plainFallbackEl;
            return null;
          },
        },
      });
      return vm.runInContext(code, ctx);
    });

    const view: WebContentsViewLike = {
      setBounds: vi.fn(), setVisible: vi.fn(),
      webContents: {
        send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1,
        getURL: () => 'https://login.example.com/signin', loadURL: vi.fn(),
        capturePage: vi.fn(), executeJavaScript: execJs,
      },
    };
    const host = new BrowserViewHost(win, () => view);
    host.setActiveAccount('acct_test');
    host.getOrCreateView(42);

    const secretA = new TextEncoder().encode('SuperSecret!99');
    const secretB = new TextEncoder().encode('FallbackVal');
    const res = await host.autofill(42, {
      expectedOrigin: 'https://login.example.com',
      fields: [
        { selector: '', valueBytes: secretA },
        { selector: '#custom-el', valueBytes: secretB },
      ],
    });

    expect(res).toEqual({ filled: 2 });
    expect(focused).toBe(true);
    expect(nativeSetterCalls).toEqual(['SuperSecret!99']);
    expect(instanceSetterCalls).toEqual([]);
    expect(dispatchedEvents).toEqual(['input', 'change']);
    expect(plainFallbackEl.value).toBe('FallbackVal');
    expect(queriedSelector).toBe('#custom-el');
    // Both secret buffers must be zeroized to all 0s
    expect(Array.from(secretA).every((b) => b === 0)).toBe(true);
    expect(Array.from(secretB).every((b) => b === 0)).toBe(true);
  });

  it('rejects preflight and runtime origin mismatch while always zeroizing valueBytes on failure', async () => {
    const win = makeFakeWindow();
    let curUrl = 'https://evil.example.net/phish';
    const execJs = vi.fn(async (code: string) => {
      const ctx = vm.createContext({
        window: { location: { origin: 'https://redirected.example.org' } },
        document: { querySelector: () => null },
      });
      return vm.runInContext(code, ctx);
    });
    const view: WebContentsViewLike = {
      setBounds: vi.fn(), setVisible: vi.fn(),
      webContents: {
        send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1,
        getURL: () => curUrl, loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: execJs,
      },
    };
    const host = new BrowserViewHost(win, () => view);
    host.setActiveAccount('acct_test');
    host.getOrCreateView(7);

    // 1. Preflight origin mismatch
    const s1 = new TextEncoder().encode('NoLeakPreflight');
    await expect(host.autofill(7, {
      expectedOrigin: 'https://bank.example.com',
      fields: [{ selector: '   ', valueBytes: s1 }],
    })).rejects.toThrow(/Origin mismatch/i);
    expect(execJs).not.toHaveBeenCalled();
    expect(Array.from(s1).every((b) => b === 0)).toBe(true);

    // 2. Runtime atomic origin mismatch inside executeJavaScript
    curUrl = 'https://bank.example.com/login';
    const s2 = new TextEncoder().encode('NoLeakRuntime');
    await expect(host.autofill(7, {
      expectedOrigin: 'https://bank.example.com',
      fields: [{ selector: '', valueBytes: s2 }],
    })).rejects.toThrow(/Runtime origin mismatch/i);
    expect(execJs).toHaveBeenCalledTimes(1);
    expect(Array.from(s2).every((b) => b === 0)).toBe(true);

    // 3. executeJavaScript throws -> valueBytes still zeroized
    execJs.mockRejectedValueOnce(new Error('Renderer crashed'));
    const s3 = new TextEncoder().encode('NoLeakCrash');
    await expect(host.autofill(7, {
      expectedOrigin: 'https://bank.example.com',
      fields: [{ selector: '', valueBytes: s3 }],
    })).rejects.toThrow(/Renderer crashed/i);
    expect(Array.from(s3).every((b) => b === 0)).toBe(true);
  });

  it('completes CoreBrowserBridge browser_autofill_req end-to-end with value_b64/empty selector and zero plaintext in reply', async () => {
    const win = makeFakeWindow();
    const seenSelectors: string[] = [];
    const writtenValues: string[] = [];

    class FakeHTMLInputElement {
      focus() {}
      dispatchEvent() {}
      set value(v: string) { writtenValues.push(v); }
    }
    const pwdEl = new FakeHTMLInputElement();

    const view: WebContentsViewLike = {
      setBounds: vi.fn(), setVisible: vi.fn(),
      webContents: {
        send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1,
        getURL: () => 'https://portal.example.com/auth', loadURL: vi.fn(), capturePage: vi.fn(),
        executeJavaScript: async (code: string) => vm.runInNewContext(code, {
          window: { location: { origin: 'https://portal.example.com' } },
          HTMLInputElement: FakeHTMLInputElement,
          Event: class { constructor(public readonly type: string) {} },
          document: {
            querySelector: (sel: string) => {
              seenSelectors.push(sel);
              return sel === 'input[type="password"]' ? pwdEl : null;
            },
          },
        }),
      },
    };
    const browserViews = new BrowserViewHost(win, () => view);
    browserViews.setActiveAccount('acct_test');
    browserViews.getOrCreateView(15);

    const wsSent: string[] = [];
    let activeWs: WsLike | null = null;
    const bridge = new CoreBrowserBridge({
      apiBaseUrl: 'http://127.0.0.1:41689',
      wsUrl: 'ws://127.0.0.1:41689/ws',
      authToken: 'tok-af-349',
      browserViews,
      wsFactory: () => {
        activeWs = {
          onopen: null, onmessage: null, onclose: null, onerror: null,
          send: (d) => wsSent.push(d), close: vi.fn(),
        };
        return activeWs;
      },
    });

    bridge.start();
    activeWs!.onopen?.();
    const secretPlain = 'VaultPass#349!';
    activeWs!.onmessage?.({
      data: JSON.stringify({
        topic: TOPIC_TOOL_STATE,
        payload: {
          kind: 'browser_autofill_req',
          req_id: 'af-349-1',
          proj_id: 15,
          expected_origin: 'https://portal.example.com',
          reply_method: 'tool.browser.autofill',
          fields: [{ selector: '', value_b64: Buffer.from(secretPlain, 'utf8').toString('base64') }],
        },
      }),
    });
    await new Promise((r) => setTimeout(r, 20));

    expect(seenSelectors).toEqual(['input[type="password"]']);
    expect(writtenValues).toEqual([secretPlain]);
    expect(wsSent).toHaveLength(2);
    const replyRaw = wsSent[1]!;
    expect(replyRaw).not.toContain(secretPlain);
    expect(replyRaw).not.toContain(Buffer.from(secretPlain, 'utf8').toString('base64'));
    expect(JSON.parse(replyRaw)).toMatchObject({
      method: 'tool.browser.autofill',
      flags: 4,
      params: { bridge_reply: true, req_id: 'af-349-1', ok: true, result: { filled: 1 } },
    });

    bridge.stop();
  });
});

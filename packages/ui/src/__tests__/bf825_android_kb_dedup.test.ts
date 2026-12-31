import { describe, expect, it } from 'vitest';

interface SentNativeMsg {
  id: string;
  method: string;
  params: Record<string, unknown>;
}

interface ShimSandbox {
  window: Record<string, unknown>;
  cssProps: Record<string, string>;
  dataset: Record<string, string>;
  sent: SentNativeMsg[];
  bfHost: {
    mediaPickAndUpload: (opts: Record<string, unknown>) => Promise<Record<string, unknown>>;
    nativeMicStart: (onChunk?: (c: unknown) => void, onError?: (e: unknown) => void) => Promise<Record<string, unknown>>;
    nativeMicStop: () => Promise<Record<string, unknown>>;
    onViewportMetrics: (cb: (m: Record<string, unknown>) => void) => () => void;
  };
  __bfHostViewportMetrics: (m: Record<string, unknown>) => void;
  __bfTabletSetKeyboardInset: (px: number) => void;
  __bfHostResolve: (id: string, ok: boolean, result?: unknown, error?: string) => void;
  __bfTabletNativeMicError: (err: unknown) => void;
  __bfHandleSystemBack: (source?: string) => { source: string; handled: boolean; layer: string };
}

async function readText(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

async function evalShim(opts: {
  platform: string;
  innerWidth?: number;
  innerHeight?: number;
}): Promise<ShimSandbox> {
  const vmModName = ['node', 'vm'].join(':');
  const vmMod = (await import(/* @vite-ignore */ vmModName)) as {
    runInNewContext: (code: string, ctx: Record<string, unknown>) => unknown;
  };
  const shimSrc = await readText('../../clients/mobile_shells/bridge/bf_mobile_host_shim.js');
  const cssProps: Record<string, string> = {};
  const dataset: Record<string, string> = {};
  const sent: SentNativeMsg[] = [];
  const listeners = new Map<string, Array<(ev: { defaultPrevented: boolean; preventDefault: () => void; detail: unknown }) => void>>();

  const postMessage = (raw: string): void => {
    sent.push(JSON.parse(raw) as SentNativeMsg);
  };

  const win: Record<string, unknown> = {
    innerWidth: opts.innerWidth ?? 390,
    innerHeight: opts.innerHeight ?? 840,
    __BF_MOBILE_BOOT__: {
      hostPlatform: opts.platform,
      formFactor: opts.platform === 'ipad' || opts.platform === 'android_tablet' ? 'tablet' : 'phone',
      sizeClass: opts.platform === 'ipad' || opts.platform === 'android_tablet' ? 'regular' : 'compact',
    },
    ...(opts.platform === 'android' || opts.platform === 'android_tablet'
      ? { BfTabletNative: { postMessage } }
      : { webkit: { messageHandlers: { bfTabletBridge: { postMessage } } } }),
    addEventListener: (type: string, cb: (ev: { defaultPrevented: boolean; preventDefault: () => void; detail: unknown }) => void) => {
      const list = listeners.get(type) ?? [];
      list.push(cb);
      listeners.set(type, list);
    },
    dispatchEvent: (ev: { type: string; defaultPrevented: boolean; preventDefault: () => void; detail: unknown }) => {
      for (const cb of listeners.get(ev.type) ?? []) cb(ev);
      return !ev.defaultPrevented;
    },
  };
  win.window = win;

  class MockCustomEvent {
    type: string;
    detail: unknown;
    cancelable: boolean;
    defaultPrevented = false;
    constructor(type: string, init?: { detail?: unknown; cancelable?: boolean }) {
      this.type = type;
      this.detail = init?.detail;
      this.cancelable = Boolean(init?.cancelable);
    }
    preventDefault(): void {
      if (this.cancelable) this.defaultPrevented = true;
    }
  }

  vmMod.runInNewContext(shimSrc, {
    window: win,
    globalThis: win,
    CustomEvent: MockCustomEvent,
    document: {
      documentElement: {
        style: { setProperty: (k: string, v: string) => { cssProps[k] = v; } },
        dataset,
        classList: { add: () => undefined, remove: () => undefined },
      },
      hidden: false,
    },
  });

  return {
    window: win,
    cssProps,
    dataset,
    sent,
    bfHost: win.bfHost as ShimSandbox['bfHost'],
    __bfHostViewportMetrics: win.__bfHostViewportMetrics as ShimSandbox['__bfHostViewportMetrics'],
    __bfTabletSetKeyboardInset: win.__bfTabletSetKeyboardInset as ShimSandbox['__bfTabletSetKeyboardInset'],
    __bfHostResolve: win.__bfHostResolve as ShimSandbox['__bfHostResolve'],
    __bfTabletNativeMicError: win.__bfTabletNativeMicError as ShimSandbox['__bfTabletNativeMicError'],
    __bfHandleSystemBack: win.__bfHandleSystemBack as ShimSandbox['__bfHandleSystemBack'],
  };
}

describe('BF-825 / BF-826 / BF-827 / BF-831: bf_mobile_host_shim Car 1A contracts', () => {
  it('BF-825: deduplicates Android adjustResize double-lift to 0px CSS inset while keeping data-kb-open=true', async () => {
    const sb = await evalShim({ platform: 'android', innerWidth: 390, innerHeight: 840 });
    sb.__bfHostViewportMetrics({ width: 390, height: 840, orientation: 'portrait', keyboardHeight: 0, safeAreaBottom: 24 });
    expect(sb.dataset.kbOpen).toBe('false');
    expect(sb.cssProps['--bf-kb-inset']).toBe('0px');

    // Android adjustResize shrinks window.innerHeight 840 -> 520 while native also reports kb=320
    sb.window.innerHeight = 520;
    const received: Record<string, unknown>[] = [];
    sb.bfHost.onViewportMetrics((m) => received.push(m));
    sb.__bfHostViewportMetrics({ width: 390, height: 840, orientation: 'portrait', keyboardHeight: 320, safeAreaBottom: 24 });

    expect(sb.cssProps['--bf-kb-inset']).toBe('0px');
    expect(sb.cssProps['--bf-kb-height']).toBe('0px');
    expect(sb.dataset.kbOpen).toBe('true');
    expect(received.at(-1)?.keyboardHeight).toBe(0);
    expect(received.at(-1)?.rawKeyboardHeight).toBe(320);

    // Dismiss IME -> restores clean resting state
    sb.window.innerHeight = 840;
    sb.__bfTabletSetKeyboardInset(0);
    expect(sb.dataset.kbOpen).toBe('false');
    expect(sb.cssProps['--bf-kb-inset']).toBe('0px');
  });

  it('BF-825: preserves full 1x CSS lift on Android adjustNothing, handles OEM partial shrink, and preserves iOS/iPad/OHOS 1x lift', async () => {
    // Android adjustNothing: innerHeight stays 840 -> effective CSS inset = 320px
    const androidNothing = await evalShim({ platform: 'android', innerWidth: 390, innerHeight: 840 });
    androidNothing.__bfHostViewportMetrics({ width: 390, height: 840, orientation: 'portrait', keyboardHeight: 0 });
    androidNothing.__bfHostViewportMetrics({ width: 390, height: 840, orientation: 'portrait', keyboardHeight: 320, imeResizeMode: 'css_inset' });
    expect(androidNothing.cssProps['--bf-kb-inset']).toBe('320px');
    expect(androidNothing.cssProps['--bf-kb-height']).toBe('320px');
    expect(androidNothing.dataset.kbOpen).toBe('true');

    // Android OEM partial shrink (840 -> 740, shrunk=100, rawKb=320 -> residual 220px)
    androidNothing.window.innerHeight = 740;
    androidNothing.__bfTabletSetKeyboardInset(320);
    expect(androidNothing.cssProps['--bf-kb-inset']).toBe('220px');
    expect(androidNothing.dataset.kbOpen).toBe('true');

    // iOS / iPad / HarmonyOS keep exact 1x lift (never deduped)
    for (const p of ['ios', 'ipad', 'harmonyos']) {
      const mobile = await evalShim({ platform: p, innerWidth: 390, innerHeight: 844 });
      mobile.__bfHostViewportMetrics({ width: 390, height: 844, orientation: 'portrait', keyboardHeight: 337 });
      expect(mobile.cssProps['--bf-kb-inset']).toBe('337px');
      expect(mobile.dataset.kbOpen).toBe('true');
    }
  });

  it('BF-901: Android/vivo adjustNothing ALWAYS short-circuits to rawKb even with stale larger baselineViewportH / status-bar delta', async () => {
    // Reproduce vivo OriginOS: displayMetrics height=915dp seeds baselineViewportH=915 while WebView innerHeight=590dp (delta=325 >= 40)
    const vivo = await evalShim({ platform: 'android', innerWidth: 412, innerHeight: 855 });
    vivo.__bfHostViewportMetrics({
      width: 412,
      height: 915,
      orientation: 'portrait',
      keyboardHeight: 0,
      safeAreaTop: 36,
      safeAreaBottom: 24,
      imeResizeMode: 'adjustNothing',
    });
    expect(vivo.cssProps['--bf-kb-inset']).toBe('0px');
    expect(vivo.cssProps['--bf-kb-height']).toBe('0px');
    expect(vivo.dataset.kbOpen).toBe('false');

    // Even when innerHeight is significantly smaller than baselineViewportH (status-bar delta or stale larger baseline), adjustNothing MUST NOT subtract down to 0px
    vivo.window.innerHeight = 590;
    const received: Record<string, unknown>[] = [];
    vivo.bfHost.onViewportMetrics((m) => received.push(m));
    vivo.__bfHostViewportMetrics({
      width: 412,
      height: 915,
      orientation: 'portrait',
      keyboardHeight: 301,
      safeAreaTop: 36,
      safeAreaBottom: 24,
      imeResizeMode: 'adjustNothing',
    });
    expect(vivo.cssProps['--bf-kb-inset']).toBe('301px');
    expect(vivo.cssProps['--bf-kb-height']).toBe('301px');
    expect(vivo.dataset.kbOpen).toBe('true');
    expect(received.at(-1)?.keyboardHeight).toBe(301);
    expect(received.at(-1)?.rawKeyboardHeight).toBe(301);

    // Follow-up __bfTabletSetKeyboardInset (e.g. 9-key <-> 26-key resize 301 -> 336 -> 280) preserves adjustNothing short-circuit
    vivo.__bfTabletSetKeyboardInset(336);
    expect(vivo.cssProps['--bf-kb-inset']).toBe('336px');
    expect(vivo.cssProps['--bf-kb-height']).toBe('336px');
    expect(vivo.dataset.kbOpen).toBe('true');

    vivo.__bfTabletSetKeyboardInset(280);
    expect(vivo.cssProps['--bf-kb-inset']).toBe('280px');
    expect(vivo.cssProps['--bf-kb-height']).toBe('280px');
    expect(vivo.dataset.kbOpen).toBe('true');

    // Dismiss IME cleanly returns to 0px and data-kb-open='false'
    vivo.__bfHostViewportMetrics({
      width: 412,
      height: 915,
      orientation: 'portrait',
      keyboardHeight: 0,
      safeAreaTop: 36,
      safeAreaBottom: 24,
      imeResizeMode: 'adjustNothing',
    });
    expect(vivo.cssProps['--bf-kb-inset']).toBe('0px');
    expect(vivo.cssProps['--bf-kb-height']).toBe('0px');
    expect(vivo.dataset.kbOpen).toBe('false');
  });

  it('BF-826/827/831: forwards inline_base64 without uploadUrl, guards micGen start/stop race & mic error, and dispatches __bfHandleSystemBack', async () => {
    const sb = await evalShim({ platform: 'ios', innerWidth: 390, innerHeight: 844 });

    // BF-826: inline_base64 strips uploadUrl and guarantees maxInlineBytes
    const pickP = sb.bfHost.mediaPickAndUpload({
      accept: 'image',
      uploadUrl: 'http://primary-a/file/upload',
      deliveryTarget: 'inline_base64',
    });
    const pickMsg = sb.sent.find((m) => m.method === 'media.pickAndUpload');
    expect(pickMsg?.params.deliveryTarget).toBe('inline_base64');
    expect(pickMsg?.params.maxInlineBytes).toBe(16 * 1024 * 1024);
    expect(pickMsg?.params.uploadUrl).toBeUndefined();
    sb.__bfHostResolve(pickMsg!.id, true, { ok: true, name: 'x.png', dataBase64: 'AQID' });
    expect((await pickP).ok).toBe(true);

    // BF-827: micGen race (stop before start resolves) triggers compensating mic.stop & error hook fires
    const micErrors: unknown[] = [];
    const startP = sb.bfHost.nativeMicStart(() => undefined, (e) => micErrors.push(e));
    sb.__bfTabletNativeMicError({ code: 'ROUTE_LOST', message: 'audio route interrupted' });
    expect(micErrors).toEqual([{ code: 'ROUTE_LOST', message: 'audio route interrupted' }]);
    const startMsg = sb.sent.find((m) => m.method === 'mic.start')!;
    const stopP = sb.bfHost.nativeMicStop();
    const stopMsg1 = sb.sent.find((m) => m.method === 'mic.stop')!;
    sb.__bfHostResolve(stopMsg1.id, true, { ok: true });
    await stopP;
    sb.__bfHostResolve(startMsg.id, true, { ok: true });
    expect(await startP).toEqual({ ok: false, error: 'mic_start_cancelled' });
    expect(sb.sent.filter((m) => m.method === 'mic.stop').length).toBeGreaterThanOrEqual(2);

    // BF-831: __bfHandleSystemBack root vs handled layer
    expect(sb.__bfHandleSystemBack('android_back')).toEqual({ source: 'android_back', handled: false, layer: '' });
    (sb.window.addEventListener as (t: string, cb: (ev: { preventDefault: () => void; detail: { layer: string } }) => void) => void)(
      'bf:phone-back',
      (ev) => {
        ev.preventDefault();
        ev.detail.layer = 'fullscreen_chat';
      },
    );
    expect(sb.__bfHandleSystemBack('android_back')).toEqual({
      source: 'android_back',
      handled: true,
      layer: 'fullscreen_chat',
    });
  });

  it('BF-825 CSS: suppresses --bf-safe-bottom under html[data-kb-open=true] in compact_chat.css & composer_bar.css', async () => {
    const compactCss = await readText('src/shells/compact/compact_chat.css');
    const composerCss = await readText('src/components/chat/composer_bar.css');
    expect(compactCss).toContain("html[data-kb-open='true'] .ph-composer-wrap");
    expect(composerCss).toContain("html[data-kb-open='true'] .bf-cp-wrap");
    expect(compactCss).toContain('max-height: 124px;');
    expect(compactCss).toContain('border-radius: 24px;');
  });
});

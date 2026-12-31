import { describe, expect, it } from 'vitest';

interface ViewportMetricsSnapshot {
  width: number;
  height: number;
  formFactor: string;
  sizeClass: string;
  orientation: string;
  posture: string;
  folded: boolean;
  safeAreaTop: number;
  safeAreaBottom: number;
  safeAreaLeft: number;
  safeAreaRight: number;
  keyboardHeight: number;
}

interface ShimSandbox {
  window: Record<string, unknown>;
  cssProps: Record<string, string>;
  bfHost: {
    onViewportMetrics: (cb: (m: ViewportMetricsSnapshot) => void) => () => void;
  };
  __bfHostViewportMetrics: (m: Record<string, unknown>) => void;
  __bfHostSetSafeArea: (insets: Record<string, unknown>) => void;
  __bfTabletSetKeyboardInset: (px: number) => void;
}

async function loadShimSource(): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync('../../clients/mobile_shells/bridge/bf_mobile_host_shim.js', 'utf-8');
}

async function evalShim(opts?: {
  innerWidth?: number;
  innerHeight?: number;
  boot?: Record<string, unknown>;
  initialViewportMetrics?: Record<string, unknown>;
}): Promise<ShimSandbox> {
  const vmModName = ['node', 'vm'].join(':');
  const vmMod = (await import(/* @vite-ignore */ vmModName)) as {
    runInNewContext: (code: string, ctx: Record<string, unknown>) => unknown;
  };
  const shimSrc = await loadShimSource();
  const cssProps: Record<string, string> = {};
  const dataset: Record<string, string> = {};
  const win: Record<string, unknown> = {
    innerWidth: opts?.innerWidth ?? 820,
    innerHeight: opts?.innerHeight ?? 1180,
    dispatchEvent: () => true,
    ...(opts?.boot ? { __BF_MOBILE_BOOT__: opts.boot } : {}),
    ...(opts?.initialViewportMetrics ? { __bfInitialViewportMetrics: opts.initialViewportMetrics } : {}),
  };
  win.window = win;
  const ctx: Record<string, unknown> = {
    window: win,
    globalThis: win,
    document: {
      documentElement: {
        style: {
          setProperty: (k: string, v: string) => {
            cssProps[k] = v;
          },
        },
        dataset,
        classList: { add: () => undefined, remove: () => undefined },
      },
      hidden: false,
    },
    CustomEvent: class MockCustomEvent {
      type: string;
      detail: unknown;
      constructor(type: string, init?: { detail?: unknown }) {
        this.type = type;
        this.detail = init?.detail;
      }
    },
  };
  vmMod.runInNewContext(shimSrc, ctx);
  return {
    window: win,
    cssProps,
    bfHost: win.bfHost as ShimSandbox['bfHost'],
    __bfHostViewportMetrics: win.__bfHostViewportMetrics as ShimSandbox['__bfHostViewportMetrics'],
    __bfHostSetSafeArea: win.__bfHostSetSafeArea as ShimSandbox['__bfHostSetSafeArea'],
    __bfTabletSetKeyboardInset: win.__bfTabletSetKeyboardInset as ShimSandbox['__bfTabletSetKeyboardInset'],
  };
}

describe('BF-41575: bf_mobile_host_shim viewport/safe-area replay for late onViewportMetrics subscribers', () => {
  it('synchronously replays cached __bfHostViewportMetrics to late onViewportMetrics subscribers and isolates copies', async () => {
    const sb = await evalShim({
      innerWidth: 820,
      innerHeight: 1180,
      boot: { hostPlatform: 'ipad', formFactor: 'tablet', sizeClass: 'regular' },
    });

    // Native didFinish pushes viewport metrics BEFORE Svelte App.svelte mounts and subscribes
    sb.__bfHostViewportMetrics({
      width: 820,
      height: 1180,
      formFactor: 'tablet',
      sizeClass: 'regular',
      orientation: 'portrait',
      safeAreaTop: 24,
      safeAreaBottom: 20,
      safeAreaLeft: 0,
      safeAreaRight: 0,
      keyboardHeight: 0,
    });

    const received: ViewportMetricsSnapshot[] = [];
    const unsub = sb.bfHost.onViewportMetrics((m) => {
      received.push(m);
      // Mutate delivered object to verify cached snapshot stays uncorrupted
      m.safeAreaTop = 999;
    });

    expect(received).toHaveLength(1);
    expect(received[0]).toMatchObject({
      width: 820,
      height: 1180,
      formFactor: 'tablet',
      sizeClass: 'regular',
      orientation: 'portrait',
      safeAreaBottom: 20,
    });

    // Second late subscriber still receives uncorrupted safeAreaTop=24
    const second: ViewportMetricsSnapshot[] = [];
    sb.bfHost.onViewportMetrics((m) => second.push(m));
    expect(second).toHaveLength(1);
    expect(second[0]?.safeAreaTop).toBe(24);
    expect(second[0]?.safeAreaBottom).toBe(20);

    // Unsubscribing stops subsequent pushes
    unsub();
    sb.__bfHostViewportMetrics({ width: 1180, height: 820, safeAreaTop: 24, safeAreaBottom: 20 });
    expect(received).toHaveLength(1);
    expect(second).toHaveLength(2);
    expect(second[1]?.orientation).toBe('landscape');
  });

  it('replays __bfInitialViewportMetrics seeded at documentStart before shim eval', async () => {
    const sb = await evalShim({
      innerWidth: 402,
      innerHeight: 874,
      initialViewportMetrics: {
        width: 402,
        height: 874,
        formFactor: 'phone',
        sizeClass: 'compact',
        orientation: 'portrait',
        safeAreaTop: 62,
        safeAreaBottom: 34,
        safeAreaLeft: 0,
        safeAreaRight: 0,
        keyboardHeight: 0,
      },
    });

    expect(sb.cssProps['--bf-safe-top']).toBe('62px');
    expect(sb.cssProps['--bf-safe-bottom']).toBe('34px');

    const received: ViewportMetricsSnapshot[] = [];
    sb.bfHost.onViewportMetrics((m) => received.push(m));
    expect(received).toHaveLength(1);
    expect(received[0]).toMatchObject({
      width: 402,
      height: 874,
      formFactor: 'phone',
      sizeClass: 'compact',
      safeAreaTop: 62,
      safeAreaBottom: 34,
    });
  });

  it('synthesizes/merges cached metrics when __bfHostSetSafeArea fires before or after onViewportMetrics', async () => {
    const sb = await evalShim({
      innerWidth: 820,
      innerHeight: 1180,
      boot: { hostPlatform: 'ipad', formFactor: 'tablet', sizeClass: 'regular' },
    });

    sb.__bfHostSetSafeArea({ top: 24, bottom: 20, left: 0, right: 0 });
    expect(sb.cssProps['--bf-safe-top']).toBe('24px');
    expect(sb.cssProps['--bf-safe-bottom']).toBe('20px');

    const received: ViewportMetricsSnapshot[] = [];
    sb.bfHost.onViewportMetrics((m) => received.push(m));
    expect(received).toHaveLength(1);
    expect(received[0]).toMatchObject({
      width: 820,
      height: 1180,
      formFactor: 'tablet',
      sizeClass: 'regular',
      orientation: 'portrait',
      safeAreaTop: 24,
      safeAreaBottom: 20,
      safeAreaLeft: 0,
      safeAreaRight: 0,
    });

    // Updating safe area while subscribed preserves width/height and emits updated insets
    sb.__bfHostSetSafeArea({ top: 59, bottom: 34, left: 0, right: 0 });
    expect(received).toHaveLength(2);
    expect(received[1]).toMatchObject({
      width: 820,
      height: 1180,
      safeAreaTop: 59,
      safeAreaBottom: 34,
    });
  });

  it('keeps canonical bf_mobile_host_shim.js <= 800 lines and handles non-function subscriber safely', async () => {
    const src = await loadShimSource();
    expect(src.split('\n').length).toBeLessThanOrEqual(800);
    const sb = await evalShim();
    sb.__bfHostViewportMetrics({ width: 820, height: 1180, safeAreaTop: 24, safeAreaBottom: 20 });
    const unsub = (sb.bfHost.onViewportMetrics as unknown as (cb: unknown) => () => void)(null);
    expect(() => unsub()).not.toThrow();
  });

  it('applies three_pane safe-area CSS (app.css + title-bar.css + tokens.css) across all 5 mobile/tablet host platforms', async () => {
    const fsModName = ['node', 'fs'].join(':');
    const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
      readFileSync: (p: string, enc: 'utf-8') => string;
    };
    const platforms = ['ipad', 'android_tablet', 'ios', 'android', 'harmonyos'] as const;
    const appCss = fsMod.readFileSync('src/styles/app.css', 'utf-8');
    const tbCss = fsMod.readFileSync('src/components/common/title_bar.css', 'utf-8');
    const tokensCss = fsMod.readFileSync('src/styles/tokens.css', 'utf-8');

    for (const p of platforms) {
      expect(appCss).toContain(`html[data-host-platform='${p}'] .bf-app`);
      expect(appCss).toContain(`html[data-host-platform='${p}'] .bf-workspace`);
      expect(tbCss).toContain(`html[data-host-platform='${p}'] .bf-tb`);
      expect(tbCss).toContain(`html[data-host-platform='${p}'] .bf-tb-ctr`);
      expect(tokensCss).toContain(`html[data-host-platform='${p}'][data-theme='light']`);
    }
    expect(appCss).toContain('var(--bf-safe-bottom, 0px)');
    expect(appCss).toContain('var(--bf-safe-left, 0px)');
    expect(appCss).toContain('var(--bf-safe-right, 0px)');
    expect(appCss).toContain('var(--bf-kb-inset, 0px)');
    expect(tbCss).toContain('var(--bf-safe-top, 0px)');
  });
});

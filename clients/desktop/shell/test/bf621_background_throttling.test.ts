import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import vm from 'node:vm';
import { describe, expect, it } from 'vitest';
import { createSecureWebPreferences } from '../common/index.js';
import { buildWinWindowOptions } from '../plat/win/window_win.js';

describe('ANOM-13 / BF-621 & RC4 §3.3: Electron webPreferences backgroundThrottling & powerMonitor visibility', () => {
  it('enables backgroundThrottling=true on createSecureWebPreferences and Windows window options', () => {
    const base = createSecureWebPreferences();
    expect(base.backgroundThrottling).toBe(true);
    expect(base.contextIsolation).toBe(true);
    expect(base.sandbox).toBe(true);
    expect(base.nodeIntegration).toBe(false);

    const winOpts = buildWinWindowOptions('light', '/preload.js');
    expect(winOpts.webPreferences.backgroundThrottling).toBe(true);
  });

  it('RC4 §3.3: forwards powerMonitor lock-screen/suspend/unlock-screen/resume to shipped preload-entry.cjs bf:power-visibility', () => {
    const entrySrc = readFileSync(resolve(__dirname, '../common/electron-entry.ts'), 'utf8');
    const preloadSrc = readFileSync(resolve(__dirname, '../common/preload.ts'), 'utf8');
    const cjsPreloadSrc = readFileSync(resolve(__dirname, '../common/preload-entry.cjs'), 'utf8');
    for (const ev of ['lock-screen', 'suspend', 'unlock-screen', 'resume']) {
      expect(entrySrc).toContain(ev);
    }
    expect(entrySrc).toContain('bf:power-visibility');
    expect(preloadSrc).toContain('onPowerVisibility');
    expect(preloadSrc).toContain('bf:power-visibility');
    expect(cjsPreloadSrc).toContain('onPowerVisibility');
    expect(cjsPreloadSrc).toContain('bf:power-visibility');

    // Execute shipped CJS preload with mocked electron bridge and verify live channel wiring + cleanup
    const listeners = new Map<string, Set<(...args: unknown[]) => void>>();
    let exposedName = '';
    let exposedApi: Record<string, unknown> | null = null;
    const mockElectron = {
      contextBridge: {
        exposeInMainWorld(name: string, api: Record<string, unknown>) {
          exposedName = name;
          exposedApi = api;
        },
      },
      ipcRenderer: {
        sendSync(ch: string) {
          if (ch === 'bf:host-meta-sync') {
            return {
              isMainWindow: true,
              windowChromeStyle: 'linux',
              apiBaseUrl: 'http://127.0.0.1:43972',
              wsUrl: 'ws://127.0.0.1:43971',
              authToken: 'tok',
            };
          }
          return [];
        },
        invoke: async () => undefined,
        on(ch: string, fn: (...args: unknown[]) => void) {
          if (!listeners.has(ch)) listeners.set(ch, new Set());
          listeners.get(ch)!.add(fn);
        },
        removeListener(ch: string, fn: (...args: unknown[]) => void) {
          listeners.get(ch)?.delete(fn);
        },
      },
      webUtils: { getPathForFile: () => '' },
    };

    const runner = vm.runInNewContext(`(function(require) { ${cjsPreloadSrc}\n })`, {});
    runner((id: string) => {
      if (id === 'electron') return mockElectron;
      throw new Error(`unexpected require(${id})`);
    });

    expect(exposedName).toBe('bfHost');
    expect(exposedApi).toBeTruthy();
    const onPowerVisibility = exposedApi!.onPowerVisibility as (
      cb: (hidden: boolean) => void,
    ) => () => void;
    expect(typeof onPowerVisibility).toBe('function');

    const received: boolean[] = [];
    const unsub = onPowerVisibility((hidden) => received.push(hidden));
    const emit = (payload: unknown) => {
      for (const fn of listeners.get('bf:power-visibility') ?? []) fn({}, payload);
    };
    emit({ hidden: true });
    emit({ hidden: false });
    expect(received).toEqual([true, false]);

    unsub();
    expect(listeners.get('bf:power-visibility')?.size ?? 0).toBe(0);
    emit({ hidden: true });
    expect(received).toEqual([true, false]);
  });
});

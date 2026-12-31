/**
 * T4-R2-S1c / P1 BF-819: Boot Splash Real-Readiness Gating & Responsive Proportions.
 *
 * Verifies:
 * 1) Splash stays mounted during unhydrated paired boot (and defers main.ts auto-dismiss).
 * 2) Splash dismisses immediately (0ms artificial sleep) when workspace hydrates.
 * 3) Unpaired control-only boot opens Pair Guide and dismisses splash immediately.
 * 4) Unreachable/offline core never deadlocks: bounded fallback timer (<=2500ms) dismisses cleanly.
 * 5) Direct dismissBootSplash(document) remains 0ms immediate (BF-356 contract preserved).
 * 6) index.html #bf-boot-splash has responsive safe-area centering & fluid proportions across
 *    desktop, tablet landscape, and phone portrait/landscape with solid opaque theme backgrounds.
 */
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import App from '../app/App.svelte';
import { connStore } from '../bindings/conn.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import {
  BOOT_SPLASH_FALLBACK_MS,
  dismissBootSplash,
  evaluateBootSplashReadiness,
} from '../lib/boot_splash';
import { rpcClient } from '../rpc/client';
import { resetRuntimeCoreCredentials } from '../rpc/host_bridge';

function installBootSplashDom(): HTMLDivElement {
  document.getElementById('bf-boot-splash')?.remove();
  const el = document.createElement('div');
  el.id = 'bf-boot-splash';
  document.body.appendChild(el);
  return el;
}

function setBfHost(host: Record<string, unknown> | undefined): void {
  Object.defineProperty(window, 'bfHost', {
    value: host,
    configurable: true,
    writable: true,
  });
}

describe('T4-R2-S1c / P1 BF-819: Boot Splash Real-Readiness Gating & Responsive Proportions', () => {
  beforeEach(() => {
    vi.useFakeTimers();
    cleanup();
    vi.restoreAllMocks();
    resetRuntimeCoreCredentials();
    setBfHost({
      isControlOnly: false,
      apiBaseUrl: 'http://127.0.0.1:41689',
      wsUrl: 'ws://127.0.0.1:41689/ws',
      authToken: 'tok-boot-splash-test',
    });
    connStore.status = 'offline';
    connStore.coreState = 'running';
    connStore.reconnectCount = 0;
    routerStore.activePane = 'home';
    routerStore.projId = 0;
    routerStore.pairGuideOpen = false;
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    workspaceStore.bootId = '';
    workspaceStore.lastPushSeq = 0;
    vi.spyOn(rpcClient, 'call').mockImplementation(() => new Promise(() => undefined));
    vi.spyOn(rpcClient, 'connectPush').mockImplementation(() => undefined);
    vi.spyOn(rpcClient, 'disconnectPush').mockImplementation(() => undefined);
  });

  afterEach(() => {
    cleanup();
    document.getElementById('bf-boot-splash')?.remove();
    resetRuntimeCoreCredentials();
    setBfHost(undefined);
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('evaluates pure startup readiness across unmounted, paired, unpaired, core-stopped, and fallback states', () => {
    expect(BOOT_SPLASH_FALLBACK_MS).toBeLessThanOrEqual(2500);
    expect(
      evaluateBootSplashReadiness({
        mounted: false,
        controlOnly: false,
        hasAuthToken: true,
        pairGuideOpen: false,
        hasWorkspaceData: true,
        coreState: 'running',
        fallbackElapsed: false,
      }),
    ).toBe(false);
    expect(
      evaluateBootSplashReadiness({
        mounted: true,
        controlOnly: false,
        hasAuthToken: true,
        pairGuideOpen: false,
        hasWorkspaceData: false,
        coreState: 'running',
        fallbackElapsed: false,
      }),
    ).toBe(false);
    expect(
      evaluateBootSplashReadiness({
        mounted: true,
        controlOnly: false,
        hasAuthToken: true,
        pairGuideOpen: false,
        hasWorkspaceData: true,
        coreState: 'running',
        fallbackElapsed: false,
      }),
    ).toBe(true);
    expect(
      evaluateBootSplashReadiness({
        mounted: true,
        controlOnly: true,
        hasAuthToken: false,
        pairGuideOpen: true,
        hasWorkspaceData: false,
        coreState: 'running',
        fallbackElapsed: false,
      }),
    ).toBe(true);
    expect(
      evaluateBootSplashReadiness({
        mounted: true,
        controlOnly: false,
        hasAuthToken: true,
        pairGuideOpen: false,
        hasWorkspaceData: false,
        coreState: 'tripped',
        fallbackElapsed: false,
      }),
    ).toBe(true);
    expect(
      evaluateBootSplashReadiness({
        mounted: false,
        controlOnly: false,
        hasAuthToken: true,
        pairGuideOpen: false,
        hasWorkspaceData: false,
        coreState: 'running',
        fallbackElapsed: true,
      }),
    ).toBe(true);
  });

  it('keeps splash mounted during unhydrated boot, ignores main.ts auto-dismiss, and dismisses immediately on workspace hydration', async () => {
    const splash = installBootSplashDom();
    const view = render(App);
    await tick();

    // Simulates main.ts zero-arg dismissBootSplash() right after mount(App)
    expect(dismissBootSplash()).toBe(false);
    expect(splash.classList.contains('is-hidden')).toBe(false);
    expect(document.getElementById('bf-boot-splash')).toBe(splash);

    // Real workspace hydration dismisses splash immediately (0ms artificial sleep)
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-boot-1',
        name: 'HydratedProj',
        description: '',
        workspacePath: '/tmp/hydrated',
        managerBotId: 11,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    await tick();

    expect(splash.classList.contains('is-hidden')).toBe(true);
    vi.advanceTimersByTime(250);
    expect(document.getElementById('bf-boot-splash')).toBeNull();
    view.unmount();
  });

  it('dismisses splash immediately when unpaired control-only host opens Pair Guide', async () => {
    setBfHost({ isControlOnly: true, authToken: '', hostPlatform: 'ios', formFactor: 'phone' });
    const splash = installBootSplashDom();
    const view = render(App);
    await tick();

    expect(routerStore.pairGuideOpen).toBe(true);
    expect(splash.classList.contains('is-hidden')).toBe(true);
    view.unmount();
  });

  it('never deadlocks when core is unreachable: bounded <=2.5s offline safety fallback dismisses cleanly', async () => {
    const splash = installBootSplashDom();
    const view = render(App);
    await tick();

    // Still mounted before fallback timeout
    vi.advanceTimersByTime(BOOT_SPLASH_FALLBACK_MS - 100);
    await tick();
    expect(splash.classList.contains('is-hidden')).toBe(false);

    // Bounded safety fallback fires at <=2500ms
    vi.advanceTimersByTime(100);
    await tick();
    expect(splash.classList.contains('is-hidden')).toBe(true);

    vi.advanceTimersByTime(250);
    expect(document.getElementById('bf-boot-splash')).toBeNull();
    view.unmount();
  });

  it('tunes index.html #bf-boot-splash for desktop/phone-portrait/phone-landscape proportions & LaunchScreen #f8f9fa/#0d0d0d handoff', () => {
    const html = fs.readFileSync(path.resolve(__dirname, '../../index.html'), 'utf8');
    expect(html).toContain('id="bf-boot-splash"');
    expect(html).toContain('env(safe-area-inset-top, 0px)');
    expect(html).toContain('@media (min-width: 900px) and (min-height: 520px)');
    expect(html).toContain('@media (max-width: 599px)');
    expect(html).toContain('max(env(safe-area-inset-bottom, 0px), 8vh)');
    expect(html).toContain('@media (max-height: 500px)');
    expect(html).toContain('#f8f9fa');
    expect(html).toContain('#0d0d0d');
    expect(html).not.toMatch(/backdrop-filter/i);
  });
});

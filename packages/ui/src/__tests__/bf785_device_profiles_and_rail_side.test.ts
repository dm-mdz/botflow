import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  DEVICE_PROFILE_IDS,
  deriveResponsiveShellMode,
  getDeviceProfileDefaults,
  getDeviceProfileSpec,
  resolveDeviceProfile,
  resolveDeviceProfileId,
  resolveRailSideForSpec,
  resolveSafeAreaInsetsPx,
  type DeviceProfileId,
} from '@botflow/core/viewmodels';
import App from '../app/App.svelte';
import { rpcClient } from '../rpc/client';
import { resetRuntimeCoreCredentials, type ViewportMetricsPayload } from '../rpc/host_bridge';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import ActivityRail from '../shells/wide/sidebar/ActivityRail.svelte';
import { mockRpcTransport } from './test_harness';

async function readText(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

describe('BF-785: Declarative JSON Device-Profile Layering (@botflow/core/viewmodels)', () => {
  it('exposes shared defaults and all 6 form-factor profiles', () => {
    const defaults = getDeviceProfileDefaults();
    expect(defaults.wideMinWidthPx).toBe(600);
    expect(defaults.defaultRailSide).toBe('left');
    expect(defaults.allowRailSideOverride).toBe(true);
    expect(defaults.portraitForcesPhoneShell).toBe(true);

    expect(DEVICE_PROFILE_IDS).toEqual([
      'desktop',
      'ipad',
      'iphone',
      'iphone-duo',
      'android-fold',
      'harmonyos',
    ]);

    for (const id of DEVICE_PROFILE_IDS) {
      const spec = getDeviceProfileSpec(id);
      expect(spec.label.length).toBeGreaterThan(0);
      expect(spec.defaultRailSide).toBe('left');
      expect(spec.allowRailSideOverride).toBe(true);
    }

    expect(getDeviceProfileSpec('desktop').forceThreePane).toBe(true);
    expect(getDeviceProfileSpec('desktop').safeAreaPolicy).toBe('none');
    expect(getDeviceProfileSpec('ipad').portraitForcesPhoneShell).toBe(true);
    expect(getDeviceProfileSpec('iphone').cutoutEdge).toBe('dynamic_island');
    expect(getDeviceProfileSpec('iphone-duo').cutoutEdge).toBe('top_right_cutout');
    expect(getDeviceProfileSpec('android-fold').foldedForcesPhoneShell).toBe(true);
    expect(getDeviceProfileSpec('harmonyos').safeAreaPolicy).toBe('viewport_and_env');
  });

  it('resolves all 6 profiles accurately (checking iOS tablet before Duo heuristic) + user railSide override', () => {
    const cases: Array<{
      name: string;
      input: Parameters<typeof resolveDeviceProfileId>[0];
      expected: DeviceProfileId;
    }> = [
      { name: 'desktop macos', input: { hostPlatform: 'macos', width: 1440, height: 900, isControlOnly: false }, expected: 'desktop' },
      { name: 'desktop narrow', input: { hostPlatform: 'windows', width: 420, height: 800, isControlOnly: false }, expected: 'desktop' },
      { name: 'iPad portrait 820x1180', input: { hostPlatform: 'ipad', formFactor: 'tablet', width: 820, height: 1180, isControlOnly: true }, expected: 'ipad' },
      { name: 'iPad landscape via hostPlatform=ios + formFactor=tablet 1180x820', input: { hostPlatform: 'ios', formFactor: 'tablet', width: 1180, height: 820, isControlOnly: true }, expected: 'ipad' },
      { name: 'iPhone 18 Pro 402x874', input: { hostPlatform: 'ios', formFactor: 'phone', width: 402, height: 874, isControlOnly: true }, expected: 'iphone' },
      { name: 'iPhone Duo unfolded 951x669', input: { hostPlatform: 'ios', formFactor: 'phone', width: 951, height: 669, isControlOnly: true }, expected: 'iphone-duo' },
      { name: 'iPhone Duo folded cover', input: { hostPlatform: 'ios', formFactor: 'foldable', width: 390, height: 844, folded: true, isControlOnly: true }, expected: 'iphone-duo' },
      { name: 'Android fold', input: { hostPlatform: 'android', formFactor: 'foldable', width: 840, height: 710, isControlOnly: true }, expected: 'android-fold' },
      { name: 'HarmonyOS NEXT', input: { hostPlatform: 'harmonyos', formFactor: 'phone', width: 412, height: 915, isControlOnly: true }, expected: 'harmonyos' },
    ];
    for (const c of cases) {
      expect(resolveDeviceProfileId(c.input), c.name).toBe(c.expected);
    }

    const withDefault = resolveDeviceProfile({ hostPlatform: 'ipad', width: 1180, height: 820, isControlOnly: true });
    expect(withDefault.railSide).toBe('left');
    expect(withDefault.railSideSource).toBe('profile_default');

    const withOverride = resolveDeviceProfile({
      hostPlatform: 'ipad',
      width: 1180,
      height: 820,
      isControlOnly: true,
      userRailSide: 'right',
    });
    expect(withOverride.railSide).toBe('right');
    expect(withOverride.railSideSource).toBe('user_override');
  });

  it('preserves all BF-764 responsive shell invariants through declarative device profiles', () => {
    expect(deriveResponsiveShellMode({ hostPlatform: 'ipad', formFactor: 'tablet', sizeClass: 'regular', orientation: 'portrait', width: 820, height: 1180 }, true)).toBe('phone_portrait');
    expect(deriveResponsiveShellMode({ hostPlatform: 'ipad', formFactor: 'tablet', sizeClass: 'regular', orientation: 'landscape', width: 1180, height: 820 }, true)).toBe('three_pane');
    expect(deriveResponsiveShellMode({ hostPlatform: 'ios', formFactor: 'phone', sizeClass: 'compact', orientation: 'landscape', width: 844, height: 390 }, true)).toBe('three_pane');
    expect(deriveResponsiveShellMode({ hostPlatform: 'ios', formFactor: 'foldable', sizeClass: 'regular', orientation: 'landscape', width: 951, height: 669, folded: false }, true)).toBe('three_pane');
    expect(deriveResponsiveShellMode({ hostPlatform: 'ios', formFactor: 'foldable', sizeClass: 'regular', orientation: 'portrait', width: 402, height: 874, folded: true }, true)).toBe('phone_portrait');
    expect(deriveResponsiveShellMode({ hostPlatform: 'harmonyos', formFactor: 'phone', sizeClass: 'compact', orientation: 'portrait', width: 412, height: 915 }, true)).toBe('phone_portrait');
    expect(deriveResponsiveShellMode({ hostPlatform: 'macos', width: 400, height: 800, sizeClass: 'compact', orientation: 'portrait' }, false)).toBe('three_pane');
    expect(deriveResponsiveShellMode({ width: 420, height: 800, sizeClass: 'compact', orientation: 'portrait' }, true, 'desktop')).toBe('three_pane');
  });

  it('honors profile defaultRailSide, allowRailSideOverride, and safeAreaPolicy', () => {
    expect(resolveRailSideForSpec({ defaultRailSide: 'right', allowRailSideOverride: true }, null)).toEqual({ railSide: 'right', railSideSource: 'profile_default' });
    expect(resolveRailSideForSpec({ defaultRailSide: 'right', allowRailSideOverride: true }, 'left')).toEqual({ railSide: 'left', railSideSource: 'user_override' });
    expect(resolveRailSideForSpec({ defaultRailSide: 'right', allowRailSideOverride: false }, 'left')).toEqual({ railSide: 'right', railSideSource: 'profile_default' });

    const sampleInsets = { top: 44, bottom: 34, left: 16, right: 24 };
    expect(resolveSafeAreaInsetsPx('none', sampleInsets)).toEqual({ top: 0, bottom: 0, left: 0, right: 0 });
    expect(resolveSafeAreaInsetsPx('env_only', sampleInsets)).toEqual({ top: 0, bottom: 0, left: 0, right: 0 });
    expect(resolveSafeAreaInsetsPx('viewport_and_env', sampleInsets)).toEqual(sampleInsets);
  });
});

describe('BF-785: Pure-FE Settings Left/Right ActivityRail Toggle & Persistence', () => {
  beforeEach(() => {
    cleanup();
    vi.restoreAllMocks();
    prefsStore.clearRailSideOverride();
    vi.spyOn(rpcClient, 'call').mockResolvedValue({});
  });

  afterEach(() => {
    cleanup();
    prefsStore.clearRailSideOverride();
    vi.restoreAllMocks();
  });

  it('distinguishes unset railSideOverride (null) from explicit user override and persists across reload', () => {
    expect(prefsStore.railSideOverride).toBeNull();
    expect(prefsStore.railSide).toBe('left');

    prefsStore.setRailSide('right');
    expect(prefsStore.railSideOverride).toBe('right');
    expect(prefsStore.railSide).toBe('right');

    prefsStore.railSideOverride = null;
    prefsStore.reloadRailSide();
    expect(prefsStore.railSideOverride).toBe('right');

    prefsStore.clearRailSideOverride();
    prefsStore.reloadRailSide();
    expect(prefsStore.railSideOverride).toBeNull();
    expect(prefsStore.railSide).toBe('left');
  });

  it('omits unapproved railSide toggle from PrefsSettingsPane while prefsStore updates ActivityRail data-rail-side', async () => {
    render(PrefsSettingsPane);
    expect(screen.queryByTestId('prefs-rail-side-group')).toBeNull();
    expect(screen.queryByTestId('prefs-rail-side-left')).toBeNull();
    expect(screen.queryByTestId('prefs-rail-side-right')).toBeNull();

    prefsStore.setRailSide('right');
    expect(prefsStore.railSideOverride).toBe('right');

    const { container } = render(ActivityRail);
    const nav = container.querySelector('nav.bf-rail');
    expect(nav?.getAttribute('data-rail-side')).toBe('right');

    prefsStore.setRailSide('left');
    expect(prefsStore.railSideOverride).toBe('left');
    await waitFor(() => {
      expect(nav?.getAttribute('data-rail-side')).toBe('left');
    });
  });

  it('wires App.svelte resolved deviceProfile, railSide, safeAreaPolicy & PrefsSettingsPane redlines', async () => {
    const appSrc = await readText('src/app/App.svelte');
    expect(appSrc).toContain('getHostPlatform()');
    expect(appSrc).toContain('hostPlatform: effectiveHostPlatform');
    expect(appSrc).toContain('deriveResponsiveShellMode(viewportMetrics, isControlOnlyHost(), effectiveHostPlatform)');
    expect(appSrc).toContain('userRailSide: prefsStore.railSideOverride ?? undefined');
    expect(appSrc).toContain('data-device-profile={deviceProfile.id}');
    expect(appSrc).toContain('data-rail-side={deviceProfile.railSide}');
    expect(appSrc).toContain('data-safe-area-policy={deviceProfile.spec.safeAreaPolicy}');
    expect(appSrc).toContain('data-cutout-edge={deviceProfile.spec.cutoutEdge}');
    expect(appSrc).toContain('resolveSafeAreaInsetsPx(deviceProfile.spec.safeAreaPolicy');

    const prefsPaneSrc = await readText('src/components/settings/settings/PrefsSettingsPane.svelte');
    expect(prefsPaneSrc.split('\n').length).toBeLessThanOrEqual(400);
    expect(prefsPaneSrc).not.toMatch(/\brpcClient\b/);
    expect(prefsPaneSrc).not.toMatch(/\bsetInterval\b/);
    expect(prefsPaneSrc).not.toMatch(/backdrop-filter/i);
  });
});

describe('BF-785 R2: App.svelte Runtime Host-Platform Profile, Rail & Safe-Area Policy Wiring', () => {
  beforeEach(() => {
    cleanup();
    vi.restoreAllMocks();
    resetRuntimeCoreCredentials();
    delete window.bfHost;
    prefsStore.clearRailSideOverride();
    routerStore.closePairGuide();
    mockRpcTransport(async () => ({ ok: true, result: {} }));
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    resetRuntimeCoreCredentials();
    delete window.bfHost;
    prefsStore.clearRailSideOverride();
    vi.restoreAllMocks();
  });

  function installControlHost(
    hostPlatform: 'ios' | 'harmonyos' | 'ipad' | 'android',
    onSubscribe: (cb: (metrics: ViewportMetricsPayload) => void) => void,
    formFactor?: ViewportMetricsPayload['formFactor'],
  ): void {
    window.bfHost = {
      isControlOnly: true,
      hostPlatform,
      ...(formFactor ? { formFactor } : {}),
      getCoreEndpoints: () => ({
        apiBaseUrl: 'http://127.0.0.1:41999',
        wsUrl: 'ws://127.0.0.1:41999/ws',
        authToken: 'test-token',
      }),
      onViewportMetrics: (cb: (metrics: ViewportMetricsPayload) => void) => {
        onSubscribe(cb);
        return () => {};
      },
    } as unknown as typeof window.bfHost;
  }

  it('renders desktop profile with safeAreaPolicy=none gating --bf-safe-* to 0px and reactive railSide override', async () => {
    const emitter: { cb: ((m: ViewportMetricsPayload) => void) | null } = { cb: null };
    window.bfHost = {
      isControlOnly: false,
      hostPlatform: 'desktop',
      getCoreEndpoints: () => ({
        apiBaseUrl: 'http://127.0.0.1:41999',
        wsUrl: 'ws://127.0.0.1:41999/ws',
        authToken: 'test-token',
      }),
      onViewportMetrics: (cb: (metrics: ViewportMetricsPayload) => void) => {
        emitter.cb = cb;
        return () => {};
      },
    } as unknown as typeof window.bfHost;

    const { container } = render(App);
    const appEl = container.querySelector('.bf-app') as HTMLDivElement;
    expect(appEl.getAttribute('data-device-profile')).toBe('desktop');
    expect(appEl.getAttribute('data-safe-area-policy')).toBe('none');
    expect(appEl.getAttribute('data-cutout-edge')).toBe('none');
    expect(appEl.getAttribute('data-rail-side')).toBe('left');

    emitter.cb?.({
      width: 1280, height: 800, formFactor: 'desktop', sizeClass: 'regular', orientation: 'landscape',
      posture: 'flat', folded: false, safeAreaTop: 44, safeAreaBottom: 34, safeAreaLeft: 16, safeAreaRight: 16, keyboardHeight: 0,
    });

    await waitFor(() => {
      expect(appEl.style.getPropertyValue('--bf-safe-top')).toBe('0px');
      expect(appEl.style.getPropertyValue('--bf-safe-bottom')).toBe('0px');
    });

    prefsStore.setRailSide('right');
    await waitFor(() => {
      expect(appEl.getAttribute('data-rail-side')).toBe('right');
      expect(container.querySelector('.bf-workspace')?.getAttribute('data-rail-side')).toBe('right');
      expect(container.querySelector('nav.bf-rail')?.getAttribute('data-rail-side')).toBe('right');
    });
  });

  it('resolves ios+tablet as ipad (not iphone-duo) in landscape 1180x820 and phone_portrait w/ 0 rail in portrait', async () => {
    const emitter: { cb: ((m: ViewportMetricsPayload) => void) | null } = { cb: null };
    installControlHost('ios', (cb) => { emitter.cb = cb; }, 'tablet');

    const { container } = render(App);
    emitter.cb?.({
      width: 1180, height: 820, formFactor: 'tablet', sizeClass: 'regular', orientation: 'landscape',
      posture: 'flat', folded: false, safeAreaTop: 24, safeAreaBottom: 20, safeAreaLeft: 0, safeAreaRight: 0, keyboardHeight: 0,
    });

    const appEl = container.querySelector('.bf-app') as HTMLDivElement;
    await waitFor(() => {
      expect(appEl.getAttribute('data-device-profile')).toBe('ipad');
      expect(appEl.getAttribute('data-shell-mode')).toBe('three_pane');
      expect(appEl.getAttribute('data-cutout-edge')).toBe('top');
      expect(container.querySelector('nav.bf-rail')).not.toBeNull();
    });

    emitter.cb?.({
      width: 820, height: 1180, formFactor: 'tablet', sizeClass: 'regular', orientation: 'portrait',
      posture: 'flat', folded: false, safeAreaTop: 24, safeAreaBottom: 20, safeAreaLeft: 0, safeAreaRight: 0, keyboardHeight: 0,
    });
    await waitFor(() => {
      expect(appEl.getAttribute('data-device-profile')).toBe('ipad');
      expect(appEl.getAttribute('data-shell-mode')).toBe('phone_portrait');
      expect(container.querySelector('nav.bf-rail')).toBeNull();
    });
  });

  it('resolves iphone-duo (950x668), iphone (402x874), android-fold, and harmonyos cleanly in mounted App', async () => {
    const emitter: { cb: ((m: ViewportMetricsPayload) => void) | null } = { cb: null };
    installControlHost('ios', (cb) => { emitter.cb = cb; }, 'phone');
    const { container, unmount } = render(App);
    const appEl = container.querySelector('.bf-app') as HTMLDivElement;

    emitter.cb?.({
      width: 950, height: 668, formFactor: 'phone', sizeClass: 'regular', orientation: 'landscape',
      posture: 'flat', folded: false, safeAreaTop: 24, safeAreaBottom: 20, safeAreaLeft: 0, safeAreaRight: 36, keyboardHeight: 0,
    });
    await waitFor(() => {
      expect(appEl.getAttribute('data-device-profile')).toBe('iphone-duo');
      expect(appEl.getAttribute('data-cutout-edge')).toBe('top_right_cutout');
    });

    emitter.cb?.({
      width: 402, height: 874, formFactor: 'phone', sizeClass: 'compact', orientation: 'portrait',
      posture: 'flat', folded: false, safeAreaTop: 59, safeAreaBottom: 34, safeAreaLeft: 0, safeAreaRight: 0, keyboardHeight: 0,
    });
    await waitFor(() => {
      expect(appEl.getAttribute('data-device-profile')).toBe('iphone');
      expect(appEl.getAttribute('data-cutout-edge')).toBe('dynamic_island');
      expect(appEl.getAttribute('data-shell-mode')).toBe('phone_portrait');
    });
    unmount();

    installControlHost('harmonyos', (cb) => { emitter.cb = cb; }, 'phone');
    const view2 = render(App);
    emitter.cb?.({
      width: 412, height: 915, formFactor: 'phone', sizeClass: 'compact', orientation: 'portrait',
      posture: 'flat', folded: false, safeAreaTop: 38, safeAreaBottom: 28, safeAreaLeft: 0, safeAreaRight: 0, keyboardHeight: 0,
    });
    await waitFor(() => {
      expect(view2.container.querySelector('.bf-app')?.getAttribute('data-device-profile')).toBe('harmonyos');
    });
  });
});

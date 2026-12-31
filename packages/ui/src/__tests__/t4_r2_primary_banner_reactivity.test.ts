/**
 * T4-R2-S1 Addenda Regression Suite:
 * 1) Boss Real-Device Item #8: PrimaryUnreachableBanner reactivity on pairing/connection
 *    + non-overlapping safe-top placement (0 notch/status-bar collision, 0 backdrop-filter).
 * 2) P1 BF-816: bot_devices_tab.css narrow grid (minmax(min(220px, 100%), 1fr)) &
 *    DeviceSquareCard / DeviceRemoteDeskPopover anti-squeeze wrapping at 320px/390px.
 */
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { handleAppPairSuccess } from '../app/app_viewport_hooks';
import { connStore } from '../bindings/conn.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { routerStore } from '../bindings/router.svelte';
import { PrimaryUnreachableBanner } from '../components/common';
import { resetRuntimeCoreCredentials, setRuntimeCoreCredentials } from '../rpc/host_bridge';

function setBfHost(host: Record<string, unknown> | undefined): void {
  Object.defineProperty(window, 'bfHost', {
    value: host,
    configurable: true,
    writable: true,
  });
}

describe('T4-R2-S1 Boss Item #8: PrimaryUnreachableBanner reactivity & safe-top clearance', () => {
  beforeEach(() => {
    cleanup();
    vi.restoreAllMocks();
    resetRuntimeCoreCredentials();
    connStore.status = 'offline';
    connStore.coreState = 'running';
    connStore.reconnectCount = 0;
    routerStore.pairGuideOpen = false;
    setBfHost({ isControlOnly: true, authToken: '', hostPlatform: 'ios', formFactor: 'phone' });
  });

  afterEach(() => {
    cleanup();
    resetRuntimeCoreCredentials();
    setBfHost(undefined);
    vi.restoreAllMocks();
  });

  it('starts unpaired -> disappears immediately upon setRuntimeCoreCredentials pairing', async () => {
    render(PrimaryUnreachableBanner);
    expect(screen.getByTestId('unpaired-recovery-banner')).toBeTruthy();

    setRuntimeCoreCredentials({
      apiBaseUrl: 'http://127.0.0.1:41689',
      wsUrl: 'ws://127.0.0.1:41689/ws',
      authToken: 'tok-live-paired-item8',
    });
    connStore.status = 'connected';
    await tick();

    await waitFor(() => {
      expect(screen.queryByTestId('unpaired-recovery-banner')).toBeNull();
      expect(screen.queryByTestId('primary-unreachable-banner')).toBeNull();
    });
  });

  it('disappears immediately via handleAppPairSuccess even before async switchControlHostEndpoint settles', async () => {
    vi.spyOn(controlPrimaryRedirector, 'switchControlHostEndpoint').mockResolvedValue(true);
    render(PrimaryUnreachableBanner);
    expect(screen.getByTestId('unpaired-recovery-banner')).toBeTruthy();

    handleAppPairSuccess(
      {
        ok: true,
        apiBaseUrl: 'http://127.0.0.1:41689',
        wsUrl: 'ws://127.0.0.1:41689/ws',
        authToken: 'tok-via-handle-pair',
        primaryDeviceName: 'MacStudio',
      },
      { startCoreConnections: vi.fn() } as never,
    );
    await tick();

    await waitFor(() => {
      expect(screen.queryByTestId('unpaired-recovery-banner')).toBeNull();
    });
  });

  it('guarantees unpaired banner never stays stuck when connStore.status === connected', async () => {
    render(PrimaryUnreachableBanner);
    expect(screen.getByTestId('unpaired-recovery-banner')).toBeTruthy();

    connStore.status = 'connected';
    await tick();

    await waitFor(() => {
      expect(screen.queryByTestId('unpaired-recovery-banner')).toBeNull();
    });
  });

  it('positions banner below top header + safe-area top without harsh y=0 blue border or blur, and wires reactive canDismiss in App.svelte', () => {
    const bannerSrc = fs.readFileSync(
      path.resolve(__dirname, '../components/common/PrimaryUnreachableBanner.svelte'),
      'utf8',
    );
    expect(bannerSrc).toContain('calc(56px + max(env(safe-area-inset-top, 0px), var(--bf-safe-top, 0px)))');
    expect(bannerSrc).not.toMatch(/backdrop-filter/i);
    expect(bannerSrc).not.toContain('border-bottom-color: var(--color-accent)');
    expect(bannerSrc).toContain('connStore.credentialsRevision');

    const appSrc = fs.readFileSync(path.resolve(__dirname, '../app/App.svelte'), 'utf8');
    expect(appSrc).toContain('canDismiss={hasPairedAuth}');
    expect(appSrc).toContain('connStore.credentialsRevision');
  });
});

describe('T4-R2-S1 BF-816: BotDevicesTab & DeviceSquareCard narrow-width anti-squeeze contract', () => {
  it('enforces minmax(min(220px, 100%), 1fr) grid and min-width: 0 + keep-all wrapping for 320px/390px containers', () => {
    const tabCss = fs.readFileSync(
      path.resolve(__dirname, '../components/workbench/workbench/bot_devices_tab.css'),
      'utf8',
    );
    expect(tabCss).toContain('minmax(min(220px, 100%), 1fr)');
    expect(tabCss).not.toContain('minmax(144px, 1fr)');
    expect(tabCss).toContain('word-break: keep-all');

    const cardSvelte = fs.readFileSync(
      path.resolve(__dirname, '../components/workbench/workbench/DeviceSquareCard.svelte'),
      'utf8',
    );
    expect(cardSvelte).toContain('word-break: keep-all');
    expect(cardSvelte).toMatch(/\.bf-dev-sq-top\s*\{[^}]*flex-wrap:\s*wrap/s);

    const popCss = fs.readFileSync(
      path.resolve(__dirname, '../components/workbench/workbench/device_remote_desk_popover.css'),
      'utf8',
    );
    expect(popCss).toContain('word-break: keep-all');
    expect(popCss).toMatch(/\.bf-afar-row\s*\{[^}]*flex-wrap:\s*wrap/s);
  });
});

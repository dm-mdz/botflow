import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { type NativePairResult } from '../app/host_platform_adapter';
import { clusterStore } from '../bindings/cluster.svelte';
import { routerStore } from '../bindings/router.svelte';
import CompactDevicesTab from '../shells/compact/CompactDevicesTab.svelte';
import ControlOnlyPairModal from '../components/modals/ControlOnlyPairModal.svelte';
import { resetTestHarness } from './test_harness';

function mockNonZeroBox(el: HTMLElement, width = 180, height = 34): void {
  el.getBoundingClientRect = () =>
    ({
      top: 12,
      left: 12,
      right: 12 + width,
      bottom: 12 + height,
      width,
      height,
      x: 12,
      y: 12,
      toJSON: () => ({}),
    }) as DOMRect;
}

/**
 * T4-M01 (#41840 P2) strict visibility verifier:
 * NEVER falls back to generic `input` or `body`; fails with `TERMINAL_FAIL` if element is missing,
 * `display: none`, `visibility: hidden`, `opacity: 0`, or has a `0x0` bounding box.
 */
function assertDedicatedRecoveryControlVisible(el: HTMLElement | null, label: string): HTMLElement {
  if (!el) throw new Error(`TERMINAL_FAIL: missing dedicated recovery control (${label})`);
  const style = window.getComputedStyle(el);
  if (style.display === 'none' || style.visibility === 'hidden' || style.opacity === '0') {
    throw new Error(
      `TERMINAL_FAIL: recovery control hidden (${label}: display=${style.display}, visibility=${style.visibility}, opacity=${style.opacity})`,
    );
  }
  const rect = el.getBoundingClientRect();
  if (!(rect.width > 0 && rect.height > 0)) {
    throw new Error(`TERMINAL_FAIL: recovery control has zero bounding box (${label}: ${rect.width}x${rect.height})`);
  }
  return el;
}

describe('T4-M01 (#41840 P2): Compact QR manual-pair visible recovery control & end-to-end submission', () => {
  beforeEach(() => {
    resetTestHarness();
    clusterStore.nodes = [];
    delete (window as unknown as { bfHost?: unknown }).bfHost;
  });

  afterEach(() => {
    cleanup();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('unsupported_on_host renders visible phone-devices-qr-notice + phone-devices-manual-pair-btn, clicking opens ControlOnlyPairModal and submits manual pair credentials', async () => {
    const pairedResult: NativePairResult = {
      ok: true,
      apiBaseUrl: 'http://192.168.50.7:41689',
      wsUrl: 'ws://192.168.50.7:41688',
      authToken: 'tok-manual-pair-41840',
      primaryDeviceName: 'MacMini-Primary',
    };
    const loginSpy = vi.fn().mockResolvedValue(pairedResult);
    (window as unknown as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      hostPlatform: 'web',
      nativeLoginPrimary: loginSpy,
      nativeDiscoverLan: vi.fn().mockResolvedValue({ ok: true, peers: [] }),
    };
    const onPaired = vi.fn();

    const devView = render(CompactDevicesTab, {
      props: {
        onOpenRemoteDesk: vi.fn(),
        onOpenPairEnroll: () => routerStore.openPairGuide(),
      },
    });
    const modalView = render(ControlOnlyPairModal, {
      props: {
        open: false,
        canDismiss: true,
        onClose: () => routerStore.closePairGuide(),
        onPaired,
      },
    });

    // 1) Trigger QR enroll on unsupported host -> renders dedicated notice & manual-pair button
    await fireEvent.click(screen.getByTestId('phone-devices-enroll-btn'));
    await tick();

    const notice = screen.getByTestId('phone-devices-qr-notice') as HTMLElement;
    const manualBtn = screen.getByTestId('phone-devices-manual-pair-btn') as HTMLElement;
    mockNonZeroBox(notice, 340, 44);
    mockNonZeroBox(manualBtn, 86, 30);

    expect(notice.getAttribute('data-qr-status')).toBe('unsupported_on_host');
    assertDedicatedRecoveryControlVisible(notice, 'phone-devices-qr-notice');
    assertDedicatedRecoveryControlVisible(manualBtn, 'phone-devices-manual-pair-btn');
    expect(routerStore.pairGuideOpen).toBe(true);

    // 2) Close initial fallback and explicitly click dedicated manual-pair button to prove direct button recovery
    routerStore.closePairGuide();
    expect(routerStore.pairGuideOpen).toBe(false);

    await fireEvent.click(manualBtn);
    expect(routerStore.pairGuideOpen).toBe(true);

    // 3) Mount real ControlOnlyPairModal open state -> fill manual pair form & submit
    await modalView.rerender({
      open: routerStore.pairGuideOpen,
      prefill: routerStore.pairGuidePrefill,
      canDismiss: true,
      onClose: () => routerStore.closePairGuide(),
      onPaired,
    });
    await tick();

    const modalEl = screen.getByTestId('control-only-pair-guide') as HTMLElement;
    mockNonZeroBox(modalEl, 360, 520);
    assertDedicatedRecoveryControlVisible(modalEl, 'control-only-pair-guide');

    const hostInput = screen.getByTestId('control-only-host-input') as HTMLInputElement;
    const accountInput = screen.getByTestId('control-only-account-input') as HTMLInputElement;
    const passInput = screen.getByTestId('control-only-passphrase-input') as HTMLInputElement;

    await fireEvent.input(hostInput, { target: { value: '192.168.50.7:41689' } });
    await fireEvent.input(accountInput, { target: { value: 'mrz-mobile' } });
    passInput.value = 'pair-code-41840';

    await fireEvent.click(screen.getByTestId('control-only-login-btn'));
    await waitFor(() => expect(loginSpy).toHaveBeenCalledTimes(1));
    expect(loginSpy).toHaveBeenCalledWith(
      expect.objectContaining({
        host: '192.168.50.7',
        port: 41689,
        accountName: 'mrz-mobile',
        passphrase: 'pair-code-41840',
      }),
    );
    expect(onPaired).toHaveBeenCalledWith(pairedResult);

    modalView.unmount();
    devView.unmount();
  });

  it('permission_denied renders visible recovery button without auto-spoofing, and clicking opens manual pair flow', async () => {
    (window as unknown as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      mobileSixBridges: {
        scanQr: vi.fn().mockResolvedValue({
          ok: false,
          errorCode: 'permission_denied',
          message: 'camera_denied',
        }),
      },
    };
    const onOpenPairEnroll = vi.fn(() => routerStore.openPairGuide());
    render(CompactDevicesTab, {
      props: { onOpenRemoteDesk: vi.fn(), onOpenPairEnroll },
    });

    await fireEvent.click(screen.getByTestId('phone-devices-enroll-btn'));
    await tick();

    expect(onOpenPairEnroll).not.toHaveBeenCalled();
    const notice = screen.getByTestId('phone-devices-qr-notice') as HTMLElement;
    const manualBtn = screen.getByTestId('phone-devices-manual-pair-btn') as HTMLElement;
    mockNonZeroBox(notice, 340, 44);
    mockNonZeroBox(manualBtn, 86, 30);

    expect(notice.getAttribute('data-qr-status')).toBe('permission_denied');
    assertDedicatedRecoveryControlVisible(notice, 'phone-devices-qr-notice');
    assertDedicatedRecoveryControlVisible(manualBtn, 'phone-devices-manual-pair-btn');

    await fireEvent.click(manualBtn);
    expect(onOpenPairEnroll).toHaveBeenCalledTimes(1);
    expect(routerStore.pairGuideOpen).toBe(true);
  });

  it('negative guard: hidden (display:none / visibility:hidden) or 0x0 recovery control MUST fail with TERMINAL_FAIL', () => {
    const hiddenEl = document.createElement('button');
    hiddenEl.style.display = 'none';
    mockNonZeroBox(hiddenEl, 100, 32);
    document.body.appendChild(hiddenEl);
    expect(() =>
      assertDedicatedRecoveryControlVisible(hiddenEl, 'hidden-display-none'),
    ).toThrow(/TERMINAL_FAIL/);

    const visHiddenEl = document.createElement('button');
    visHiddenEl.style.visibility = 'hidden';
    mockNonZeroBox(visHiddenEl, 100, 32);
    document.body.appendChild(visHiddenEl);
    expect(() =>
      assertDedicatedRecoveryControlVisible(visHiddenEl, 'hidden-visibility'),
    ).toThrow(/TERMINAL_FAIL/);

    const zeroBoxEl = document.createElement('button');
    zeroBoxEl.getBoundingClientRect = () =>
      ({ top: 0, left: 0, right: 0, bottom: 0, width: 0, height: 0, x: 0, y: 0, toJSON: () => ({}) }) as DOMRect;
    document.body.appendChild(zeroBoxEl);
    expect(() =>
      assertDedicatedRecoveryControlVisible(zeroBoxEl, 'zero-bounding-box'),
    ).toThrow(/TERMINAL_FAIL/);

    hiddenEl.remove();
    visHiddenEl.remove();
    zeroBoxEl.remove();
  });
});

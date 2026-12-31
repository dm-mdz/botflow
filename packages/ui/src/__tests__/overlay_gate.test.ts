import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';
import { hostBridge } from '../rpc/host_bridge';
import { overlayGate } from '../bindings/overlay_gate.svelte';
import BrowserTab from '../components/workbench/workbench/BrowserTab.svelte';
import { mockHostBridge } from './test_harness';

describe('overlayGate 3-factor arbitration & BF-242 decoupling', () => {
  it('keeps native WebContentsView visible during humanTakeover (zero BF-242 residual lock)', async () => {
    const showSpy = vi.fn().mockResolvedValue(undefined);
    const hideSpy = vi.fn().mockResolvedValue('data:image/jpeg;base64,abc');
    mockHostBridge({
      browserViewCaptureAndHide: hideSpy,
      browserViewShowAndSyncBounds: showSpy,
    });

    render(BrowserTab, { projId: 7 });

    // BF-522 (§0.2 #4): Empty guidance stage hides native view so HTML welcome card is never covered
    expect(overlayGate.shouldShowNativeBrowserView).toBe(false);
    expect(overlayGate.browserAutofillLocked).toBe(false);

    // Navigate to a normal page -> native WebContentsView becomes visible
    const urlInput = screen.getByTestId('browser-url-input');
    await fireEvent.input(urlInput, { target: { value: 'https://example.com' } });
    await fireEvent.submit(screen.getByTestId('browser-nav-form'));
    await waitFor(() => expect(overlayGate.shouldShowNativeBrowserView).toBe(true));

    // Activate humanTakeover: MUST NOT lock browserAutofillLocked or hide native view
    const takeoverBtn = screen.getByTestId('toggle-human-takeover');
    await fireEvent.click(takeoverBtn);

    expect(overlayGate.browserAutofillLocked).toBe(false);
    expect(overlayGate.shouldShowNativeBrowserView).toBe(true);
    expect(hideSpy).not.toHaveBeenCalled();

    // Only explicit autofill lock temporarily hides view, then releases cleanly
    overlayGate.setAutofillLocked(true);
    expect(overlayGate.shouldShowNativeBrowserView).toBe(false);
    await waitFor(() => expect(hideSpy).toHaveBeenCalledTimes(1));

    overlayGate.setAutofillLocked(false);
    expect(overlayGate.shouldShowNativeBrowserView).toBe(true);
  });

  it('tracks all 12 overlay entry classes via idempotent acquire/release reference counting', () => {
    const twelveEntries = [
      'modal:secure-store',
      'modal:settings',
      'modal:project',
      'modal:bot',
      'modal:group',
      'modal:task-dialog',
      'modal:account-login',
      'drawer:notifications',
      'modal:media-gallery',
      'overlay:context-menu',
      'popover:project-switcher',
      'popover:composer-model',
    ];

    overlayGate.setBrowserTabVisible(true, 1);
    expect(overlayGate.shouldShowNativeBrowserView).toBe(true);

    const releasers = twelveEntries.map((id) => overlayGate.acquire(id));
    expect(overlayGate.count).toBe(12);
    expect(overlayGate.shouldShowNativeBrowserView).toBe(false);

    // Idempotent duplicate acquire does not inflate count
    overlayGate.acquire('modal:secure-store');
    expect(overlayGate.count).toBe(12);

    // Release 11 of 12 -> still hidden
    for (let i = 0; i < 11; i++) {
      releasers[i]();
    }
    expect(overlayGate.count).toBe(1);
    expect(overlayGate.shouldShowNativeBrowserView).toBe(false);

    // Release final overlay -> native view restored
    releasers[11]();
    expect(overlayGate.count).toBe(0);
    expect(overlayGate.shouldShowNativeBrowserView).toBe(true);
  });

  it('falls back to null within 250ms when capturePage stalls', async () => {
    // Old expectation: 80ms; BF-762 Phase-2 raised overlay capture timeout to 250ms.
    mockHostBridge({
      browserViewCaptureAndHide: () => new Promise(() => {}),
    });

    const start = Date.now();
    const res = await hostBridge.browserViewCaptureAndHide(1);
    const elapsed = Date.now() - start;

    expect(res).toBeNull();
    expect(elapsed).toBeLessThan(450);
  });
});

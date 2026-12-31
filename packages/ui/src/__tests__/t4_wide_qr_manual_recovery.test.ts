/**
 * T4-S2 (#41854 / #41840 P2 / FE_V3_T4_OWNERSHIP_R3.md §3.1 / T4-M01):
 * Wide-layout QR manual-pair visible recovery controls & manual pair-code submission:
 * (a) unsupported_on_host QR renders specific visible notice + manual-pair recovery control
 *     (ZERO generic `input` or `body` fallback selectors);
 * (b) clicking recovery control visibly opens manual pair-code form & completes manual pair submission
 *     (both `botflow://account-pair?...` URI and JSON code, plus expired/malformed fail-closed);
 * (c) hidden (`display:none` / `visibility:hidden`) or `0x0` bounding-box controls FAIL visibility check.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { routerStore } from '../bindings/router.svelte';
import { ControlOnlyPairModal } from '../components/modals';

interface HostHandles {
  botflow?: Record<string, unknown>;
  bfHost?: Record<string, unknown>;
}

const SPECIFIC_QR_NOTICE_SELECTOR =
  '[data-testid="control-only-qr-unsupported-notice"], [data-testid="wide-devices-qr-notice"]';
const SPECIFIC_MANUAL_RECOVERY_BTN_SELECTOR =
  '[data-testid="control-only-manual-pair-btn"], [data-testid="wide-devices-manual-pair-btn"]';

function setHosts(botflow?: Record<string, unknown>, bfHost?: Record<string, unknown>): void {
  const win = window as unknown as HostHandles;
  if (botflow === undefined) delete win.botflow;
  else win.botflow = botflow;
  if (bfHost === undefined) delete win.bfHost;
  else win.bfHost = bfHost;
}

function makeRect(width: number, height: number): DOMRect {
  return {
    x: 0,
    y: 0,
    top: 0,
    left: 0,
    right: width,
    bottom: height,
    width,
    height,
    toJSON: () => ({ x: 0, y: 0, width, height }),
  };
}

/**
 * Strict T4-M01 / #41840 P2 visibility checker:
 * Rejects missing elements, `document.body`, `hidden` attr, `display:none`,
 * `visibility:hidden`, `opacity:0`, and `0x0` rendered bounding boxes.
 */
function isRecoveryControlVisiblyRendered(el: Element | null): boolean {
  if (!el || el === document.body) return false;
  if (el.hasAttribute('hidden')) return false;
  const style = window.getComputedStyle(el);
  if (style.display === 'none' || style.visibility === 'hidden') return false;
  if (Number(style.opacity || '1') <= 0) return false;
  const rect = el.getBoundingClientRect();
  return rect.width > 0 && rect.height > 0;
}

function assignNonZeroBox(el: Element, width = 180, height = 36): void {
  Object.defineProperty(el, 'getBoundingClientRect', {
    configurable: true,
    value: () => makeRect(width, height),
  });
}

describe('T4-S2 (#41840 P2 / T4-M01): Wide-Layout Visible QR Manual-Pair Recovery Controls', () => {
  beforeEach(() => {
    cleanup();
    vi.restoreAllMocks();
    setHosts(undefined, undefined);
    routerStore.closePairGuide();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    setHosts(undefined, undefined);
    routerStore.closePairGuide();
  });

  it('(a)+(b) ControlOnlyPairModal: unsupported_on_host QR renders visible notice + manual-pair button, click opens form & submits manual pair code cleanly', async () => {
    const qrScanMock = vi.fn().mockResolvedValue({
      ok: false,
      errorCode: 'unsupported_on_host',
      error: 'no camera on desktop host',
    });
    setHosts({ qrScan: qrScanMock }, { isControlOnly: true });

    const onPaired = vi.fn();
    const view = render(ControlOnlyPairModal, { open: true, onPaired });

    // Before QR scan: neither specific notice nor manual-pair recovery button is present
    expect(view.container.querySelector(SPECIFIC_QR_NOTICE_SELECTOR)).toBeNull();
    expect(view.container.querySelector(SPECIFIC_MANUAL_RECOVERY_BTN_SELECTOR)).toBeNull();

    // Trigger QR scan -> unsupported_on_host
    await fireEvent.click(screen.getByTestId('control-only-pair-btn'));

    await waitFor(() => {
      expect(screen.getByTestId('control-only-qr-unsupported-notice')).toBeTruthy();
      expect(screen.getByTestId('control-only-manual-pair-btn')).toBeTruthy();
    });

    const noticeEl = view.container.querySelector(SPECIFIC_QR_NOTICE_SELECTOR);
    const manualBtn = view.container.querySelector(SPECIFIC_MANUAL_RECOVERY_BTN_SELECTOR);
    expect(noticeEl?.getAttribute('data-testid')).toBe('control-only-qr-unsupported-notice');
    expect(noticeEl?.getAttribute('data-qr-status')).toBe('unsupported_on_host');
    expect(manualBtn?.getAttribute('data-testid')).toBe('control-only-manual-pair-btn');

    // Simulate real browser layout boxes for rendered visible controls and verify strict visibility
    assignNonZeroBox(noticeEl!, 360, 68);
    assignNonZeroBox(manualBtn!, 160, 34);
    expect(isRecoveryControlVisiblyRendered(noticeEl)).toBe(true);
    expect(isRecoveryControlVisiblyRendered(manualBtn)).toBe(true);

    // Click specific manual-pair recovery button -> opens dedicated manual pair-code form & focuses input
    await fireEvent.click(manualBtn!);

    await waitFor(() => {
      expect(screen.getByTestId('control-only-manual-pair-form')).toBeTruthy();
      expect(screen.getByTestId('control-only-manual-code-input')).toBeTruthy();
      expect(screen.getByTestId('control-only-manual-code-submit-btn')).toBeTruthy();
    });

    const codeInput = screen.getByTestId('control-only-manual-code-input') as HTMLInputElement;
    const submitBtn = screen.getByTestId('control-only-manual-code-submit-btn');
    assignNonZeroBox(codeInput, 320, 38);
    assignNonZeroBox(submitBtn, 320, 40);
    expect(isRecoveryControlVisiblyRendered(codeInput)).toBe(true);
    expect(isRecoveryControlVisiblyRendered(submitBtn)).toBe(true);
    expect(document.activeElement).toBe(codeInput);

    // Fail-closed check: expired botflow://account-pair URI MUST NOT pair and MUST show error
    await fireEvent.input(codeInput, {
      target: {
        value: 'botflow://account-pair?host=192.168.50.7&port=41689&token=tok-expired&exp=1',
      },
    });
    await fireEvent.click(submitBtn);
    await waitFor(() => {
      expect(screen.getByTestId('control-only-manual-code-err')).toBeTruthy();
    });
    expect(onPaired).not.toHaveBeenCalled();

    // Valid botflow://account-pair URI manual code submission succeeds cleanly
    const futureExpSec = Math.floor(Date.now() / 1000) + 240;
    await fireEvent.input(codeInput, {
      target: {
        value: `botflow://account-pair?host=192.168.50.7&port=41689&token=tok-manual-uri-1&device_id=mac-pri-1&device_name=MacMini&exp=${futureExpSec}`,
      },
    });
    await fireEvent.click(submitBtn);

    await waitFor(() => {
      expect(onPaired).toHaveBeenCalledWith(
        expect.objectContaining({
          ok: true,
          apiBaseUrl: 'http://192.168.50.7:41689',
          wsUrl: 'ws://192.168.50.7:41689/ws',
          authToken: 'tok-manual-uri-1',
          primaryDeviceId: 'mac-pri-1',
          primaryDeviceName: 'MacMini',
        }),
      );
    });
    expect(screen.queryByTestId('control-only-manual-code-err')).toBeNull();
  });

  it('(a)+(b) ControlOnlyPairModal: unsupported_on_host QR shows specific notice + manual-pair button & completes JSON manual code submission (BF-1198: duplicate AgentAccountsPane uprooted)', async () => {
    const qrScanMock = vi.fn().mockResolvedValue({
      ok: false,
      errorCode: 'unsupported_on_host',
      error: 'camera unavailable',
    });
    setHosts({ qrScan: qrScanMock }, { isControlOnly: true });

    const onPaired = vi.fn();
    render(ControlOnlyPairModal, { open: true, onPaired });
    await fireEvent.click(screen.getByTestId('control-only-pair-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('control-only-qr-unsupported-notice')).toBeTruthy();
      expect(screen.getByTestId('control-only-manual-pair-btn')).toBeTruthy();
    });

    const notice = screen.getByTestId('control-only-qr-unsupported-notice');
    const recoveryBtn = screen.getByTestId('control-only-manual-pair-btn');
    assignNonZeroBox(notice, 420, 44);
    assignNonZeroBox(recoveryBtn, 120, 32);
    expect(isRecoveryControlVisiblyRendered(notice)).toBe(true);
    expect(isRecoveryControlVisiblyRendered(recoveryBtn)).toBe(true);

    await fireEvent.click(recoveryBtn);
    const codeInput = await screen.findByTestId('control-only-manual-code-input');
    const jsonPayload = JSON.stringify({
      host: '192.168.50.9',
      port: 41689,
      token: 'tok-manual-json-2',
      device_id: 'mac-studio-2',
      device_name: 'MacStudio',
      expires_at_ms: Date.now() + 180_000,
    });
    await fireEvent.input(codeInput, { target: { value: jsonPayload } });
    await fireEvent.click(screen.getByTestId('control-only-manual-code-submit-btn'));

    await waitFor(() => {
      expect(onPaired).toHaveBeenCalledWith(
        expect.objectContaining({
          ok: true,
          apiBaseUrl: 'http://192.168.50.9:41689',
          wsUrl: 'ws://192.168.50.9:41689/ws',
          authToken: 'tok-manual-json-2',
          primaryDeviceId: 'mac-studio-2',
          primaryDeviceName: 'MacStudio',
        }),
      );
    });
  });

  it('(c) negative visibility checks: hidden (display:none / visibility:hidden), 0x0 bounding box, and generic body/input MUST FAIL visibility check', async () => {
    const qrScanMock = vi.fn().mockResolvedValue({
      ok: false,
      errorCode: 'unsupported_on_host',
      error: 'unsupported',
    });
    setHosts({ qrScan: qrScanMock }, { isControlOnly: true });

    render(ControlOnlyPairModal, { open: true, onPaired: vi.fn() });
    await fireEvent.click(screen.getByTestId('control-only-pair-btn'));
    const btn = (await screen.findByTestId('control-only-manual-pair-btn')) as HTMLElement;

    // 1) 0x0 rendered box (default JSDOM unlaid-out box or collapsed control) -> MUST FAIL
    Object.defineProperty(btn, 'getBoundingClientRect', {
      configurable: true,
      value: () => makeRect(0, 0),
    });
    expect(isRecoveryControlVisiblyRendered(btn)).toBe(false);

    // 2) display: none even with non-zero rect -> MUST FAIL
    assignNonZeroBox(btn, 160, 34);
    btn.style.display = 'none';
    expect(isRecoveryControlVisiblyRendered(btn)).toBe(false);

    // 3) visibility: hidden even with non-zero rect -> MUST FAIL
    btn.style.display = 'inline-flex';
    btn.style.visibility = 'hidden';
    expect(isRecoveryControlVisiblyRendered(btn)).toBe(false);

    // 4) opacity: 0 -> MUST FAIL
    btn.style.visibility = 'visible';
    btn.style.opacity = '0';
    expect(isRecoveryControlVisiblyRendered(btn)).toBe(false);

    // 5) document.body MUST NEVER count as a visible recovery control
    assignNonZeroBox(document.body, 1280, 800);
    expect(isRecoveryControlVisiblyRendered(document.body)).toBe(false);

    // 6) Restoring genuine visible styling + non-zero box passes
    btn.style.opacity = '1';
    expect(isRecoveryControlVisiblyRendered(btn)).toBe(true);
  });
});

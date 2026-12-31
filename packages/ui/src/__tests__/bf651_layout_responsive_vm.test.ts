import { describe, expect, it, vi } from 'vitest';
import type { NativePreviewWebViewHandle } from '@botflow/core/transport';
import {
  openIsolatedPreviewUrl,
  PREVIEW_SCHEME_DENIED,
  validatePreviewUrl,
} from '@botflow/core/transport';
import { deriveResponsiveShellMode } from '@botflow/core/viewmodels';
import { derivePhoneDockVm } from '@botflow/core/viewmodels';

describe('BF-651 Responsive Shell Router, PhoneDock VM & BF-666 Z2 Preview Guard', () => {
  it('routes 10 form-factor/posture boundary cases accurately without losing singleton state', () => {
    const cases: Array<{
      name: string;
      input: Parameters<typeof deriveResponsiveShellMode>[0];
      isControlOnly: boolean;
      expected: 'phone_portrait' | 'three_pane';
    }> = [
      { name: 'desktop narrow window', input: { width: 390, height: 844, sizeClass: 'compact', orientation: 'portrait' }, isControlOnly: false, expected: 'three_pane' },
      { name: 'iPhone 13 portrait 390x844', input: { width: 390, height: 844, formFactor: 'phone', sizeClass: 'compact', orientation: 'portrait' }, isControlOnly: true, expected: 'phone_portrait' },
      { name: 'Android vivo portrait', input: { width: 412, height: 915, formFactor: 'phone', sizeClass: 'compact', orientation: 'portrait' }, isControlOnly: true, expected: 'phone_portrait' },
      { name: 'iPhone landscape regular', input: { width: 844, height: 390, formFactor: 'phone', sizeClass: 'regular', orientation: 'landscape' }, isControlOnly: true, expected: 'three_pane' },
      { name: 'iPhone landscape compact (TC-PH-01-R2 / CUT-03 #2)', input: { width: 844, height: 390, formFactor: 'phone', sizeClass: 'compact', orientation: 'landscape' }, isControlOnly: true, expected: 'three_pane' },
      { name: 'iPhone landscape compact 874x402 (TC-PH-01-R2)', input: { width: 874, height: 402, formFactor: 'phone', sizeClass: 'compact', orientation: 'landscape' }, isControlOnly: true, expected: 'three_pane' },
      { name: 'BF-764 iPad portrait 820x1180 regular', input: { width: 820, height: 1180, formFactor: 'tablet', sizeClass: 'regular', orientation: 'portrait' }, isControlOnly: true, expected: 'phone_portrait' },
      { name: 'BF-764 iPad portrait 768x1024 regular', input: { width: 768, height: 1024, formFactor: 'tablet', sizeClass: 'regular', orientation: 'portrait' }, isControlOnly: true, expected: 'phone_portrait' },
      { name: 'BF-764 iPad portrait inferred by height > width', input: { width: 820, height: 1180, formFactor: 'tablet', sizeClass: 'regular' }, isControlOnly: true, expected: 'phone_portrait' },
      { name: 'BF-764 iPad landscape 1180x820 regular', input: { width: 1180, height: 820, formFactor: 'tablet', sizeClass: 'regular', orientation: 'landscape' }, isControlOnly: true, expected: 'three_pane' },
      { name: 'iPad landscape 1024x768 regular', input: { width: 1024, height: 768, formFactor: 'tablet', sizeClass: 'regular', orientation: 'landscape' }, isControlOnly: true, expected: 'three_pane' },
      { name: 'iPad Slide Over compact split', input: { width: 375, height: 1024, formFactor: 'tablet', sizeClass: 'compact', orientation: 'portrait' }, isControlOnly: true, expected: 'phone_portrait' },
      { name: 'Foldable folded cover screen', input: { width: 620, height: 820, formFactor: 'foldable', sizeClass: 'regular', orientation: 'portrait', folded: true }, isControlOnly: true, expected: 'phone_portrait' },
      { name: 'Foldable unfolded portrait', input: { width: 710, height: 840, formFactor: 'foldable', sizeClass: 'regular', orientation: 'portrait', folded: false }, isControlOnly: true, expected: 'phone_portrait' },
      { name: 'Foldable unfolded landscape regular', input: { width: 840, height: 710, formFactor: 'foldable', sizeClass: 'regular', orientation: 'landscape', folded: false }, isControlOnly: true, expected: 'three_pane' },
    ];
    for (const c of cases) {
      expect(deriveResponsiveShellMode(c.input, c.isControlOnly), c.name).toBe(c.expected);
    }
  });

  it('derives 2+1+2 PhoneBottomDock with center mascot and hides when keyboardHeight > 0', () => {
    const visibleDock = derivePhoneDockVm({
      activeTab: 'home',
      pendingApprovals: 3,
      busyBots: 2,
      keyboardHeight: 0,
    });
    expect(visibleDock.visible).toBe(true);
    expect(visibleDock.items.map((i) => i.id)).toEqual(['bots', 'approvals', 'home', 'library', 'devices']);
    expect(visibleDock.items[2]?.isCenter).toBe(true);
    expect(visibleDock.items[0]?.badgeCount).toBe(2);
    expect(visibleDock.items[1]?.badgeCount).toBe(3);

    const hiddenDock = derivePhoneDockVm({
      activeTab: 'bots',
      pendingApprovals: 0,
      busyBots: 0,
      keyboardHeight: 312,
    });
    expect(hiddenDock.visible).toBe(false);
  });

  it('strictly allows only http/https with non-empty host and verifies Z2 isolation', async () => {
    expect(validatePreviewUrl('https://botflow.dev/docs').ok).toBe(true);
    expect(validatePreviewUrl('http://192.168.50.7:3000').ok).toBe(true);
    for (const bad of [
      'javascript:alert(1)',
      'file:///etc/passwd',
      'data:text/html,<h1>x</h1>',
      'blob:https://example.com/1',
      'content://media/external/file/1',
      'about:blank',
      'https://',
      '',
    ]) {
      const res = validatePreviewUrl(bad);
      expect(res.ok, bad).toBe(false);
      expect(res.error, bad).toBe(PREVIEW_SCHEME_DENIED);
    }

    const openMock = vi.fn().mockResolvedValue({ ok: true });
    const closeMock = vi.fn().mockResolvedValue({ ok: true });
    const verifyMock = vi.fn().mockResolvedValue({
      ok: true,
      bfHostUndefined: true,
      nonPersistentStore: true,
      bridgeAbsent: true,
    });
    const handle: NativePreviewWebViewHandle = {
      open: openMock,
      close: closeMock,
      verifyIsolation: verifyMock,
    };

    const blocked = await openIsolatedPreviewUrl(handle, { url: 'javascript:alert(1)', presentation: 'sheet' });
    expect(blocked.ok).toBe(false);
    expect(blocked.error).toBe(PREVIEW_SCHEME_DENIED);
    expect(openMock).not.toHaveBeenCalled();

    const allowed = await openIsolatedPreviewUrl(handle, { url: 'https://example.com/a', presentation: 'sheet' });
    expect(allowed.ok).toBe(true);
    expect(allowed.isolation?.bfHostUndefined).toBe(true);
    expect(verifyMock).toHaveBeenCalledTimes(1);

    verifyMock.mockResolvedValueOnce({
      ok: true,
      bfHostUndefined: false,
      nonPersistentStore: true,
      bridgeAbsent: true,
    });
    const violated = await openIsolatedPreviewUrl(handle, { url: 'https://example.com/b', presentation: 'split' });
    expect(violated.ok).toBe(false);
    expect(violated.error).toBe('PREVIEW_ISOLATION_VIOLATION');
    expect(closeMock).toHaveBeenCalledTimes(1);
  });
});

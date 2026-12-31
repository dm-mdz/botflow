import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { BrowserViewEventPayload } from '../rpc/host_bridge';
import { overlayGate } from '../bindings/overlay_gate.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import BrowserTab from '../components/workbench/workbench/BrowserTab.svelte';
import { mockHostBridge, mockRpcTransport } from './test_harness';

afterEach(() => {
  overlayGate.resetAll('route_change');
  overlayGate.setAutofillLocked(false);
  overlayGate.setBrowserTabVisible(false, 0);
  vi.useRealTimers();
});

describe('BF-522 UI: BrowserTab stage mask decoupling, native view state machine & destroy on delete', () => {
  it('TC-L1-02: hides native view in empty/fail/acl/lock states and shows neutral paused card (not safe mask) when modal opens with null capture', async () => {
    const viewEvListeners: Array<(ev: BrowserViewEventPayload) => void> = [];
    mockHostBridge({
      browserViewCaptureAndHide: vi.fn().mockResolvedValue(null),
      browserViewShowAndSyncBounds: vi.fn().mockResolvedValue(undefined),
      browserViewAction: vi.fn().mockResolvedValue({ ok: true, url: 'https://example.com' }),
      onBrowserViewEvent: (cb) => {
        viewEvListeners.push(cb);
        return () => {
          const idx = viewEvListeners.indexOf(cb);
          if (idx >= 0) viewEvListeners.splice(idx, 1);
        };
      },
    });
    mockRpcTransport(async () => ({ ok: true, result: { rules: [] } }));

    const view = render(BrowserTab, { projId: 7 });

    // 1. Initial un-navigated empty stage hides native view
    expect(overlayGate.shouldShowNativeBrowserView).toBe(false);
    expect(screen.getByTestId('browser-native-active')).toBeTruthy();

    // 2. Navigate to valid URL -> native view shown
    await fireEvent.input(screen.getByTestId('browser-url-input'), {
      target: { value: 'https://example.com' },
    });
    await fireEvent.submit(screen.getByTestId('browser-nav-form'));
    await waitFor(() => expect(overlayGate.shouldShowNativeBrowserView).toBe(true));

    // 3. Open modal overlay with null snapshot -> neutral paused notice, strictly NO safe mask text
    const release = overlayGate.acquire('modal:settings');
    await waitFor(() => {
      expect(overlayGate.shouldShowNativeBrowserView).toBe(false);
      expect(screen.getByTestId('browser-overlay-paused').textContent).toContain(
        '弹窗打开中，浏览画面已暂停',
      );
    });
    expect(screen.queryByTestId('browser-safe-mask')).toBeNull();
    expect(view.container.textContent).not.toContain('代填安全锁已激活');
    release();

    // 4. Real autofill lock -> safe mask shown & native view hidden
    overlayGate.setAutofillLocked(true);
    await waitFor(() => {
      expect(overlayGate.shouldShowNativeBrowserView).toBe(false);
      expect(screen.getByTestId('browser-safe-mask').textContent).toContain('代填安全锁已激活');
    });
    overlayGate.setAutofillLocked(false);

    // 5. Fail load event -> error card visible & native view hidden
    for (const fn of viewEvListeners) {
      fn({
        projId: 7,
        kind: 'fail',
        errorCode: -102,
        errorDescription: 'ERR_CONNECTION_REFUSED',
        url: 'https://example.com',
      });
    }
    await waitFor(() => {
      expect(overlayGate.shouldShowNativeBrowserView).toBe(false);
      expect(screen.getByTestId('browser-load-error-card')).toBeTruthy();
    });

    // 6. ACL blocked event -> blocked card visible & native view hidden
    for (const fn of viewEvListeners) {
      fn({
        projId: 7,
        kind: 'acl_blocked',
        url: 'https://evil.test',
        reason: 'ACL denied: *evil.test',
      });
    }
    await waitFor(() => {
      expect(overlayGate.shouldShowNativeBrowserView).toBe(false);
      expect(screen.getByTestId('browser-acl-blocked-stage')).toBeTruthy();
    });

    view.unmount();
  });

  it('TC-L1-06: displays 15-min manual takeover reminder without auto-unlocking and destroys view on project delete/archive', async () => {
    vi.useFakeTimers();
    const destroySpy = vi.fn().mockResolvedValue(undefined);
    mockHostBridge({ browserViewDestroy: destroySpy });
    mockRpcTransport(async () => ({ ok: true, result: { ok: true, rules: [] } }));

    const view = render(BrowserTab, { projId: 11 });
    await fireEvent.click(screen.getByTestId('toggle-human-takeover'));
    expect(screen.getByTestId('browser-takeover-lock-bar')).toBeTruthy();

    vi.advanceTimersByTime(900_000);
    await waitFor(() => {
      expect(screen.getByTestId('browser-takeover-reminder').textContent).toContain(
        '已人工接管超过 15 分钟',
      );
    });
    // Still in manual takeover until user explicitly returns control
    expect(screen.getByTestId('browser-takeover-lock-bar')).toBeTruthy();
    view.unmount();

    // Workspace delete / archive destroys browser view
    workspaceStore.projects = [
      {
        id: 11,
        projUid: 'p-11',
        name: 'Demo',
        description: '',
        workspacePath: '/tmp/p11',
        archived: false,
        managerBotId: null,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    await workspaceStore.archiveProject(11, true);
    expect(destroySpy).toHaveBeenCalledWith(11);
    await workspaceStore.deleteProject(11);
    expect(destroySpy).toHaveBeenCalledTimes(2);
  });

  it('QA-W2-05: preserves red ACL blocked card when follow-up ERR_FAILED (-2) arrives after acl_blocked, and still shows real network errors on retry', async () => {
    const viewEvListeners: Array<(ev: BrowserViewEventPayload) => void> = [];
    const navAction = vi.fn().mockImplementation(async (_projId: number, _action: string, url?: string) => {
      if (url?.includes('/redir-blocked')) {
        for (const fn of viewEvListeners) {
          fn({
            projId: 12,
            kind: 'acl_blocked',
            url: 'https://app.blocked.local/secret',
            reason: 'ACL denied: *blocked.local',
          });
          fn({
            projId: 12,
            kind: 'fail',
            errorCode: -2,
            errorDescription: 'ERR_FAILED',
            url: 'https://app.blocked.local/secret',
          });
        }
        return { ok: false, code: 'ACL_BLOCKED', error: 'ACL denied: *blocked.local' };
      }
      return { ok: true, url };
    });
    mockHostBridge({
      browserViewCaptureAndHide: vi.fn().mockResolvedValue(null),
      browserViewShowAndSyncBounds: vi.fn().mockResolvedValue(undefined),
      browserViewAction: navAction,
      onBrowserViewEvent: (cb) => {
        viewEvListeners.push(cb);
        return () => {
          const idx = viewEvListeners.indexOf(cb);
          if (idx >= 0) viewEvListeners.splice(idx, 1);
        };
      },
    });
    mockRpcTransport(async () => ({ ok: true, result: { rules: [] } }));

    const view = render(BrowserTab, { projId: 12 });

    // 1. Navigate to 302 redirect -> receives acl_blocked then follow-up fail (-2 ERR_FAILED)
    await fireEvent.input(screen.getByTestId('browser-url-input'), {
      target: { value: 'http://127.0.0.1:42810/redir-blocked' },
    });
    await fireEvent.submit(screen.getByTestId('browser-nav-form'));
    await waitFor(() => {
      expect(screen.getByTestId('browser-acl-blocked-stage')).toBeTruthy();
      expect(screen.getByTestId('browser-acl-blocked-stage').textContent).toContain(
        'https://app.blocked.local/secret',
      );
    });
    expect(screen.queryByTestId('browser-load-error-card')).toBeNull();
    expect(overlayGate.shouldShowNativeBrowserView).toBe(false);

    // 2. Subsequent user navigation to an allowed URL that hits a real network error (-102) clears ACL card and shows load error card
    await fireEvent.input(screen.getByTestId('browser-url-input'), {
      target: { value: 'http://127.0.0.1:1/' },
    });
    await fireEvent.submit(screen.getByTestId('browser-nav-form'));
    for (const fn of viewEvListeners) {
      fn({
        projId: 12,
        kind: 'fail',
        errorCode: -102,
        errorDescription: 'ERR_CONNECTION_REFUSED',
        url: 'http://127.0.0.1:1/',
      });
    }
    await waitFor(() => {
      expect(screen.getByTestId('browser-load-error-card')).toBeTruthy();
      expect(screen.queryByTestId('browser-acl-blocked-stage')).toBeNull();
    });
    view.unmount();
  });
});

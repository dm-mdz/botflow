import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';
import App from '../app/App.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import StorageSyncSubTab from '../components/settings/settings/StorageSyncSubTab.svelte';
import { mockHostBridge, mockRpcTransport } from './test_harness';

describe('BF-531 UI: startup preference replay, single-step zoom shortcut & project sync freeze notice', () => {
  it('TC-L1-29: replays zoomFactor & minimizeToTray on App mount and steps zoom by +10% once per Cmd/Ctrl+=', async () => {
    const zoomSpy = vi.fn().mockResolvedValue(undefined);
    const traySpy = vi.fn().mockResolvedValue(undefined);
    mockHostBridge({
      setZoomFactor: zoomSpy,
      setMinimizeToTray: traySpy,
    });
    mockRpcTransport(async () => ({ ok: true, result: { ok: true, items: [], projects: [], bots: [] } }));

    prefsStore.zoomFactor = 1.2;
    prefsStore.minimizeToTray = false;
    zoomSpy.mockClear();
    traySpy.mockClear();

    const view = render(App);
    await waitFor(() => {
      expect(zoomSpy).toHaveBeenCalledWith(1.2);
      expect(traySpy).toHaveBeenCalledWith(false);
    });

    // Reset to 1.0 and fire single Cmd+= -> must step strictly to 1.1 (never 1.2)
    prefsStore.zoomFactor = 1.0;
    await fireEvent.keyDown(window, { key: '=', metaKey: true });
    await waitFor(() => {
      expect(prefsStore.zoomFactor).toBe(1.1);
      expect(screen.getByTestId('font-size-toast').textContent).toContain('110%');
    });

    // Fire single Cmd+- -> must step strictly back to 1.0
    await fireEvent.keyDown(window, { key: '-', metaKey: true });
    await waitFor(() => {
      expect(prefsStore.zoomFactor).toBe(1.0);
    });

    prefsStore.minimizeToTray = true;
    view.unmount();
  });

  it('shows non-destructive freeze notice when project sync is turned off in StorageSyncSubTab', async () => {
    workspaceStore.projects = [
      {
        id: 3,
        projUid: 'proj-sec-3',
        name: '机密项目',
        description: '',
        workspacePath: '/sec',
        archived: false,
        managerBotId: null,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    let policyLoaded = false;
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.sync.policy_get') {
        policyLoaded = true;
        return { ok: true, result: { policies: [{ proj_uid: 'proj-sec-3', sync_enabled: true }] } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(StorageSyncSubTab);
    await waitFor(() => expect(policyLoaded).toBe(true));
    await new Promise((r) => setTimeout(r, 0));
    await fireEvent.click(screen.getByTestId('storage-sync-summary'));
    expect(screen.queryByTestId('sync-freeze-hint-3')).toBeNull();
    const toggle = screen.getByTestId('sync-toggle-3') as HTMLInputElement;
    await fireEvent.click(toggle);
    if (toggle.checked) {
      toggle.checked = false;
      await fireEvent.change(toggle);
    }
    await waitFor(() => {
      expect(screen.getByTestId('sync-freeze-hint-3').textContent).toContain(
        '已停用同步，其他设备副本不删除',
      );
    });
    view.unmount();
  });
});

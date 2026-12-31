import { render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { pluginsStore } from '../bindings/plugins.svelte';
import PluginManageCard from '../components/settings/plugins/PluginManageCard.svelte';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import { resetTestHarness } from './test_harness';

describe('S5b F03 D4-D5 UI unbacked control removal (PluginManageCard & iPad SettingsModal update gate)', () => {
  beforeEach(() => {
    resetTestHarness();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
  });

  afterEach(() => {
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('D4: PluginManageCard keeps real list/toggle/open/external/trust controls and removes unbacked local/remote save controls', () => {
    pluginsStore.loaded = true;
    pluginsStore.plugins = [
      {
        id: 'dao-code-flow',
        name: 'DAO Code Flow',
        version: '0.2.1',
        description: 'Loopback plugin',
        mode: 'loopback',
        hasCommand: true,
        origin: 'http://127.0.0.1:18080',
        entryUrl: 'http://127.0.0.1:18080/',
        enabled: true,
        trusted: true,
      },
      {
        id: 'untrusted-ext',
        name: 'Untrusted',
        version: '1.0.0',
        description: 'Untrusted plugin',
        mode: 'loopback',
        hasCommand: false,
        origin: 'http://127.0.0.1:3999',
        entryUrl: 'http://127.0.0.1:3999/',
        enabled: false,
        trusted: false,
      },
    ];

    const view = render(PluginManageCard);
    // Real controls intact
    expect(screen.getByTestId('plugin-list-refresh-btn')).toBeTruthy();
    expect(screen.getByTestId('plugin-open-dao-code-flow')).toBeTruthy();
    expect(screen.getByTestId('plugin-ext-open-dao-code-flow')).toBeTruthy();
    expect(screen.getByTestId('plugin-stop-dao-code-flow')).toBeTruthy();
    expect(screen.getByTestId('plugin-start-untrusted-ext')).toBeTruthy();
    expect(screen.getByTestId('plugin-untrusted-hint-untrusted-ext')).toBeTruthy();

    // Unbacked local/remote save controls completely absent
    expect(screen.queryByTestId('plugin-mode-control-dao-code-flow')).toBeNull();
    expect(screen.queryByTestId('plugin-mode-local-dao-code-flow')).toBeNull();
    expect(screen.queryByTestId('plugin-mode-remote-dao-code-flow')).toBeNull();
    expect(screen.queryByTestId('plugin-remote-save-dao-code-flow')).toBeNull();
    view.unmount();
  });

  it('D5: SettingsModal hides desktop-only update button on touch Tablet while preserving it on Desktop Electron', () => {
    // 1) Touch Tablet host (iPad) -> check-update & retry controls hidden
    (window as unknown as { bfHost?: unknown }).bfHost = {
      hostPlatform: 'ipad',
      isControlOnly: true,
    };
    const tabletView = render(SettingsModal, { open: true });
    expect(screen.queryByTestId('settings-check-update-btn')).toBeNull();
    expect(screen.queryByTestId('settings-update-retry-btn')).toBeNull();
    tabletView.unmount();

    // 2) Desktop Electron host -> check-update button rendered
    (window as unknown as { bfHost?: unknown }).bfHost = {
      hostPlatform: 'desktop',
      isControlOnly: false,
      checkAppUpdate: vi.fn(async () => ({ ok: true, latestVersion: '3.0.0' })),
    };
    const deskView = render(SettingsModal, { open: true });
    expect(screen.getByTestId('settings-check-update-btn')).toBeTruthy();
    deskView.unmount();
  });
});

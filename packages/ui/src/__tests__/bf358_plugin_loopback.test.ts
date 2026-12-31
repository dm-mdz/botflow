import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import App from '../app/App.svelte';
import { hostBridge, type PluginManifestSummary } from '../rpc/host_bridge';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import PluginFrameHeader from '../components/settings/plugins/PluginFrameHeader.svelte';
import PluginFramePane from '../components/settings/plugins/PluginFramePane.svelte';
import PluginManageCard from '../components/settings/plugins/PluginManageCard.svelte';
import { formatPluginModeLabel, toPluginViewItem } from '../components/settings/plugins/plugin_actions';
import { probeLoopbackHealth } from '../components/settings/plugins/plugin_frame_security';

describe('BF-358: C11 dao serve auto-launch, 401/200 health probe, ENOENT guidance & external browser', () => {
  afterEach(() => {
    vi.restoreAllMocks();
    delete window.bfHost;
    pluginsStore.plugins = [];
    pluginsStore.loaded = false;
    prefsStore.theme = 'light';
  });

  const daoCodeManifest: PluginManifestSummary = {
    id: 'dao-code-flow',
    name: 'dao · 研发流',
    version: '1.0.0',
    description: '本地托管研发流工作台',
    origin: 'http://127.0.0.1:18080',
    entryUrl: 'http://127.0.0.1:18080',
    mode: 'loopback',
    healthPath: '/api/health',
    hasCommand: true,
    icon: 'dao-code',
    enabled: true,
    trusted: true,
  };

  it('maps manifest fields, falls back safely when hostBridge.pluginLaunch is absent, and treats 200 & 401 as online', async () => {
    const viewItem = toPluginViewItem(daoCodeManifest);
    expect(viewItem.mode).toBe('loopback');
    expect(viewItem.healthPath).toBe('/api/health');
    expect(viewItem.hasCommand).toBe(true);
    expect(viewItem.icon).toBe('dao-code');
    expect(viewItem.status).toBe('running');
    expect(formatPluginModeLabel(viewItem)).toBe('本机托管 (loopback)');

    const opsView = toPluginViewItem({
      ...daoCodeManifest,
      id: 'dao-ops-flow',
      name: 'dao · 运营流',
      icon: 'dao-ops',
      healthPath: '/',
    });
    expect(opsView).toMatchObject({ icon: 'dao-ops', mode: 'loopback', healthPath: '/', hasCommand: true });
    const botflowView = toPluginViewItem({
      ...daoCodeManifest,
      id: 'dao-botflow',
      name: 'dao · 原则治理',
      icon: 'dao-botflow',
      healthPath: '/',
    });
    expect(botflowView).toMatchObject({ icon: 'dao-botflow', mode: 'loopback', healthPath: '/', hasCommand: true });

    const noHostRes = await hostBridge.pluginLaunch('dao-code-flow');
    expect(noHostRes).toEqual({ error: 'host bridge unavailable' });

    const fetchSpy = vi
      .spyOn(globalThis, 'fetch')
      .mockResolvedValueOnce(new Response(JSON.stringify({ ok: true }), { status: 200 }))
      .mockResolvedValueOnce(new Response('Unauthorized', { status: 401 }))
      .mockResolvedValueOnce(new Response('Server Error', { status: 500 }));

    expect(await probeLoopbackHealth(viewItem.url, viewItem.healthPath)).toBe('online');
    expect(await probeLoopbackHealth(viewItem.url, viewItem.healthPath)).toBe('online');
    expect(await probeLoopbackHealth(viewItem.url, viewItem.healthPath)).toBe('offline');
    expect(fetchSpy).toHaveBeenCalledWith(
      'http://127.0.0.1:18080/api/health',
      expect.objectContaining({ method: 'GET', cache: 'no-store' }),
    );
  });

  it('auto-launches command-hosted loopback plugin on offline probe, mounts real iframe with dynamic port, and opens same URL externally', async () => {
    vi.spyOn(globalThis, 'fetch').mockRejectedValue(new Error('ECONNREFUSED'));
    const launchedManifest: PluginManifestSummary = {
      ...daoCodeManifest,
      origin: 'http://127.0.0.1:45123',
      entryUrl: 'http://127.0.0.1:45123/',
    };
    const pluginLaunchSpy = vi.fn(async (_id: string) => ({
      pid: 4321,
      port: 45123,
      reused: false,
      origin: 'http://127.0.0.1:45123',
      entryUrl: 'http://127.0.0.1:45123/',
    }));
    const pluginListSpy = vi.fn(async () => [launchedManifest]);
    const openPathSpy = vi.fn(async (_target: string) => ({ ok: true }));
    window.bfHost = {
      pluginLaunch: pluginLaunchSpy,
      pluginList: pluginListSpy,
      openPathSafe: openPathSpy,
    };

    prefsStore.theme = 'dark';
    pluginsStore.plugins = [daoCodeManifest];
    pluginsStore.loaded = true;

    const frame = render(PluginFramePane, { pluginId: 'dao-code-flow' });

    await waitFor(() => {
      expect(pluginLaunchSpy).toHaveBeenCalledTimes(1);
      expect(pluginLaunchSpy).toHaveBeenCalledWith('dao-code-flow');
      expect(pluginListSpy).toHaveBeenCalled();
      const iframe = screen.getByTestId('plugin-frame-iframe') as HTMLIFrameElement;
      expect(iframe.src).toContain('http://127.0.0.1:45123/');
      expect(iframe.src).toContain('embed=1');
      expect(iframe.src).toContain('theme=dark');
    });

    const extBtn = screen.getByTestId('plugin-open-external-btn');
    expect(extBtn.classList.contains('is-primary')).toBe(true);
    expect(extBtn.textContent).toContain('在外部浏览器打开');
    await fireEvent.click(extBtn);
    expect(openPathSpy).toHaveBeenCalledWith('http://127.0.0.1:45123/');
    frame.unmount();

    openPathSpy.mockClear();
    const hdr = render(PluginFrameHeader, {
      plugin: toPluginViewItem(launchedManifest),
      isOnline: true,
      isOffline: false,
      onRefresh: () => {},
      onOpenExternal: (url: string) => {
        void openPathSpy(url);
      },
    });
    await fireEvent.click(screen.getByTestId('plugin-open-external-btn'));
    expect(openPathSpy).toHaveBeenCalledWith('http://127.0.0.1:45123/');
    hdr.unmount();

    openPathSpy.mockClear();
    const card = render(PluginManageCard);
    expect(screen.getByTestId('plugin-row-dao-code-flow').textContent).toContain('本机托管 (loopback)');
    const cardExt = screen.getByTestId('plugin-ext-open-dao-code-flow');
    await fireEvent.click(cardExt);
    expect(openPathSpy).toHaveBeenCalledWith('http://127.0.0.1:45123/');
    card.unmount();
  });

  it('shows clear dao CLI install guidance on ENOENT launch failure with zero static fallback and supports retry', async () => {
    vi.spyOn(globalThis, 'fetch').mockRejectedValue(new Error('ECONNREFUSED'));
    const pluginLaunchSpy = vi
      .fn(async (_id: string) => ({ error: 'spawn dao ENOENT' }));
    window.bfHost = { pluginLaunch: pluginLaunchSpy };

    pluginsStore.plugins = [daoCodeManifest];
    pluginsStore.loaded = true;

    const frame = render(PluginFramePane, { pluginId: 'dao-code-flow' });

    await waitFor(() => {
      expect(pluginLaunchSpy).toHaveBeenCalledTimes(1);
      expect(screen.getByTestId('plugin-offline-card')).toBeTruthy();
      expect(screen.getByTestId('plugin-state-error').textContent).toContain(
        '未检测到本机 dao 引擎，请先安装 dao CLI 并确认在 PATH 中后点击重试',
      );
      expect(screen.queryByTestId('plugin-frame-iframe')).toBeNull();
    });

    await fireEvent.click(screen.getByTestId('plugin-offline-refresh-btn'));
    await waitFor(() => {
      expect(pluginLaunchSpy).toHaveBeenCalledTimes(2);
    });
    frame.unmount();
  });

  it('re-invokes hostBridge.pluginLaunch on Refresh to sync latest dao-token and hides WorkbenchPane in full-width plugin view', async () => {
    // Even if port responds 200 OK (already occupied by external dao serve), first mount & refresh invoke pluginLaunch to sync token
    vi.spyOn(globalThis, 'fetch').mockResolvedValue(new Response('ok', { status: 200 }));
    const pluginLaunchSpy = vi.fn(async (_id: string) => ({
      pid: 7777,
      port: 18080,
      reused: true,
      origin: 'http://127.0.0.1:18080',
      entryUrl: 'http://127.0.0.1:18080/',
    }));
    window.bfHost = {
      pluginLaunch: pluginLaunchSpy,
      pluginList: async () => [daoCodeManifest],
    };

    pluginsStore.plugins = [daoCodeManifest];
    pluginsStore.loaded = true;

    const frame = render(PluginFramePane, { pluginId: 'dao-code-flow' });
    await waitFor(() => {
      expect(pluginLaunchSpy).toHaveBeenCalledTimes(1);
      expect(screen.getByTestId('plugin-frame-iframe')).toBeTruthy();
    });

    await fireEvent.click(screen.getByTestId('plugin-refresh-btn'));
    await waitFor(() => {
      expect(pluginLaunchSpy).toHaveBeenCalledTimes(2);
      const iframe = screen.getByTestId('plugin-frame-iframe') as HTMLIFrameElement;
      expect(iframe.src).toContain('r=2');
    });
    frame.unmount();

    // App hides WorkbenchPane & toggle button when activePane === 'plugin' even when workbenchOpen is true
    routerStore.activePluginId = 'dao-code-flow';
    routerStore.workbenchOpen = false;
    routerStore.navigate('chat');
    const appView = render(App);
    await fireEvent.click(screen.getByTestId('toggle-workbench-btn'));
    await waitFor(() => {
      expect(routerStore.workbenchOpen).toBe(true);
      expect(screen.getByTestId('workbench-pane')).toBeTruthy();
    });
    routerStore.navigate('plugin');
    await waitFor(() => {
      expect(screen.getByTestId('plugin-frame-pane')).toBeTruthy();
      expect(screen.queryByTestId('workbench-pane')).toBeNull();
      expect(screen.queryByTestId('toggle-workbench-btn')).toBeNull();
    });
    routerStore.navigate('chat');
    await waitFor(() => {
      expect(screen.getByTestId('toggle-workbench-btn')).toBeTruthy();
      expect(screen.getByTestId('workbench-pane')).toBeTruthy();
    });
    appView.unmount();
    routerStore.navigate('home');
    routerStore.workbenchOpen = false;
  });
});

import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  DEFAULT_GITHUB_REPO,
  buildReleasesUrl,
  checkLatestRelease,
  compareSemver,
  parseSemver,
  summarizeReleaseNotes,
} from '../lib/app_updater';
import { routerStore } from '../bindings/router.svelte';
import BotExecPermsPane from '../components/settings/settings/BotExecPermsPane.svelte';
import SecuritySettingsPane from '../components/settings/settings/SecuritySettingsPane.svelte';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import { mockRpcTransport } from './test_harness';

describe('Batch 2 Wave 1: BF-307 Local Engines, BF-302 Collapsed Proxy, BF-305 App Updater', () => {
  afterEach(() => {
    vi.restoreAllMocks();
    routerStore.settingsOpen = false;
    delete window.bfHost;
  });

  it('BF-307: unifies user-visible copy to 本地引擎 / 本地 AI 引擎与安装 / 可执行路径 / 一键安装', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.diag.harness') {
        return {
          ok: true,
          result: {
            items: [
              {
                vendor: 'claude',
                exe_name: 'claude',
                status: 'missing_cli',
                version: '-',
                installed: false,
              },
            ],
          },
        };
      }
      if (req.method === 'acct.env.check') return { ok: true, result: { conflicts: [] } };
      return { ok: true, result: { ok: true } };
    });

    const perms = render(BotExecPermsPane, { projId: 1 });
    const tab = screen.getByTestId('accounts-tab-harness');
    expect(tab.textContent?.trim()).toBe('本地引擎');

    await fireEvent.click(tab);
    await waitFor(() => {
      expect(screen.getByTestId('harness-row-claude')).toBeTruthy();
    });
    const card = screen.getByTestId('harness-install-card');
    expect(card.textContent).toContain('本地 AI 引擎与安装');
    expect(card.textContent).toContain('检测本机已安装的本地 AI 引擎与版本');
    expect(card.textContent).toContain('缺少本地引擎');
    expect(screen.getByTestId('harness-custom-path-toggle-claude').textContent?.trim()).toBe(
      '可执行路径',
    );
    expect(screen.getByTestId('harness-install-claude').textContent?.trim()).toBe('一键安装');
    expect(card.textContent).not.toContain('Agent 命令行探针');
    expect(card.textContent).not.toContain('一键安装 CLI');
    perms.unmount();
  });

  // BF-579: NetworkProgramsPane removed; SettingsModal exposes 6 tabs without direct-connect-card and SecuritySettingsPane holds local env rules.
  it('BF-347 & BF-484 & BF-579: SettingsModal removes Direct Connect tab while SecuritySettingsPane holds local env rules', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { ok: true, rules: [] } }));

    const view = render(SettingsModal, { open: true, initialSection: 'prefs' });
    expect(screen.queryByTestId('settings-nav-network')).toBeNull();
    expect(screen.queryByTestId('direct-connect-card')).toBeNull();
    expect(screen.queryByTestId('proxy-settings-details')).toBeNull();
    view.unmount();

    const secView = render(SecuritySettingsPane);
    expect(screen.getByTestId('settings-security-pane')).toBeTruthy();
    expect(screen.queryByTestId('remote-control-policy-toggle')).toBeNull();
    expect(secView.container.textContent).toContain('工作区目录');
    secView.unmount();
  });

  it('BF-305: app-updater parses/compares semver and handles up-to-date, update-available, and errors', async () => {
    expect(DEFAULT_GITHUB_REPO).toBe('dm-mdz/botflow');
    expect(buildReleasesUrl('dm-mdz/botflow')).toBe('https://github.com/dm-mdz/botflow/releases');

    expect(parseSemver('v3.1.2-beta.1')).toEqual({
      major: 3,
      minor: 1,
      patch: 2,
      prerelease: 'beta.1',
    });
    expect(compareSemver('v3.1.0', '3.0.0')).toBe(1);
    expect(compareSemver('3.0.0', 'v3.0.0')).toBe(0);
    expect(compareSemver('3.1.0-beta.1', '3.1.0')).toBe(-1);
    expect(compareSemver('3.1.0-beta.2', '3.1.0-beta.1')).toBe(1);
    expect(summarizeReleaseNotes('## Highlights\n- Added **Fast** mode\n- Fixed table borders')).toBe(
      'Highlights Added Fast mode Fixed table borders',
    );

    const upToDate = await checkLatestRelease('3.0.0', {
      fetchFn: vi.fn(async () =>
        new Response(
          JSON.stringify({
            tag_name: 'v3.0.0',
            html_url: 'https://github.com/dm-mdz/botflow/releases/tag/v3.0.0',
            body: 'Stable release',
          }),
          { status: 200 },
        ),
      ) as unknown as typeof fetch,
    });
    expect(upToDate).toMatchObject({ status: 'up-to-date', currentVersion: '3.0.0', latestVersion: '3.0.0' });

    const updateAvail = await checkLatestRelease('3.0.0', {
      fetchFn: vi.fn(async () =>
        new Response(
          JSON.stringify({
            tag_name: 'v3.2.0',
            html_url: 'https://github.com/dm-mdz/botflow/releases/tag/v3.2.0',
            body: '## v3.2.0\n- Brand new local engine support',
          }),
          { status: 200 },
        ),
      ) as unknown as typeof fetch,
    });
    expect(updateAvail).toMatchObject({
      status: 'update-available',
      currentVersion: '3.0.0',
      latestVersion: '3.2.0',
      releaseUrl: 'https://github.com/dm-mdz/botflow/releases/tag/v3.2.0',
      notes: 'v3.2.0 Brand new local engine support',
    });

    const netErr = await checkLatestRelease('3.0.0', {
      fetchFn: vi.fn(async () => {
        throw new Error('offline');
      }) as unknown as typeof fetch,
    });
    expect(netErr.status).toBe('error');
    expect(netErr.error).toContain('网络不可达');

    const notFound = await checkLatestRelease('3.0.0', {
      fetchFn: vi.fn(async () => new Response('', { status: 404 })) as unknown as typeof fetch,
    });
    expect(notFound.status).toBe('error');
  });

  it('BF-305: SettingsModal check-update button displays up-to-date, update-available download, and offline retry', async () => {
    const openExternal = vi.fn(async () => ({ ok: true }));
    const checkAppUpdate = vi
      .fn()
      .mockResolvedValueOnce({
        ok: true,
        provider: 'github',
        tagName: 'v3.0.0',
        htmlUrl: 'https://github.com/dm-mdz/botflow/releases/tag/v3.0.0',
        fallbackUrl: 'https://github.com/dm-mdz/botflow/releases',
      })
      .mockResolvedValueOnce({
        ok: true,
        provider: 'github',
        tagName: 'v3.2.0',
        htmlUrl: 'https://github.com/dm-mdz/botflow/releases/tag/v3.2.0',
        fallbackUrl: 'https://github.com/dm-mdz/botflow/releases',
        notes: 'New desktop enhancements',
      })
      .mockResolvedValueOnce({
        ok: false,
        provider: 'github',
        errorCode: 'network',
        error: 'network down',
      });
    window.bfHost = { checkAppUpdate, openPathSafe: openExternal };

    const fetchMock = vi.spyOn(globalThis, 'fetch').mockImplementation(async (input) => {
      const url = typeof input === 'string' ? input : input instanceof URL ? input.toString() : input.url;
      if (url.includes('api.github.com/repos/')) {
        throw new Error('Desktop SettingsModal must never fetch api.github.com from renderer');
      }
      return new Response(JSON.stringify({ ok: true, result: { enabled: false } }), { status: 200 });
    });

    routerStore.settingsOpen = true;
    const modal = render(SettingsModal, { open: true });

    // BF-346: compact refresh icon button with hover tooltip
    const checkBtn = screen.getByTestId('settings-check-update-btn');
    expect(checkBtn.getAttribute('aria-label')).toBe('检查更新');
    expect(checkBtn.querySelector('svg')).toBeTruthy();
    expect(screen.getByTestId('settings-check-update-tip').textContent?.trim()).toBe('检查更新');

    // 1. Up to date
    await fireEvent.click(checkBtn);
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('已是最新版本');
    });

    // 2. Update available + open external download URL via hostBridge
    await fireEvent.click(screen.getByTestId('settings-check-update-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('发现新版本 v3.2.0');
    });
    await fireEvent.click(screen.getByTestId('settings-update-download-btn'));
    expect(openExternal).toHaveBeenCalledWith(
      'https://github.com/dm-mdz/botflow/releases/tag/v3.2.0',
    );

    // 3. Offline error + retry
    await fireEvent.click(screen.getByTestId('settings-check-update-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('网络不可达');
      expect(screen.getByTestId('settings-update-retry-btn')).toBeTruthy();
    });

    expect(checkAppUpdate).toHaveBeenCalledTimes(3);
    expect(
      fetchMock.mock.calls.filter((c) => String(c[0]).includes('api.github.com')),
    ).toHaveLength(0);
    modal.unmount();
  });
});

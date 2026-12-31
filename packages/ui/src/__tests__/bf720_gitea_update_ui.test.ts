import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { checkLatestRelease } from '../lib/app_updater';
import { hostBridge } from '../rpc/host_bridge';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import { resetTestHarness } from './test_harness';

async function readUiFile(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

const LOCAL_RELEASES_URL = 'http://127.0.0.1:3000/acme/botflow/releases';
const LOCAL_TAG_URL = 'http://127.0.0.1:3000/acme/botflow/releases/tag/v3.0.1';

describe('BF-720 Desktop UI Local Gitea Update Adapter & Click-Only Flow (TC-UPD-D01..D06)', () => {
  beforeEach(() => {
    resetTestHarness();
    delete window.bfHost;
  });

  afterEach(() => {
    delete window.bfHost;
    vi.restoreAllMocks();
  });

  it('TC-UPD-D01: preserves local Gitea provider URL without GITHUB_HTTPS_RE rejection or GitHub synthesis', async () => {
    const res = await checkLatestRelease('3.0.0', {
      hostCheckFn: async () => ({
        ok: true,
        provider: 'gitea',
        tagName: 'v3.0.1',
        htmlUrl: LOCAL_TAG_URL,
        fallbackUrl: LOCAL_RELEASES_URL,
        notes: 'Local release notes',
      }),
    });
    expect(res).toEqual({
      status: 'update-available',
      provider: 'gitea',
      currentVersion: '3.0.0',
      latestVersion: '3.0.1',
      releaseUrl: LOCAL_TAG_URL,
      notes: 'Local release notes',
    });

    // When main omits untrusted htmlUrl, falls back ONLY to local fallbackUrl
    const fallbackOnly = await checkLatestRelease('3.0.0', {
      hostCheckFn: async () => ({
        ok: true,
        provider: 'gitea',
        tagName: 'v3.0.1',
        fallbackUrl: LOCAL_RELEASES_URL,
      }),
    });
    expect(fallbackOnly.releaseUrl).toBe(LOCAL_RELEASES_URL);
    expect(fallbackOnly.releaseUrl).not.toContain('github.com');
  });

  it('TC-UPD-D02: propagates config and redirect-blocked fail-closed without releaseUrl or open-releases link', async () => {
    const openPathSafe = vi.fn(async () => ({ ok: true }));
    const checkAppUpdate = vi
      .fn()
      .mockResolvedValueOnce({
        ok: false,
        provider: 'gitea',
        errorCode: 'config',
        error: '更新源配置无效',
      })
      .mockResolvedValueOnce({
        ok: false,
        provider: 'gitea',
        status: 302,
        errorCode: 'redirect-blocked',
        error: '更新源跳转已拦截',
      });
    window.bfHost = { hostPlatform: 'desktop', isControlOnly: false, checkAppUpdate, openPathSafe };

    const modal = render(SettingsModal, { open: true });

    await fireEvent.click(screen.getByTestId('settings-check-update-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('更新源配置无效');
    });
    expect(screen.queryByTestId('settings-update-open-releases-btn')).toBeNull();

    await fireEvent.click(screen.getByTestId('settings-update-retry-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('更新源跳转已拦截');
    });
    expect(screen.queryByTestId('settings-update-open-releases-btn')).toBeNull();
    expect(openPathSafe).not.toHaveBeenCalled();
    modal.unmount();
  });

  it('TC-UPD-D03: null/missing/rejected hostBridge.checkAppUpdate fails closed as ipc-unavailable with 0 renderer fetch and 0 GitHub links', async () => {
    const openPathSafe = vi.fn(async () => ({ ok: true }));
    const fetchSpy = vi.spyOn(globalThis, 'fetch').mockImplementation(async (input) => {
      const url = typeof input === 'string' ? input : input instanceof URL ? input.toString() : input.url;
      if (url.includes('github.com')) {
        throw new Error('Forbidden renderer GitHub fetch');
      }
      return new Response(JSON.stringify({ ok: true, result: { enabled: false } }), { status: 200 });
    });

    // 1) Missing checkAppUpdate
    window.bfHost = { hostPlatform: 'desktop', isControlOnly: false, openPathSafe };
    const missingRes = await checkLatestRelease('3.0.0');
    expect(missingRes).toMatchObject({
      status: 'error',
      errorCode: 'ipc-unavailable',
    });
    expect(missingRes.releaseUrl).toBeUndefined();

    // 2) Rejecting checkAppUpdate
    const rejecting = vi.fn(async () => {
      throw new Error('IPC channel closed');
    });
    window.bfHost = { hostPlatform: 'desktop', isControlOnly: false, checkAppUpdate: rejecting, openPathSafe };
    const modal = render(SettingsModal, { open: true });
    await fireEvent.click(screen.getByTestId('settings-check-update-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('更新通道不可用');
    });
    expect(screen.queryByTestId('settings-update-open-releases-btn')).toBeNull();

    // Retry still fails closed with 0 renderer GitHub fetches and 0 external opens
    await fireEvent.click(screen.getByTestId('settings-update-retry-btn'));
    await waitFor(() => {
      expect(rejecting).toHaveBeenCalledTimes(2);
    });
    expect(openPathSafe).not.toHaveBeenCalled();
    expect(fetchSpy.mock.calls.filter((c) => String(c[0]).includes('github.com'))).toHaveLength(0);
    modal.unmount();

    // 3) QA #40996 P1.2: malformed 403+URL IPC without boolean ok or valid provider -> ipc-unavailable (0 releaseUrl, 0 open-releases btn)
    const malformedPayloads = [
      { status: 403, htmlUrl: 'https://evil.example/phish', fallbackUrl: 'https://evil.example/releases' },
      { ok: false, status: 403, errorCode: 'login-required', fallbackUrl: 'https://evil.example/releases' },
      { ok: 'false', provider: 'gitea', status: 403, fallbackUrl: LOCAL_RELEASES_URL },
      { ok: true, tagName: 'v3.9.9', htmlUrl: 'https://evil.example/tag/v3.9.9' },
      { ok: false, provider: 'gitlab', status: 403, fallbackUrl: 'https://evil.example/releases' },
    ];
    for (const bad of malformedPayloads) {
      window.bfHost = {
        hostPlatform: 'desktop',
        isControlOnly: false,
        checkAppUpdate: vi.fn(async () => bad as never),
        openPathSafe,
      };
      expect(await hostBridge.checkAppUpdate('dm-mdz/botflow')).toBeNull();
      const directRes = await checkLatestRelease('3.0.0', {
        hostCheckFn: async () => bad as never,
      });
      expect(directRes).toMatchObject({ status: 'error', errorCode: 'ipc-unavailable' });
      expect(directRes.releaseUrl).toBeUndefined();
      expect(directRes.provider).toBeUndefined();
    }

    // Malformed 403+URL through SettingsModal renders ipc-unavailable with 0 open-releases link
    window.bfHost = {
      hostPlatform: 'desktop',
      isControlOnly: false,
      checkAppUpdate: vi.fn(async () => ({ status: 403, htmlUrl: 'https://evil.example/phish' }) as never),
      openPathSafe,
    };
    const badModal = render(SettingsModal, { open: true });
    await fireEvent.click(screen.getByTestId('settings-check-update-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('更新通道不可用');
    });
    expect(screen.queryByTestId('settings-update-open-releases-btn')).toBeNull();
    expect(openPathSafe).not.toHaveBeenCalled();
    badModal.unmount();

    // Valid unconfigured fail-closed config error without provider still renders config error with 0 releaseUrl
    window.bfHost = {
      hostPlatform: 'desktop',
      isControlOnly: false,
      checkAppUpdate: vi.fn(async () => ({ ok: false, errorCode: 'config' as const, error: '更新源配置无效' })),
      openPathSafe,
    };
    const uncfgRes = await checkLatestRelease('3.0.0');
    expect(uncfgRes).toMatchObject({ status: 'error', errorCode: 'config', error: '更新源配置无效' });
    expect(uncfgRes.releaseUrl).toBeUndefined();
  });

  it('TC-UPD-D04: enforces strict tag_name-only SemVer and +build metadata equality', async () => {
    // Offline fetchFn: name-only without tag_name -> invalid-version
    const nameOnly = await checkLatestRelease('3.0.0', {
      fetchFn: vi.fn(async () =>
        new Response(JSON.stringify({ name: 'v3.0.1', html_url: 'https://github.com/dm-mdz/botflow/releases/tag/v3.0.1' }), { status: 200 }),
      ) as unknown as typeof fetch,
    });
    expect(nameOnly).toMatchObject({ status: 'error', errorCode: 'invalid-version' });

    // Malformed tag_name -> invalid-version
    const malformed = await checkLatestRelease('3.0.0', {
      hostCheckFn: async () => ({
        ok: true,
        provider: 'gitea',
        tagName: 'not-semver',
        fallbackUrl: LOCAL_RELEASES_URL,
      }),
    });
    expect(malformed).toMatchObject({ status: 'error', errorCode: 'invalid-version' });

    // v3.0.0+51163d05 vs 3.0.0 -> up-to-date
    const buildEq = await checkLatestRelease('3.0.0', {
      hostCheckFn: async () => ({
        ok: true,
        provider: 'gitea',
        tagName: 'v3.0.0+51163d05',
        fallbackUrl: LOCAL_RELEASES_URL,
      }),
    });
    expect(buildEq).toMatchObject({ status: 'up-to-date', latestVersion: '3.0.0+51163d05' });

    // v3.0.0-rc3 vs 3.0.0 -> up-to-date
    const prerelease = await checkLatestRelease('3.0.0', {
      hostCheckFn: async () => ({
        ok: true,
        provider: 'gitea',
        tagName: 'v3.0.0-rc3',
        fallbackUrl: LOCAL_RELEASES_URL,
      }),
    });
    expect(prerelease).toMatchObject({ status: 'up-to-date', latestVersion: '3.0.0-rc3' });

    // v3.0.1 vs 3.0.0 -> update-available (lowercase v only, 1:1 with Portable Dart)
    const newer = await checkLatestRelease('3.0.0', {
      hostCheckFn: async () => ({
        ok: true,
        provider: 'gitea',
        tagName: 'v3.0.1',
        htmlUrl: LOCAL_TAG_URL,
        fallbackUrl: LOCAL_RELEASES_URL,
      }),
    });
    expect(newer).toMatchObject({ status: 'update-available', latestVersion: '3.0.1', releaseUrl: LOCAL_TAG_URL });

    // Uppercase V, >2147483647 segment overflow (1:1 with Dart), and empty prerelease/build identifiers rejected as invalid-version
    const maxSeg = await checkLatestRelease('3.0.0', {
      hostCheckFn: async () => ({
        ok: true,
        provider: 'gitea',
        tagName: 'v2147483647.0.0',
        fallbackUrl: LOCAL_RELEASES_URL,
      }),
    });
    expect(maxSeg).toMatchObject({ status: 'update-available', latestVersion: '2147483647.0.0' });

    for (const badTag of [
      'V3.0.1',
      'V3.0.1-rc.1',
      'v2147483648.0.0',
      'v0.2147483648.0',
      'v0.0.2147483648',
      'v9223372036854775808.0.0',
      '1.0.0-',
      '1.0.0-alpha..1',
      '1.0.0-.alpha',
      'v3.0.1-',
      'v3.0.1-.',
      'v3.0.1+',
    ]) {
      const bad = await checkLatestRelease('3.0.0', {
        hostCheckFn: async () => ({
          ok: true,
          provider: 'gitea',
          tagName: badTag,
          fallbackUrl: LOCAL_RELEASES_URL,
        }),
      });
      expect(bad).toMatchObject({ status: 'error', errorCode: 'invalid-version' });
    }
  });

  it('TC-UPD-D05: 403 login-required renders localized copy, 0 auto-open, click-only open-releases, retry recovery, and rate-limited separation', async () => {
    const openPathSafe = vi.fn(async () => ({ ok: true }));
    const checkAppUpdate = vi
      .fn()
      .mockResolvedValueOnce({
        ok: false,
        provider: 'gitea',
        status: 403,
        errorCode: 'login-required',
        fallbackUrl: LOCAL_RELEASES_URL,
        error: 'HTTP 403',
      })
      .mockResolvedValueOnce({
        ok: false,
        provider: 'gitea',
        status: 429,
        errorCode: 'rate-limited',
        fallbackUrl: LOCAL_RELEASES_URL,
        error: 'HTTP 429',
      })
      .mockResolvedValueOnce({
        ok: true,
        provider: 'gitea',
        tagName: 'v3.0.0',
        htmlUrl: LOCAL_RELEASES_URL,
        fallbackUrl: LOCAL_RELEASES_URL,
      });
    window.bfHost = { hostPlatform: 'desktop', isControlOnly: false, checkAppUpdate, openPathSafe };

    const modal = render(SettingsModal, { open: true });

    // Preserve BF-346 compact refresh icon
    const refreshBtn = screen.getByTestId('settings-check-update-btn');
    expect(refreshBtn.querySelector('svg')).toBeTruthy();

    // 1) 403 login-required -> localized copy + 0 auto-open + stacked full-width error msg (QA #40996 P2 single-line wrap fix)
    await fireEvent.click(refreshBtn);
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('需要登录本地版本源');
    });
    expect(openPathSafe).not.toHaveBeenCalled();
    const errRow = screen.getByTestId('settings-update-status');
    const errMsgEl = errRow.querySelector('.bf-upd-err-msg');
    expect(errMsgEl?.textContent?.trim()).toBe('需要登录本地版本源');
    const settingsModalCss = await readUiFile('src/components/settings/settings/settings_modal.css');
    expect(settingsModalCss).toMatch(/\.bf-set\s+\.bf-upd-err\s*\{[^}]*flex-direction:\s*column/s);

    // Explicit click-only open releases button -> opens ONLY trusted local releases URL once
    const openBtn = screen.getByTestId('settings-update-open-releases-btn');
    await fireEvent.click(openBtn);
    expect(openPathSafe).toHaveBeenCalledTimes(1);
    expect(openPathSafe).toHaveBeenCalledWith(LOCAL_RELEASES_URL);

    // 2) 429 rate-limited -> separate rate-limited copy, no login open button
    await fireEvent.click(screen.getByTestId('settings-update-retry-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('请求过于频繁');
    });
    expect(screen.queryByTestId('settings-update-open-releases-btn')).toBeNull();

    // 3) Retry recovers cleanly on subsequent success
    await fireEvent.click(screen.getByTestId('settings-update-retry-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-update-status').textContent).toContain('已是最新版本');
    });
    expect(openPathSafe).toHaveBeenCalledTimes(1);
    modal.unmount();
  });

  it('TC-UPD-D06: offline explicit GitHub fetchFn path blocks 3xx & preserves separate android_tablet hidden assertion (D5 untouched)', async () => {
    const redirFetch = vi.fn(async () => new Response(null, { status: 302 })) as unknown as typeof fetch;
    const redirRes = await checkLatestRelease('3.0.0', { fetchFn: redirFetch });
    expect(redirRes).toMatchObject({ status: 'error', provider: 'github', errorCode: 'redirect-blocked' });
    expect(redirRes.releaseUrl).toBeUndefined();
    expect(redirFetch).toHaveBeenCalledTimes(1);

    // Separate android_tablet hidden-state assertion (tracked separately from untouched bf685_f03_ui_guards D5)
    window.bfHost = { hostPlatform: 'android_tablet', isControlOnly: true };
    const tabletView = render(SettingsModal, { open: true });
    expect(screen.queryByTestId('settings-check-update-btn')).toBeNull();
    expect(screen.queryByTestId('settings-update-open-releases-btn')).toBeNull();
    expect(screen.queryByTestId('settings-update-retry-btn')).toBeNull();
    tabletView.unmount();
  });
});

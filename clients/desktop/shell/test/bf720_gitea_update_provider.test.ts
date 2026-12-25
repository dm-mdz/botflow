import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { EventEmitter } from 'node:events';
import { describe, expect, it, vi } from 'vitest';
import {
  checkConfiguredLatestRelease,
  IPC_CHANNELS,
  registerIpcHandlers,
  type ShellBridgeHandlers,
} from '../common/ipc-bridge.js';
import { bootstrapShell } from '../common/main.js';
import type { AppLike, BrowserWindowLike, PlatformAdapter } from '../common/index.js';

const LOCAL_GITEA_ENV: NodeJS.ProcessEnv = {
  BOTFLOW_UPDATE_PROVIDER: 'gitea',
  BOTFLOW_UPDATE_BASE_URL: 'http://127.0.0.1:3000',
  BOTFLOW_UPDATE_REPO: 'acme/botflow',
};

describe('BF-720 Desktop Shell Local Gitea Update Provider (TC-UPD-D01, D02, D04, D05, D06)', () => {
  it('TC-UPD-D01: enforces local Gitea origin lock, redirect=manual, credentials=omit, ignores renderer repo, and validates html_url', async () => {
    const calls: Array<{ url: string; init?: RequestInit }> = [];
    const mockFetch = vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
      calls.push({ url: String(input), init });
      return new Response(
        JSON.stringify({
          tag_name: 'v3.0.1',
          html_url: 'http://127.0.0.1:3000/acme/botflow/releases/tag/v3.0.1',
          body: 'Local Gitea build',
        }),
        { status: 200 },
      );
    }) as unknown as typeof fetch;

    const okRes = await checkConfiguredLatestRelease('evil/override', LOCAL_GITEA_ENV, mockFetch);
    expect(okRes).toEqual({
      ok: true,
      provider: 'gitea',
      tagName: 'v3.0.1',
      htmlUrl: 'http://127.0.0.1:3000/acme/botflow/releases/tag/v3.0.1',
      fallbackUrl: 'http://127.0.0.1:3000/acme/botflow/releases',
      notes: 'Local Gitea build',
    });
    expect(calls).toHaveLength(1);
    expect(calls[0]?.url).toBe('http://127.0.0.1:3000/api/v1/repos/acme/botflow/releases/latest');
    expect(calls[0]?.init?.redirect).toBe('manual');
    expect(calls[0]?.init?.credentials).toBe('omit');
    const hdrs = (calls[0]?.init?.headers ?? {}) as Record<string, string>;
    expect(hdrs.Accept).toBe('application/json');
    expect(hdrs['User-Agent']).toBe('BotFlow');
    expect(hdrs.Authorization).toBeUndefined();
    expect(hdrs.Cookie).toBeUndefined();

    // Reject cross-origin / GitHub / path-traversal / credential html_url back to local fallbackUrl
    for (const badUrl of [
      'https://github.com/acme/botflow/releases/tag/v3.0.1',
      'http://127.0.0.1:3000/other/repo/releases/tag/v3.0.1',
      'http://127.0.0.1:3000/acme/botflow/../../evil',
      'http://127.0.0.1:3000/acme/botflow/%2e%2e/evil',
      'http://user:pass@127.0.0.1:3000/acme/botflow/releases/tag/v3.0.1',
    ]) {
      const badUrlFetch = vi.fn(async () =>
        new Response(JSON.stringify({ tag_name: 'v3.0.1', html_url: badUrl }), { status: 200 }),
      ) as unknown as typeof fetch;
      const res = await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, badUrlFetch);
      expect(res.ok).toBe(true);
      expect(res.htmlUrl).toBeUndefined();
      expect(res.fallbackUrl).toBe('http://127.0.0.1:3000/acme/botflow/releases');
    }
  });

  it('TC-UPD-D02: fails closed before I/O on invalid config and blocks 3xx/opaqueredirect before follow', async () => {
    const fetchSpy = vi.fn(async () => new Response('', { status: 200 })) as unknown as typeof fetch;

    const badEnvs: NodeJS.ProcessEnv[] = [
      { BOTFLOW_UPDATE_PROVIDER: 'gitlab' },
      { BOTFLOW_UPDATE_REPO: '../evil' },
      { BOTFLOW_UPDATE_PROVIDER: 'github', BOTFLOW_UPDATE_REPO: '../evil' },
      { BOTFLOW_UPDATE_PROVIDER: 'gitea', BOTFLOW_UPDATE_REPO: 'acme/botflow' },
      { BOTFLOW_UPDATE_PROVIDER: 'gitea', BOTFLOW_UPDATE_BASE_URL: 'http://127.0.0.1:3000/sub', BOTFLOW_UPDATE_REPO: 'acme/botflow' },
      { BOTFLOW_UPDATE_PROVIDER: 'gitea', BOTFLOW_UPDATE_BASE_URL: 'http://u:p@127.0.0.1:3000', BOTFLOW_UPDATE_REPO: 'acme/botflow' },
      { BOTFLOW_UPDATE_PROVIDER: 'gitea', BOTFLOW_UPDATE_BASE_URL: 'http://127.0.0.1:3000?x=1', BOTFLOW_UPDATE_REPO: 'acme/botflow' },
      { BOTFLOW_UPDATE_PROVIDER: 'gitea', BOTFLOW_UPDATE_BASE_URL: 'file:///tmp', BOTFLOW_UPDATE_REPO: 'acme/botflow' },
      { BOTFLOW_UPDATE_PROVIDER: 'gitea', BOTFLOW_UPDATE_BASE_URL: 'http://127.0.0.1:3000', BOTFLOW_UPDATE_REPO: '../evil' },
      { BOTFLOW_UPDATE_PROVIDER: 'gitea', BOTFLOW_UPDATE_BASE_URL: 'http://127.0.0.1:3000' },
    ];
    for (const env of badEnvs) {
      const res = await checkConfiguredLatestRelease('dm-mdz/botflow', env, fetchSpy);
      expect(res.ok).toBe(false);
      expect(res.errorCode).toBe('config');
      expect(res.fallbackUrl).toBeUndefined();
      expect(res.htmlUrl).toBeUndefined();
    }
    expect(fetchSpy).not.toHaveBeenCalled();

    // 3xx redirect blocked before any follow-up call
    const redir302 = vi.fn(async () =>
      new Response(null, { status: 302, headers: { location: 'https://github.com/evil' } }),
    ) as unknown as typeof fetch;
    const r302 = await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, redir302);
    expect(r302).toMatchObject({ ok: false, provider: 'gitea', status: 302, errorCode: 'redirect-blocked' });
    expect(r302.fallbackUrl).toBeUndefined();
    expect(redir302).toHaveBeenCalledTimes(1);

    // opaqueredirect blocked
    const opaqueFetch = vi.fn(async () => ({
      type: 'opaqueredirect',
      status: 0,
      ok: false,
      url: '',
      headers: new Headers(),
    })) as unknown as typeof fetch;
    const rOpaque = await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, opaqueFetch);
    expect(rOpaque).toMatchObject({ ok: false, provider: 'gitea', errorCode: 'redirect-blocked' });
    expect(rOpaque.fallbackUrl).toBeUndefined();
    expect(opaqueFetch).toHaveBeenCalledTimes(1);

    // Unexpected cross-origin resp.url blocked
    const crossOriginFetch = vi.fn(async () => ({
      type: 'basic',
      status: 200,
      ok: true,
      url: 'https://evil.example/api/v1/repos/acme/botflow/releases/latest',
      headers: new Headers(),
      json: async () => ({ tag_name: 'v3.0.1' }),
    })) as unknown as typeof fetch;
    const rCross = await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, crossOriginFetch);
    expect(rCross).toMatchObject({ ok: false, provider: 'gitea', errorCode: 'redirect-blocked' });
    expect(rCross.fallbackUrl).toBeUndefined();
  });

  it('TC-UPD-D04: enforces strict tag_name-only SemVer without name fallback and preserves +build', async () => {
    const nameOnlyFetch = vi.fn(async () =>
      new Response(JSON.stringify({ name: 'v3.0.1', html_url: 'http://127.0.0.1:3000/acme/botflow/releases/tag/v3.0.1' }), { status: 200 }),
    ) as unknown as typeof fetch;
    expect(await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, nameOnlyFetch)).toMatchObject({
      ok: false,
      provider: 'gitea',
      errorCode: 'invalid-version',
      fallbackUrl: 'http://127.0.0.1:3000/acme/botflow/releases',
    });

    const malformedTagFetch = vi.fn(async () =>
      new Response(JSON.stringify({ tag_name: 'release-latest' }), { status: 200 }),
    ) as unknown as typeof fetch;
    expect(await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, malformedTagFetch)).toMatchObject({
      ok: false,
      provider: 'gitea',
      errorCode: 'invalid-version',
    });

    const buildMetaFetch = vi.fn(async () =>
      new Response(JSON.stringify({ tag_name: 'v3.0.0+51163d05' }), { status: 200 }),
    ) as unknown as typeof fetch;
    expect(await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, buildMetaFetch)).toMatchObject({
      ok: true,
      provider: 'gitea',
      tagName: 'v3.0.0+51163d05',
    });

    // QA #40996 / R1224-223258 P2 SemVer alignment (1:1 with Dart): lowercase v only, <= 2147483647 per segment, non-empty prerelease/build
    const maxSegFetch = vi.fn(async () =>
      new Response(JSON.stringify({ tag_name: 'v2147483647.0.1-rc.1+51163d05' }), { status: 200 }),
    ) as unknown as typeof fetch;
    expect(await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, maxSegFetch)).toMatchObject({
      ok: true,
      provider: 'gitea',
      tagName: 'v2147483647.0.1-rc.1+51163d05',
    });
    for (const badTag of [
      'V3.0.1',
      'V3.0.1-rc.1+51163d05',
      'v2147483648.0.0',
      'v0.2147483648.0',
      'v0.0.2147483648',
      'v9223372036854775808.0.0',
      '1.0.0-',
      '1.0.0-alpha..1',
      '1.0.0-.alpha',
      'v3.0.1-',
      'v3.0.1-.',
      'v3.0.1-alpha.',
      'v3.0.1+',
      'v3.0.1+.',
    ]) {
      const badTagFetch = vi.fn(async () =>
        new Response(JSON.stringify({ tag_name: badTag }), { status: 200 }),
      ) as unknown as typeof fetch;
      expect(await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, badTagFetch)).toMatchObject({
        ok: false,
        provider: 'gitea',
        errorCode: 'invalid-version',
      });
    }
  });

  it('TC-UPD-D05: classifies 403/401 as login-required and 429 or 403+x-ratelimit-remaining:0 as rate-limited', async () => {
    const f403 = vi.fn(async () =>
      new Response(JSON.stringify({ message: 'Only signed in user is allowed to call APIs.' }), { status: 403 }),
    ) as unknown as typeof fetch;
    expect(await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, f403)).toEqual({
      ok: false,
      provider: 'gitea',
      fallbackUrl: 'http://127.0.0.1:3000/acme/botflow/releases',
      status: 403,
      errorCode: 'login-required',
      error: 'HTTP 403',
    });

    const f401 = vi.fn(async () => new Response('', { status: 401 })) as unknown as typeof fetch;
    expect(await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, f401)).toMatchObject({
      ok: false,
      status: 401,
      errorCode: 'login-required',
      fallbackUrl: 'http://127.0.0.1:3000/acme/botflow/releases',
    });

    const f403Rl = vi.fn(async () =>
      new Response('', { status: 403, headers: { 'x-ratelimit-remaining': '0' } }),
    ) as unknown as typeof fetch;
    expect(await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, f403Rl)).toMatchObject({
      ok: false,
      status: 403,
      errorCode: 'rate-limited',
    });

    const f429 = vi.fn(async () => new Response('', { status: 429 })) as unknown as typeof fetch;
    expect(await checkConfiguredLatestRelease(undefined, LOCAL_GITEA_ENV, f429)).toMatchObject({
      ok: false,
      status: 429,
      errorCode: 'rate-limited',
    });
  });

  it('TC-UPD-D06: unset/empty provider defaults to github + dm-mdz/botflow, explicit github honors BOTFLOW_GITHUB_REPO, and invalid provider still fails closed', async () => {
    const defaultUrls: string[] = [];
    const defaultFetch = vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
      defaultUrls.push(String(input));
      expect(init?.redirect).toBe('manual');
      expect(init?.credentials).toBe('omit');
      return new Response(
        JSON.stringify({
          tag_name: 'v3.0.1',
          html_url: 'https://github.com/dm-mdz/botflow/releases/tag/v3.0.1',
        }),
        { status: 200 },
      );
    }) as unknown as typeof fetch;

    for (const defaultEnv of [{}, { BOTFLOW_UPDATE_PROVIDER: '   ' }] as NodeJS.ProcessEnv[]) {
      const defRes = await checkConfiguredLatestRelease(undefined, defaultEnv, defaultFetch);
      expect(defRes).toEqual({
        ok: true,
        provider: 'github',
        tagName: 'v3.0.1',
        htmlUrl: 'https://github.com/dm-mdz/botflow/releases/tag/v3.0.1',
        fallbackUrl: 'https://github.com/dm-mdz/botflow/releases',
      });
    }
    expect(defaultUrls).toEqual([
      'https://api.github.com/repos/dm-mdz/botflow/releases/latest',
      'https://api.github.com/repos/dm-mdz/botflow/releases/latest',
    ]);

    const seenUrls: string[] = [];
    const mockFetch = vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
      seenUrls.push(String(input));
      expect(init?.redirect).toBe('manual');
      expect(init?.credentials).toBe('omit');
      return new Response(
        JSON.stringify({
          tag_name: 'v3.0.0',
          html_url: 'https://github.com/oss-org/botflow/releases/tag/v3.0.0',
        }),
        { status: 200 },
      );
    }) as unknown as typeof fetch;

    const ghRes = await checkConfiguredLatestRelease(
      'ignored/when-env-set',
      {
        BOTFLOW_UPDATE_PROVIDER: 'github',
        BOTFLOW_UPDATE_BASE_URL: 'http://127.0.0.1:3000',
        BOTFLOW_GITHUB_REPO: 'oss-org/botflow',
      },
      mockFetch,
    );
    expect(seenUrls).toEqual(['https://api.github.com/repos/oss-org/botflow/releases/latest']);
    expect(ghRes).toEqual({
      ok: true,
      provider: 'github',
      tagName: 'v3.0.0',
      htmlUrl: 'https://github.com/oss-org/botflow/releases/tag/v3.0.0',
      fallbackUrl: 'https://github.com/oss-org/botflow/releases',
    });

    // registerIpcHandlers default fallback (when h.checkAppUpdate omitted) fails closed on bad env without GitHub fallback
    const prevProv = process.env.BOTFLOW_UPDATE_PROVIDER;
    try {
      process.env.BOTFLOW_UPDATE_PROVIDER = 'invalid-prov';
      const handlers = new Map<string, (ev: unknown, ...args: unknown[]) => unknown>();
      const stub: ShellBridgeHandlers = {
        openFileDialog: async () => [],
        openDirDialog: async () => null,
        openPathSafe: async () => ({ ok: true }),
        getStorageDirInfo: async () => ({ currentDir: '/tmp', defaultDir: '/tmp', isCustom: false }),
        setStorageDirPref: async () => ({ ok: true, needsRestart: false }),
        setZoomFactor: async () => {},
        setMinimizeToTray: async () => {},
        browserViewCaptureAndHide: async () => null,
        browserViewShowAndSyncBounds: async () => {},
        browserViewNavigate: async () => ({ ok: true }),
        browserViewAutofill: async () => ({ filled: 0 }),
        browserViewDestroy: async () => {},
        pluginList: async () => [],
        pluginEnable: async () => ({ ok: true }),
        pluginLaunch: async () => ({}),
        pluginStop: async () => {},
        windowChromeAction: async () => {},
        getWindowChromeStyle: () => 'mac',
      };
      registerIpcHandlers({ handle: (ch, fn) => { handlers.set(ch, fn); } }, stub);
      const res = await handlers.get(IPC_CHANNELS.checkAppUpdate)?.({}, 'dm-mdz/botflow');
      expect(res).toMatchObject({ ok: false, errorCode: 'config' });
    } finally {
      if (prevProv === undefined) delete process.env.BOTFLOW_UPDATE_PROVIDER;
      else process.env.BOTFLOW_UPDATE_PROVIDER = prevProv;
    }
  });

  it('TC-UPD-D01/main: bootstrapShell wires app:checkUpdate through checkConfiguredLatestRelease with deps.env & deps.updateFetchFn', async () => {
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-upd-main-'));
    try {
      const ipcHandlers = new Map<string, (...a: unknown[]) => unknown>();
      const app: AppLike = {
        requestSingleInstanceLock: () => true,
        getPath: () => tmpDir,
        quit: vi.fn(),
        on: vi.fn(),
      };
      const win: BrowserWindowLike = {
        webContents: {
          send: vi.fn(),
          setZoomFactor: vi.fn(),
          getZoomFactor: () => 1,
          getURL: () => '',
          loadURL: vi.fn(),
          capturePage: vi.fn(async () => ({})),
          executeJavaScript: vi.fn(async () => undefined),
        },
        show: vi.fn(),
        focus: vi.fn(),
        hide: vi.fn(),
        minimize: vi.fn(),
        maximize: vi.fn(),
        unmaximize: vi.fn(),
        isMaximized: () => false,
        isMinimized: () => false,
        restore: vi.fn(),
        close: vi.fn(),
        destroy: vi.fn(),
        on: vi.fn(),
      };
      const adapter: PlatformAdapter = {
        chromeStyle: 'mac',
        coreBinaryName: 'botflow-core',
        trayIconRelPath: 'tray.png',
        supportsTray: () => false,
        prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }),
        resolveCoreBinaryPath: () => path.join(tmpDir, 'botflow-core'),
        buildWindowOptions: () => ({
          width: 1200,
          height: 800,
          minWidth: 900,
          minHeight: 600,
          title: 'BotFlow',
          backgroundColor: '#181818',
          webPreferences: {
            preload: path.join(tmpDir, 'preload.cjs'),
            contextIsolation: true,
            nodeIntegration: false,
            sandbox: true,
            webSecurity: true,
            allowRunningInsecureContent: false,
            backgroundThrottling: true,
          },
        }),
        attachWindowEvents: vi.fn(),
        onTrayClick: vi.fn(),
      };
      const updateFetchFn = vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
        expect(String(input)).toBe('http://127.0.0.1:3000/api/v1/repos/acme/botflow/releases/latest');
        expect(init?.redirect).toBe('manual');
        expect(init?.credentials).toBe('omit');
        return new Response('', { status: 403 });
      }) as unknown as typeof fetch;

      const shell = bootstrapShell({
        app,
        ipcMain: { handle: (ch, fn) => { ipcHandlers.set(ch, fn); } },
        createWindow: () => win,
        createView: vi.fn() as never,
        createTray: () => null,
        buildMenu: () => null,
        showErrorBox: vi.fn(),
        openFileDialog: async () => [],
        openDirDialog: async () => null,
        openExternalPath: async () => {},
        resourcesDir: tmpDir,
        preloadPath: path.join(tmpDir, 'preload.cjs'),
        uiEntryUrl: 'file:///ui/index.html',
        env: LOCAL_GITEA_ENV,
        argv: ['--isolated', '--data-dir', path.join(tmpDir, 'data')],
        adapter,
        skipManifestCheck: true,
        disableBrowserBridge: true,
        updateFetchFn,
        spawnCoreFn: () => {
          const ee = new EventEmitter();
          return Object.assign(ee, {
            pid: 99991,
            stdin: { write: vi.fn(), end: vi.fn() },
            stdout: new EventEmitter(),
            stderr: new EventEmitter(),
            kill: vi.fn(() => { ee.emit('exit', 0, null); return true; }),
          }) as never;
        },
      });
      expect(shell).not.toBeNull();
      const handler = ipcHandlers.get(IPC_CHANNELS.checkAppUpdate)!;
      const res = await handler({}, 'evil/ignored-repo');
      expect(res).toEqual({
        ok: false,
        provider: 'gitea',
        fallbackUrl: 'http://127.0.0.1:3000/acme/botflow/releases',
        status: 403,
        errorCode: 'login-required',
        error: 'HTTP 403',
      });
      expect(updateFetchFn).toHaveBeenCalledTimes(1);
      await shell!.shutdown();
    } finally {
      fs.rmSync(tmpDir, { recursive: true, force: true });
    }
  });
});

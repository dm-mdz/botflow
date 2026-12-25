import fs from 'node:fs';
import path from 'node:path';
import { describe, expect, it, vi } from 'vitest';
import {
  checkGithubLatestRelease,
  IPC_CHANNELS,
  registerIpcHandlers,
  type ShellBridgeHandlers,
} from '../common/ipc-bridge.js';
import { createPreloadApi } from '../common/preload.js';

describe('BF-511: Main-process app:checkUpdate IPC (CSP-safe GitHub latest release)', () => {
  it('fetches GitHub releases/latest with User-Agent: BotFlow and parses tagName/htmlUrl/notes safely', async () => {
    const calls: Array<{ url: string; headers: Record<string, string> }> = [];
    const mockFetch = vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
      calls.push({
        url: String(input),
        headers: (init?.headers ?? {}) as Record<string, string>,
      });
      return new Response(
        JSON.stringify({
          tag_name: 'v3.4.0',
          html_url: 'https://github.com/botflow-ai/botflow/releases/tag/v3.4.0',
          body: '## Highlights\n- Faster desktop shell',
        }),
        { status: 200, headers: { 'content-type': 'application/json' } },
      );
    }) as unknown as typeof fetch;

    const res = await checkGithubLatestRelease('botflow-ai/botflow', mockFetch, 8000);
    expect(res).toEqual({
      ok: true,
      provider: 'github',
      tagName: 'v3.4.0',
      htmlUrl: 'https://github.com/botflow-ai/botflow/releases/tag/v3.4.0',
      fallbackUrl: 'https://github.com/botflow-ai/botflow/releases',
      notes: '## Highlights\n- Faster desktop shell',
    });
    expect(calls).toHaveLength(1);
    expect(calls[0]?.url).toBe('https://api.github.com/repos/botflow-ai/botflow/releases/latest');
    expect(calls[0]?.headers['User-Agent']).toBe('BotFlow');
    expect(calls[0]?.headers.Accept).toBe('application/vnd.github+json');
  });

  it('sanitizes invalid repo input and rejects non-github html_url values', async () => {
    const seenUrls: string[] = [];
    const mockFetch = vi.fn(async (input: RequestInfo | URL) => {
      seenUrls.push(String(input));
      return new Response(
        JSON.stringify({
          tag_name: 'v3.1.0',
          html_url: 'javascript:alert(1)',
        }),
        { status: 200 },
      );
    }) as unknown as typeof fetch;

    const res = await checkGithubLatestRelease('https://evil.example/../../x', mockFetch);
    expect(seenUrls).toEqual(['https://api.github.com/repos/botflow-ai/botflow/releases/latest']);
    expect(res).toEqual({
      ok: true,
      provider: 'github',
      tagName: 'v3.1.0',
      fallbackUrl: 'https://github.com/botflow-ai/botflow/releases',
    });
    expect(res.htmlUrl).toBeUndefined();
  });

  it('handles HTTP 404, invalid JSON, and network failures gracefully without throwing', async () => {
    const notFoundFetch = vi.fn(async () => new Response('', { status: 404 })) as unknown as typeof fetch;
    expect(await checkGithubLatestRelease(undefined, notFoundFetch)).toMatchObject({
      ok: false,
      status: 404,
      error: 'HTTP 404',
    });

    const badJsonFetch = vi.fn(async () => new Response('{not-json', { status: 200 })) as unknown as typeof fetch;
    expect((await checkGithubLatestRelease(undefined, badJsonFetch)).ok).toBe(false);

    const netErrFetch = vi.fn(async () => {
      throw new Error('ECONNREFUSED');
    }) as unknown as typeof fetch;
    expect(await checkGithubLatestRelease(undefined, netErrFetch)).toEqual({
      ok: false,
      provider: 'github',
      fallbackUrl: 'https://github.com/botflow-ai/botflow/releases',
      errorCode: 'network',
      error: 'ECONNREFUSED',
    });
  });

  it('registers app:checkUpdate on ipcMain and exposes checkAppUpdate in preload.ts and preload-entry.cjs', async () => {
    expect(IPC_CHANNELS.checkAppUpdate).toBe('app:checkUpdate');

    const handlers = new Map<string, (ev: unknown, ...args: unknown[]) => unknown>();
    const stubHandlers: ShellBridgeHandlers = {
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
      checkAppUpdate: vi.fn(async (repo?: string) => ({
        ok: true,
        tagName: 'v3.5.0',
        htmlUrl: `https://github.com/${repo ?? 'botflow-ai/botflow'}/releases/tag/v3.5.0`,
      })),
    };
    registerIpcHandlers(
      { handle: (ch, fn) => { handlers.set(ch, fn); } },
      stubHandlers,
    );

    const invoked = await handlers.get('app:checkUpdate')?.({}, 'botflow-ai/botflow');
    expect(invoked).toEqual({
      ok: true,
      tagName: 'v3.5.0',
      htmlUrl: 'https://github.com/botflow-ai/botflow/releases/tag/v3.5.0',
    });

    const invokeMock = vi.fn(async (ch: string, ...args: unknown[]) => handlers.get(ch)?.({}, ...args));
    const api = createPreloadApi(
      { invoke: invokeMock },
      { windowChromeStyle: 'mac', apiBaseUrl: 'http://127.0.0.1:41680', wsUrl: 'ws://127.0.0.1:41680/ws', authToken: 't', isMainWindow: true },
    );
    const preloadRes = await api.checkAppUpdate('botflow-ai/botflow');
    expect(invokeMock).toHaveBeenCalledWith('app:checkUpdate', 'botflow-ai/botflow');
    expect(preloadRes.tagName).toBe('v3.5.0');

    const preloadEntrySrc = fs.readFileSync(
      path.resolve(import.meta.dirname, '../common/preload-entry.cjs'),
      'utf8',
    );
    expect(preloadEntrySrc).toContain("checkAppUpdate: 'app:checkUpdate'");
  });
});

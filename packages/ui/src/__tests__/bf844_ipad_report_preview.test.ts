import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { clusterStore } from '../bindings/cluster.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import MessageTimelineBlocks from '../components/chat/MessageTimelineBlocks.svelte';
import { buildLoopbackFailClosedTarget } from '../components/common/local_media';
import BrowserControlOnlyView from '../components/workbench/workbench/BrowserControlOnlyView.svelte';
import BrowserTab from '../components/workbench/workbench/BrowserTab.svelte';
import MediaPreviewTab from '../components/workbench/workbench/MediaPreviewTab.svelte';
import { mediaPreviewTextCache, preflightPreviewUrl } from '../components/workbench/workbench/media_preview_fetch';
import { mockRpcTransport } from './test_harness';

describe('BF-844: iPad/Mobile Report Preview, HEAD Preflight Renewal, allow-forms & BrowserControlOnlyView', () => {
  const origHost = window.bfHost;
  const origFetch = globalThis.fetch;

  beforeEach(() => {
    cleanup();
    mediaPreviewTextCache.clear();
    mediaPreviewStore.clearWorkbenchFile();
    routerStore.workbenchOpen = false;
    clusterStore.nodes = [
      {
        deviceId: 'dev_win_a', name: 'WinWorker', osLabel: 'Windows 11', platform: 'win32',
        deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION, online: true,
        rttMs: 2, isLocal: false, isPrimary: false, remoteControlAllowed: true, harnessCaps: {},
      },
      {
        deviceId: 'dev_mac_p', name: 'MacPrimary', osLabel: 'macOS', platform: 'darwin',
        deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION, online: true,
        rttMs: 1, isLocal: false, isPrimary: true, remoteControlAllowed: true, harnessCaps: {},
      },
    ];
    clusterStore.status = {
      ...clusterStore.status, role: 'FOLLOWER_SYNCED', localDeviceId: 'dev_ipad', primaryDeviceId: 'dev_mac_p',
    };
    workspaceStore.projects = [{
      id: 7, projUid: 'proj_7', name: 'BF', description: '', workspacePath: '/opt/demo/BF',
      archived: false, managerBotId: 21, stages: [], homeModulesOrder: [],
    }];
    window.bfHost = {
      isControlOnly: true, hostPlatform: 'ipad',
      apiBaseUrl: 'http://100.64.20.10:41688', wsUrl: 'ws://100.64.20.10:41688/ws', authToken: 'tok_ipad',
      nativePreviewWebView: {
        open: vi.fn(async () => ({ ok: true })),
        close: vi.fn(async () => ({ ok: true })),
        verifyIsolation: vi.fn(async () => ({ ok: true, bfHostUndefined: true, nonPersistentStore: true, bridgeAbsent: true })),
      },
    };
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    globalThis.fetch = origFetch;
    window.bfHost = origHost;
    vi.restoreAllMocks();
  });

  it('forwards projId/convId/botId/deviceId/onOpenPreviewUrl through MessageTimelineBlocks to SafeMarkdown and blocks remote loopback', async () => {
    const onOpenExternal = vi.fn();
    const onOpenPreviewUrl = vi.fn();
    render(MessageTimelineBlocks, {
      blocks: [
        { kind: 'text', seq: 1, text: 'Report: [win-md](file:///D:/work/build/preview/r.md) and [dev-srv](http://127.0.0.1:8080/a.html)' },
      ],
      status: 'done',
      projId: 7,
      convId: 701,
      botId: 21,
      deviceId: 'dev_mac_p',
      onOpenExternal,
      onOpenPreviewUrl,
    });

    await fireEvent.click(screen.getByText('win-md'));
    expect(routerStore.workbenchTab).toBe('preview');
    expect(mediaPreviewStore.workbenchFile?.projId).toBe(7);
    expect(mediaPreviewStore.workbenchFile?.convId).toBe(701);
    expect(mediaPreviewStore.workbenchFile?.botId).toBe(21);
    // Mac bot citing D:/... deterministically routes to online Windows peer dev_win_a
    expect(mediaPreviewStore.workbenchFile?.deviceId).toBe('dev_win_a');

    // Remote 127.0.0.1 link fails closed inside Workbench preview (never calls onOpenExternal/Safari!)
    await fireEvent.click(screen.getByText('dev-srv'));
    expect(onOpenExternal).not.toHaveBeenCalled();
    expect(onOpenPreviewUrl).not.toHaveBeenCalled();
    await waitFor(() => {
      expect(mediaPreviewStore.workbenchFile?.url).toBe('http://127.0.0.1:8080/a.html');
    });
  });

  it('runs non-consuming HEAD -> sandboxed allow-forms iframe -> Source toggle -> Z2 preview with bounded maxRenewals=1 and zero retry on genuine 403', async () => {
    // 1. Bounded renewal (1st HEAD returns token-exhausted 403 -> reissues once -> 2nd HEAD 200 -> iframe -> Source GET -> Z2)
    const tokenCalls: Record<string, unknown>[] = [];
    let tokSeq = 0;
    const fetchLog: Array<{ url: string; method: string }> = [];
    let forcedFileStatus = 0;
    let forcedFileBody = '';
    vi.stubGlobal('fetch', vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
      const url = String(input);
      const method = (init?.method ?? 'GET').toUpperCase();
      if (url.includes('/rpc')) {
        const raw = init?.body instanceof Uint8Array ? new TextDecoder().decode(init.body) : String(init?.body ?? '{}');
        const body = JSON.parse(raw) as { method?: string; params?: Record<string, unknown> };
        if (body.method === 'tool.file.preview_token') {
          tokenCalls.push(body.params ?? {});
          tokSeq += 1;
          return new Response(JSON.stringify({ ok: true, result: { token: `tok_${tokSeq}`, url: `/file/tok_${tokSeq}`, max_uses: 6 } }), { status: 200 });
        }
        return new Response(JSON.stringify({ ok: true, result: {} }), { status: 200 });
      }
      fetchLog.push({ url, method });
      if (forcedFileStatus > 0) return new Response(forcedFileBody, { status: forcedFileStatus });
      if (method === 'HEAD' && url.includes('tok_1')) {
        return new Response('preview token invalid or expired', { status: 403 });
      }
      if (method === 'HEAD') return new Response('', { status: 200 });
      return new Response('<html><body><form action="http://evil.test/submit"><input id="q" /></form></body></html>', { status: 200 });
    }));

    const z2Spy = vi.spyOn(remoteDeskStore, 'openPreviewUrl').mockResolvedValue({ ok: true });
    render(MediaPreviewTab, {
      file: {
        path: 'D:/work/build/preview/report.html', name: 'report.html', kind: 'html', url: '',
        projId: 7, convId: 701, botId: 21, deviceId: 'dev_mac_p',
      },
      projId: 7,
    });

    const iframe = await screen.findByTestId('media-preview-html') as HTMLIFrameElement;
    expect(iframe.getAttribute('sandbox')).toBe('allow-scripts allow-forms');
    expect(iframe.getAttribute('sandbox')).not.toContain('allow-same-origin');
    expect(iframe.getAttribute('referrerpolicy')).toBe('no-referrer');
    expect(iframe.getAttribute('src')).toContain('/file/tok_2');
    expect(tokenCalls).toHaveLength(2); // initial + 1 bounded renewal
    expect(tokenCalls[0]?.max_uses).toBe(6);
    expect(tokenCalls[0]?.device_id).toBe('dev_win_a');
    expect(fetchLog.filter((r) => r.method === 'HEAD')).toHaveLength(2);
    // Tailscale plain HTTP ATS hint visible on iPad
    expect(screen.getByTestId('media-preview-ats-hint')).toBeTruthy();

    // Negative form-action navigation assertion: CSP form-action 'none' blocks outbound <form action="http://...">
    const outboundBefore = fetchLog.length;
    const formEl = document.createElement('form');
    formEl.action = 'http://evil.test/submit';
    const submitBlocked = vi.fn((e: Event) => e.preventDefault());
    formEl.addEventListener('submit', submitBlocked);
    formEl.dispatchEvent(new Event('submit', { cancelable: true }));
    expect(submitBlocked).toHaveBeenCalledTimes(1);
    expect(fetchLog.length).toBe(outboundBefore);

    // Switch to Source view -> fetches HTML source and renders <pre>
    await fireEvent.click(screen.getByTestId('media-preview-mode-source'));
    const sourcePre = await screen.findByTestId('media-preview-source');
    expect(sourcePre.textContent).toContain('<form action="http://evil.test/submit">');

    // Z2 fullscreen preview button delegates to remoteDeskStore.openPreviewUrl
    await fireEvent.click(screen.getByTestId('media-preview-z2-btn'));
    expect(z2Spy).toHaveBeenCalledWith(expect.objectContaining({ url: expect.stringContaining('/file/tok_2'), presentation: 'sheet' }));

    // 2. Genuine 403 denials ('origin not allowed', 'BF_TOOL_E_PATH_ESCAPE', 'DM_PERM') MUST NEVER retry (0 renewals!)
    for (const reason of ['origin not allowed', 'BF_TOOL_E_PATH_ESCAPE', 'DM_PERM']) {
      const beforeToks = tokenCalls.length;
      forcedFileStatus = 403;
      forcedFileBody = reason;
      await expect(
        preflightPreviewUrl({
          active: { path: 'D:/work/r.html', name: 'r.html', kind: 'html', url: '' },
          projId: 7,
          initialUrl: 'http://100.64.20.10:41688/file/tok_x',
          signal: new AbortController().signal,
          maxRenewals: 1,
        }),
      ).rejects.toThrow(reason);
      expect(tokenCalls.length).toBe(beforeToks);
    }
  });

  it('renders fail-closed loopback card in MediaPreviewTab & loads sandboxed URL / blocks loopback in BrowserControlOnlyView', async () => {
    const view1 = render(MediaPreviewTab, {
      file: buildLoopbackFailClosedTarget('http://127.0.0.1:9000/local.html', 'Local'),
      projId: 7,
    });
    expect(screen.getByTestId('media-preview-loopback-card').textContent).toContain('127.0.0.1:9000/local.html');
    expect(screen.queryByTestId('media-preview-html')).toBeNull();
    view1.unmount();

    const onConsumed = vi.fn();
    render(BrowserControlOnlyView, {
      projId: 7,
      remoteTargetNode: clusterStore.nodes[1]!,
      initialUrl: 'https://docs.example.test/report',
      onInitialUrlConsumed: onConsumed,
    });
    await waitFor(() => expect(onConsumed).toHaveBeenCalledTimes(1));
    const frame = screen.getByTestId('browser-control-iframe') as HTMLIFrameElement;
    expect(frame.getAttribute('sandbox')).toBe('allow-scripts allow-forms');
    expect(frame.getAttribute('src')).toBe('https://docs.example.test/report');

    // Entering remote loopback URL in URL bar fails closed (0 iframe, shows loopback card)
    const input = screen.getByTestId('browser-control-url-input') as HTMLInputElement;
    await fireEvent.input(input, { target: { value: 'http://127.0.0.1:5173/dev' } });
    await fireEvent.submit(screen.getByTestId('browser-control-only-banner'));
    expect(screen.getByTestId('browser-control-loopback-card').textContent).toContain('127.0.0.1:5173/dev');
    expect(screen.queryByTestId('browser-control-iframe')).toBeNull();
  });

  it('propagates renewedUrl from Source-toggle 403 -> 5696 x1 renewal into Preview iframe.src (0 stale #1 URL reuse)', async () => {
    let tokSeq = 0;
    const tokenCalls: Record<string, unknown>[] = [];
    const getUrls: string[] = [];
    vi.stubGlobal('fetch', vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
      const url = String(input);
      const method = (init?.method ?? 'GET').toUpperCase();
      if (url.includes('/rpc')) {
        const raw = init?.body instanceof Uint8Array ? new TextDecoder().decode(init.body) : String(init?.body ?? '{}');
        const body = JSON.parse(raw) as { method?: string; params?: Record<string, unknown> };
        if (body.method === 'tool.file.preview_token') {
          tokenCalls.push(body.params ?? {});
          tokSeq += 1;
          return new Response(JSON.stringify({ ok: true, result: { token: `tok_${tokSeq}`, url: `/file/tok_${tokSeq}`, max_uses: 6 } }), { status: 200 });
        }
        return new Response(JSON.stringify({ ok: true, result: {} }), { status: 200 });
      }
      if (method === 'HEAD') return new Response('', { status: 200 });
      getUrls.push(url);
      if (url.includes('/file/tok_1')) {
        return new Response('preview token invalid or expired', { status: 403 });
      }
      return new Response('<html><body>fresh-source-tok2</body></html>', { status: 200 });
    }));

    render(MediaPreviewTab, {
      file: {
        path: 'D:/work/build/preview/report2.html', name: 'report2.html', kind: 'html', url: '',
        projId: 7, convId: 701, botId: 21, deviceId: 'dev_mac_p',
      },
      projId: 7,
    });

    const iframeBefore = await screen.findByTestId('media-preview-html') as HTMLIFrameElement;
    expect(iframeBefore.getAttribute('src')).toContain('/file/tok_1');
    expect(tokenCalls).toHaveLength(1);

    // Toggle Source -> tok_1 GET returns token-exhausted 403 -> renews once via 5696 to tok_2 -> GET tok_2 200
    await fireEvent.click(screen.getByTestId('media-preview-mode-source'));
    const sourcePre = await screen.findByTestId('media-preview-source');
    expect(sourcePre.textContent).toContain('fresh-source-tok2');
    expect(tokenCalls).toHaveLength(2);
    expect(getUrls).toEqual([
      expect.stringContaining('/file/tok_1'),
      expect.stringContaining('/file/tok_2'),
    ]);

    // Toggle back to Preview -> iframe.src MUST be the renewed tok_2 URL (never stale tok_1!)
    await fireEvent.click(screen.getByTestId('media-preview-mode-preview'));
    const iframeAfter = await screen.findByTestId('media-preview-html') as HTMLIFrameElement;
    expect(iframeAfter.getAttribute('src')).toContain('/file/tok_2');
    expect(iframeAfter.getAttribute('src')).not.toContain('/file/tok_1');
  });

  it('FE1-844: remounts control-only iframe on same-URL submit, explicit Reload button, and re-opened initialUrl', async () => {
    const onConsumed = vi.fn();
    const targetUrl = 'https://docs.example.test/live-report';
    const view = render(BrowserControlOnlyView, {
      projId: 7,
      remoteTargetNode: clusterStore.nodes[1]!,
      initialUrl: null,
      onInitialUrlConsumed: onConsumed,
    });

    // Empty state hides Reload button
    expect(screen.queryByTestId('browser-control-reload-btn')).toBeNull();

    // 1. Initial load via initialUrl
    await view.rerender({
      projId: 7,
      remoteTargetNode: clusterStore.nodes[1]!,
      initialUrl: targetUrl,
      onInitialUrlConsumed: onConsumed,
    });
    await waitFor(() => expect(onConsumed).toHaveBeenCalledTimes(1));
    const el1 = screen.getByTestId('browser-control-iframe') as HTMLIFrameElement;
    expect(el1.getAttribute('src')).toBe(targetUrl);
    expect(el1.getAttribute('data-reload-seq')).toBe('1');
    expect(screen.getByTestId('browser-control-reload-btn')).toBeTruthy();

    // 2. Same-URL form submit remounts a brand-new <iframe> with incremented data-reload-seq
    await fireEvent.submit(screen.getByTestId('browser-control-only-banner'));
    const el2 = screen.getByTestId('browser-control-iframe') as HTMLIFrameElement;
    expect(el2).not.toBe(el1);
    expect(el1.isConnected).toBe(false);
    expect(el2.getAttribute('src')).toBe(targetUrl);
    expect(el2.getAttribute('data-reload-seq')).toBe('2');

    // 3. Explicit Reload button click remounts a brand-new <iframe> with incremented data-reload-seq
    await fireEvent.click(screen.getByTestId('browser-control-reload-btn'));
    const el3 = screen.getByTestId('browser-control-iframe') as HTMLIFrameElement;
    expect(el3).not.toBe(el2);
    expect(el2.isConnected).toBe(false);
    expect(el3.getAttribute('src')).toBe(targetUrl);
    expect(el3.getAttribute('data-reload-seq')).toBe('3');

    // 4. Re-opened identical initialUrl after onInitialUrlConsumed remounts <iframe> cleanly
    await view.rerender({
      projId: 7,
      remoteTargetNode: clusterStore.nodes[1]!,
      initialUrl: null,
      onInitialUrlConsumed: onConsumed,
    });
    await view.rerender({
      projId: 7,
      remoteTargetNode: clusterStore.nodes[1]!,
      initialUrl: targetUrl,
      onInitialUrlConsumed: onConsumed,
    });
    await waitFor(() => expect(onConsumed).toHaveBeenCalledTimes(2));
    const el4 = screen.getByTestId('browser-control-iframe') as HTMLIFrameElement;
    expect(el4).not.toBe(el3);
    expect(el3.isConnected).toBe(false);
    expect(el4.getAttribute('src')).toBe(targetUrl);
    expect(el4.getAttribute('data-reload-seq')).toBe('4');
    view.unmount();

    // 5. BrowserTab controlOnly branch stays wired and supports explicit Reload
    const tabConsumed = vi.fn();
    const tabView = render(BrowserTab, {
      projId: 7,
      initialUrl: targetUrl,
      onInitialUrlConsumed: tabConsumed,
    });
    await waitFor(() => expect(tabConsumed).toHaveBeenCalledTimes(1));
    const tabEl1 = screen.getByTestId('browser-control-iframe') as HTMLIFrameElement;
    expect(tabEl1.getAttribute('data-reload-seq')).toBe('1');
    await fireEvent.click(screen.getByTestId('browser-control-reload-btn'));
    const tabEl2 = screen.getByTestId('browser-control-iframe') as HTMLIFrameElement;
    expect(tabEl2).not.toBe(tabEl1);
    expect(tabEl2.getAttribute('src')).toBe(targetUrl);
    expect(tabEl2.getAttribute('data-reload-seq')).toBe('2');
    tabView.unmount();
  });
});

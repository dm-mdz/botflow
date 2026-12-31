import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { validatePreviewUrl } from '@botflow/core/transport';
import { ROLE_TIER } from '@botflow/core/protocol';
import { clusterStore } from '../bindings/cluster.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import SafeMarkdown from '../components/common/SafeMarkdown.svelte';
import {
  isCoreLoopbackProxyUrl,
  isLoopbackBlockedTarget,
  isLoopbackHttpUrl,
  openRemoteTargetPreview,
  routePreviewOrExternalUrl,
} from '../components/common/local_media';
import { clearMarkdownBlockCache } from '../components/common/markdown_blocks';
import MediaPreviewTab from '../components/workbench/workbench/MediaPreviewTab.svelte';
import { dispatchCompactPreviewUrl } from '../shells/compact/compact_shell_actions';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function parseParams(req: { bodyBytes: Uint8Array }): Record<string, unknown> {
  try {
    return (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> }).params ?? {};
  } catch { return {}; }
}

describe('P1 BF-1031: Unified Remote file:// & 127.0.0.1 Loopback Proxy Preview Wiring (5696)', () => {
  const origBfHost = window.bfHost;

  beforeEach(() => {
    cleanup();
    resetTestHarness();
    clearMarkdownBlockCache();
    mediaPreviewStore.closeLightbox();
    mediaPreviewStore.clearWorkbenchFile();
    routerStore.workbenchOpen = false;
    routerStore.workbenchTab = 'dynamic';
    clusterStore.nodes = [
      { deviceId: 'dev-mac-primary', name: 'MacPrimary', osLabel: 'macOS', platform: 'darwin', deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION, online: true, rttMs: 1, isLocal: false, isPrimary: true, remoteControlAllowed: true, harnessCaps: {} },
      { deviceId: 'dev-powerpc', name: 'WinWorker', osLabel: 'Windows 11', platform: 'win32', deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION, online: true, rttMs: 2, isLocal: false, isPrimary: false, remoteControlAllowed: true, harnessCaps: {} },
    ];
    clusterStore.status = { ...clusterStore.status, role: 'FOLLOWER_SYNCED', localDeviceId: 'dev-iphone', primaryDeviceId: 'dev-mac-primary' };
    workspaceStore.bots = [{
      id: 21, botUid: 'b21', projId: 7, groupId: null, name: 'WinBot', role: 'dev', vendor: 'agy', model: 'gemini',
      reasoningTier: '', permMode: 'auto', isManager: false, hidden: false, pinned: false, handoffSummary: '',
      sortOrder: 0, execDeviceId: 'dev-powerpc', bindEpoch: 0, extraDirs: [],
    }];
    window.bfHost = { isControlOnly: true, hostPlatform: 'ios', apiBaseUrl: 'http://192.168.50.7:41688' };
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    clearMarkdownBlockCache();
    mediaPreviewStore.closeLightbox();
    mediaPreviewStore.clearWorkbenchFile();
    window.bfHost = origBfHost;
    vi.restoreAllMocks();
  });

  it('Mode B: clicking remote 127.0.0.1 link in SafeMarkdown mints /preview/lb/<ticket>/ via 5696 with bot exec_device_id and opens preview (or interactive iframe)', async () => {
    const rpcCalls: Array<Record<string, unknown>> = [];
    const ticketHex = 'a'.repeat(48);
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        rpcCalls.push(parseParams(req));
        return {
          ok: true,
          result: {
            mode: 'loopback_proxy',
            ticket: ticketHex,
            url: `/preview/lb/${ticketHex}/whiteboard.html?tab=1`,
            base_url: `/preview/lb/${ticketHex}/`,
          },
        };
      }
      return { ok: true, result: {} };
    });

    const onOpenPreviewUrl = vi.fn();
    const view = render(SafeMarkdown, {
      props: {
        source: 'Interactive board: [Open Whiteboard](http://127.0.0.1:8765/whiteboard.html?tab=1)',
        projId: 7,
        convId: 701,
        botId: 21,
        onOpenPreviewUrl,
      },
    });

    await fireEvent.click(screen.getByText('Open Whiteboard'));
    const expectedProxyUrl = `http://192.168.50.7:41688/preview/lb/${ticketHex}/whiteboard.html?tab=1`;
    await waitFor(() => expect(onOpenPreviewUrl).toHaveBeenCalledWith(expectedProxyUrl, 'Open Whiteboard'));
    expect(rpcCalls[0]).toMatchObject({
      target_url: 'http://127.0.0.1:8765/whiteboard.html?tab=1',
      exec_device_id: 'dev-powerpc',
      proj_id: 7,
      bot_id: 21,
      conv_id: 701,
    });
    expect(validatePreviewUrl(expectedProxyUrl).ok).toBe(true);
    expect(isCoreLoopbackProxyUrl(expectedProxyUrl)).toBe(true);
    view.unmount();

    // Without onOpenPreviewUrl, upgrades Workbench Preview into interactive /preview/lb/ iframe with allow-same-origin
    const viewDesk = render(SafeMarkdown, {
      props: {
        source: '[Local Dashboard](http://localhost:3000/board)',
        projId: 7,
        convId: 701,
        botId: 21,
      },
    });
    await fireEvent.click(screen.getByText('Local Dashboard'));
    await waitFor(() => expect(mediaPreviewStore.workbenchFile?.url).toBe(expectedProxyUrl));
    expect(mediaPreviewStore.workbenchFile?.kind).toBe('html');
    viewDesk.unmount();

    const tab = render(MediaPreviewTab, { props: { file: mediaPreviewStore.workbenchFile, projId: 7 } });
    const iframe = screen.getByTestId('media-preview-html') as HTMLIFrameElement;
    expect(iframe.getAttribute('src')).toBe(expectedProxyUrl);
    expect(iframe.getAttribute('sandbox')).toContain('allow-same-origin');
    expect(iframe.getAttribute('sandbox')).toContain('allow-scripts');
    tab.unmount();
  });

  it('Mode B failure falls back fail-closed to LOOPBACK_BLOCKED_MIME (never leaks to external browser)', async () => {
    mockRpcTransport(async () => ({ ok: false, error: { code: -1, name: 'DM_OFFLINE', message: 'peer offline' } }));
    const onOpenExternal = vi.fn();
    const onOpenPreviewUrl = vi.fn();

    const view = render(SafeMarkdown, {
      props: {
        source: '[Offline Loopback](http://127.0.0.1:5173/panel)',
        projId: 7,
        botId: 21,
        onOpenExternal,
        onOpenPreviewUrl,
      },
    });

    await fireEvent.click(screen.getByText('Offline Loopback'));
    await waitFor(() => {
      expect(isLoopbackBlockedTarget(mediaPreviewStore.workbenchFile)).toBe(true);
    });
    expect(onOpenExternal).not.toHaveBeenCalled();
    expect(onOpenPreviewUrl).not.toHaveBeenCalled();
    expect(isLoopbackHttpUrl('http://[::1]:5173/panel')).toBe(true);
    expect(routePreviewOrExternalUrl('http://[::1]:5173/panel', { isControlOnly: true })).toBe('loopback_blocked');
    view.unmount();
  });

  it('Mode A: raw file:// remains blocked in validatePreviewUrl, while dispatchCompactPreviewUrl & openRemoteTargetPreview mint /file/<tok> via 5696 BEFORE validatePreviewUrl', async () => {
    expect(validatePreviewUrl('file:///D:/work/whiteboard.html').ok).toBe(false);

    const rpcCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        const p = parseParams(req);
        rpcCalls.push(p);
        const url = String(p.target_url ?? '').endsWith('.png') ? '/file/tok_img_1031' : '/file/tok_doc_1031';
        return { ok: true, result: { mode: 'file', token: url.slice(6), url } };
      }
      return { ok: true, result: {} };
    });

    // dispatchCompactPreviewUrl mints HTTP /file/<tok> before validatePreviewUrl
    const onOpenPreviewUrl = vi.fn();
    dispatchCompactPreviewUrl(
      'file:///D:/work/whiteboard.html',
      'Whiteboard',
      onOpenPreviewUrl,
      { execDeviceId: 'dev-powerpc', projId: 7, botId: 21, convId: 701 },
    );
    await waitFor(() => expect(onOpenPreviewUrl).toHaveBeenCalledWith('http://192.168.50.7:41688/file/tok_doc_1031', 'Whiteboard'));
    expect(rpcCalls[0]).toMatchObject({
      target_url: 'file:///D:/work/whiteboard.html',
      exec_device_id: 'dev-powerpc',
      proj_id: 7,
      bot_id: 21,
      conv_id: 701,
    });

    // openRemoteTargetPreview opens image in Lightbox and markdown in Workbench Preview
    await openRemoteTargetPreview('file:///D:/work/shot.png', { execDeviceId: 'dev-powerpc', projId: 7 });
    expect(mediaPreviewStore.lightbox?.url).toBe('http://192.168.50.7:41688/file/tok_img_1031');

    await openRemoteTargetPreview('file:///D:/work/notes.md', { execDeviceId: 'dev-powerpc', projId: 7 });
    expect(mediaPreviewStore.workbenchFile?.kind).toBe('markdown');
    expect(mediaPreviewStore.workbenchFile?.url).toBe('http://192.168.50.7:41688/file/tok_doc_1031');

    // Failure fails closed: raw file:// never reaches onOpenPreviewUrl
    onOpenPreviewUrl.mockClear();
    mockRpcTransport(async () => ({ ok: false, error: { code: -1, name: 'DM_PERM', message: 'denied' } }));
    dispatchCompactPreviewUrl('file:///D:/work/secret.html', 'Secret', onOpenPreviewUrl, { execDeviceId: 'dev-powerpc' });
    await Promise.resolve();
    expect(onOpenPreviewUrl).not.toHaveBeenCalled();
  });
});

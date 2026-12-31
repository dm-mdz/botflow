import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import {
  isCoreLoopbackProxyUrl,
  isLoopbackBlockedTarget,
  isRemoteLoopbackLink,
  LOOPBACK_BLOCKED_MIME,
  routePreviewOrExternalUrl,
} from '../components/common/preview_link_router';
import MediaPreviewTab from '../components/workbench/workbench/MediaPreviewTab.svelte';
import WorkbenchPane from '../components/workbench/workbench/WorkbenchPane.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import { openCompactMediaLightbox } from '../shells/compact/compact_chat_lightbox_ops';
import { mockRpcTransport, resetTestHarness } from './test_harness';

describe('Wave1-C2: P1 BF-1072 Lightbox 404 Auto-Remint + P1 BF-1069 /preview/lb/ Allowlist + P1 BF-1074 Preview Close-Trap', () => {
  const origBfHost = window.bfHost;

  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    mediaPreviewStore.closeLightbox();
    mediaPreviewStore.clearWorkbenchFile();
    routerStore.workbenchOpen = false;
    routerStore.workbenchTab = 'dynamic';
    window.bfHost = { isControlOnly: true, hostPlatform: 'ios', formFactor: 'phone', apiBaseUrl: 'http://127.0.0.1:41688' };
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    mediaPreviewStore.closeLightbox();
    mediaPreviewStore.clearWorkbenchFile();
    window.bfHost = origBfHost;
    vi.restoreAllMocks();
  });

  it('BF-1072: mobile Lightbox falls back to cached thumbnail and auto-remints fresh 5696 token on expired /file/<tok> 404 (never shows broken error)', async () => {
    let mintCount = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        mintCount += 1;
        return { ok: true, result: { token: `fresh_tok_${mintCount}`, url: `/file/fresh_tok_${mintCount}` } };
      }
      return { ok: true, result: {} };
    });

    openCompactMediaLightbox({
      src: '/file/expired_tok_1?thumb=1',
      fallbackSrc: 'data:image/png;base64,CACHED_THUMB',
      name: 'shot.png',
      path: '/workspace/shot.png',
      sha256: 'abc123def456',
      attachId: 77,
      projId: 1,
      convId: 101,
      deviceId: 'dev-mac',
      needsFullResMint: false,
    });

    const view = render(LocalMediaGallery, { props: { layout: 'compact' } });
    await tick();

    // Immediately renders cached thumbnail (0 broken image flash) AND proactively re-mints fresh 5696 token on open (0 404 on stale /file/<tok>?thumb=1!)
    expect(screen.queryByTestId('lightbox-load-error')).toBeNull();
    await waitFor(() => expect(mintCount).toBeGreaterThanOrEqual(1));
    await waitFor(() => expect(screen.getByTestId('lightbox-preview-img').getAttribute('src')).toContain('/file/fresh_tok_1'));
    expect(screen.queryByTestId('lightbox-load-error')).toBeNull();
    view.unmount();

    // Also test onerror when an already-rendered original URL later expires (404): falls back to thumb AND auto-remints fresh 5696 token
    mintCount = 0;
    mediaPreviewStore.openLightbox({
      path: '/workspace/shot2.png',
      name: 'shot2.png',
      kind: 'image',
      url: 'data:image/png;base64,CACHED_THUMB_2',
      originalUrl: 'http://127.0.0.1:41688/file/expired_orig_2',
      preferOriginal: true,
      sha256: 'sha2',
      attachId: 88,
      projId: 1,
      deviceId: 'dev-mac',
    });
    const view2 = render(LocalMediaGallery, { props: { layout: 'compact' } });
    await waitFor(() => expect(mintCount).toBe(1));
    await waitFor(() => expect(screen.getByTestId('lightbox-preview-img').getAttribute('src')).toContain('/file/fresh_tok_1'));

    // Simulate HTTP 404 onerror on that token -> falls back to cached thumb & auto-remints fresh token #2
    await fireEvent.error(screen.getByTestId('lightbox-preview-img'));
    expect(screen.queryByTestId('lightbox-load-error')).toBeNull();
    await waitFor(() => expect(mintCount).toBe(2));
    await waitFor(() => expect(screen.getByTestId('lightbox-preview-img').getAttribute('src')).toContain('/file/fresh_tok_2'));
    expect(screen.queryByTestId('lightbox-load-error')).toBeNull();
    view2.unmount();

    // Even if 5696 re-mint fails when original 404s, cached thumbnail stays visible with 0 error banner
    mockRpcTransport(async () => ({ ok: false, error: { code: -1, name: 'DM_OFFLINE', message: 'offline' } }));
    mediaPreviewStore.openLightbox({
      path: '/workspace/shot3.png',
      name: 'shot3.png',
      kind: 'image',
      url: 'data:image/png;base64,CACHED_THUMB_3',
      originalUrl: 'http://127.0.0.1:41688/file/expired_orig_3',
      preferOriginal: true,
      sha256: 'sha3',
      projId: 1,
      deviceId: 'dev-mac',
    });
    const view3 = render(LocalMediaGallery, { props: { layout: 'compact' } });
    await tick();
    await fireEvent.error(screen.getByTestId('lightbox-preview-img'));
    await tick();
    await Promise.resolve();
    expect(screen.queryByTestId('lightbox-load-error')).toBeNull();
    expect(screen.getByTestId('lightbox-preview-img').getAttribute('src')).toBe('data:image/png;base64,CACHED_THUMB_3');
    view3.unmount();
  });

  it('BF-1069: isRemoteLoopbackLink exempts strict Core-origin /preview/lb/<48hex>/ while rejecting query/hash/foreign-origin SSRF spoofs', async () => {
    const tkt = 'a1b2c3d4e5f60718293a4b5c6d7e8f90a1b2c3d4e5f60718';
    const proxyUrl = `http://127.0.0.1:41688/preview/lb/${tkt}/board.html`;
    expect(isCoreLoopbackProxyUrl(proxyUrl)).toBe(true);
    expect(isCoreLoopbackProxyUrl(`/preview/lb/${tkt}/board.html`)).toBe(true);
    expect(isRemoteLoopbackLink(proxyUrl, { isControlOnly: true })).toBe(false);
    expect(isRemoteLoopbackLink('http://127.0.0.1:8765/board.html', { isControlOnly: true })).toBe(true);

    // P0-1 SSRF & iframe sandbox escalation guards: reject query/hash/foreign-origin/wrong-port/traversal/short-ticket spoofs
    expect(isCoreLoopbackProxyUrl(`http://127.0.0.1:9222/json?x=/preview/lb/${tkt}`)).toBe(false);
    expect(isCoreLoopbackProxyUrl(`http://127.0.0.1:41688/rpc#/preview/lb/${tkt}`)).toBe(false);
    expect(isCoreLoopbackProxyUrl(`https://evil.test/preview/lb/${tkt}/a.html`)).toBe(false);
    expect(isCoreLoopbackProxyUrl(`//evil.test/preview/lb/${tkt}/a.html`)).toBe(false);
    expect(isCoreLoopbackProxyUrl(`/preview/lb/${tkt}/../rpc`)).toBe(false);
    expect(isCoreLoopbackProxyUrl(`http://127.0.0.1:9999/preview/lb/${tkt}/board.html`)).toBe(false);
    expect(isCoreLoopbackProxyUrl('http://127.0.0.1:41688/preview/lb/short_tok/board.html')).toBe(false);
    expect(isRemoteLoopbackLink(`http://127.0.0.1:9222/json?x=/preview/lb/${tkt}`, { isControlOnly: true })).toBe(true);
    expect(isRemoteLoopbackLink(`http://127.0.0.1:41688/rpc#/preview/lb/${tkt}`, { isControlOnly: true })).toBe(true);

    // Deferred 5696 mint: MUST NOT flash LOOPBACK_BLOCKED_MIME synchronously while minting
    let resolveMint!: (v: { ok: true; result: Record<string, unknown> }) => void;
    mockRpcTransport(() => new Promise((r) => { resolveMint = r; }));

    const onOpenPreviewUrl = vi.fn();
    const res = routePreviewOrExternalUrl('http://127.0.0.1:8765/board.html', {
      title: 'Board',
      isControlOnly: true,
      resolveRemoteLoopback: true,
      onOpenPreviewUrl,
      ctx: { execDeviceId: 'dev-win', projId: 1 },
    });
    expect(res).toBe('loopback_proxying');
    // Zero synchronous flash of LOOPBACK_BLOCKED_MIME!
    expect(mediaPreviewStore.workbenchFile).toBeNull();

    resolveMint({ ok: true, result: { mode: 'loopback_proxy', ticket: tkt, url: `/preview/lb/${tkt}/board.html` } });
    await waitFor(() => expect(onOpenPreviewUrl).toHaveBeenCalledWith(proxyUrl, 'Board'));
    expect(mediaPreviewStore.workbenchFile).toBeNull();

    // MediaPreviewTab never blocks /preview/lb/ even if mimeType were stale
    const tab = render(MediaPreviewTab, {
      props: {
        file: { path: '', name: 'Board', kind: 'html', url: proxyUrl, mimeType: LOOPBACK_BLOCKED_MIME },
        projId: 1,
      },
    });
    expect(screen.queryByTestId('media-preview-loopback-blocked')).toBeNull();
    expect(screen.getByTestId('media-preview-html')).toBeTruthy();
    tab.unmount();

    // Mint failure still falls back fail-closed to LOOPBACK_BLOCKED_MIME
    mockRpcTransport(async () => ({ ok: false, error: { code: -1, name: 'DM_OFFLINE', message: 'offline' } }));
    routePreviewOrExternalUrl('http://127.0.0.1:8765/down.html', {
      title: 'Down',
      isControlOnly: true,
      resolveRemoteLoopback: true,
    });
    await waitFor(() => expect(isLoopbackBlockedTarget(mediaPreviewStore.workbenchFile)).toBe(true));
  });

  it('BF-1074: closing preview in MediaPreviewTab/WorkbenchPane/CompactShell cleanly dismisses overlay and empty preview exposes Close button', async () => {
    // 1) Empty MediaPreviewTab renders visible Close button when onClose is passed (0 trapped blank shell)
    const onEmptyClose = vi.fn();
    const emptyTab = render(MediaPreviewTab, { props: { file: null, projId: 1, onClose: onEmptyClose } });
    await fireEvent.click(screen.getByTestId('media-preview-empty-close-btn'));
    expect(onEmptyClose).toHaveBeenCalledTimes(1);
    emptyTab.unmount();

    // 2) WorkbenchPane handleClosePreview clears workbenchFile, resets tab off preview, and invokes onClose
    const onPaneClose = vi.fn();
    const tkt1 = '1'.repeat(48);
    const tkt2 = '2'.repeat(48);
    mediaPreviewStore.openWorkbenchFile({
      path: '',
      name: 'Board',
      kind: 'html',
      url: `http://127.0.0.1:41688/preview/lb/${tkt1}/board.html`,
    });
    routerStore.workbenchTab = 'preview';
    const pane = render(WorkbenchPane, {
      props: { activeTab: 'preview', projId: 1, portraitMode: true, onClose: onPaneClose },
    });
    await tick();
    await fireEvent.click(screen.getByTestId('media-preview-close-btn'));
    expect(mediaPreviewStore.workbenchFile).toBeNull();
    expect(onPaneClose).toHaveBeenCalledTimes(1);
    pane.unmount();

    // 3) CompactShell auto-closes CompactWorkbenchOverlay & restores lastNonPreviewTab when workbenchFile transitions non-null -> null
    workspaceStore.projects = [{ id: 1, projUid: 'p1', name: 'P1', workspacePath: '/p1', archived: false, managerBotId: 10 } as never];
    workspaceStore.bots = [{ id: 10, botUid: 'b10', projId: 1, name: 'B10', role: 'dev', vendor: 'agy', model: 'gemini', dmConvId: 101 } as never];
    routerStore.projId = 1;
    routerStore.workbenchTab = 'library';
    const shell = render(CompactShell, { props: { initialTab: 'master' } });
    await tick();

    mediaPreviewStore.openWorkbenchFile({
      path: '',
      name: 'Preview',
      kind: 'html',
      url: `http://127.0.0.1:41688/preview/lb/${tkt2}/index.html`,
      projId: 1,
      botId: 10,
    });
    await waitFor(() => expect(routerStore.workbenchTab).toBe('preview'));
    await waitFor(() => expect(screen.getByTestId('phone-bot-space-overlay')).toBeTruthy());

    // Clearing workbenchFile (e.g. closing MediaPreviewTab) immediately dismisses overlay & restores 'library' tab!
    mediaPreviewStore.clearWorkbenchFile();
    await waitFor(() => expect(screen.queryByTestId('phone-bot-space-overlay')).toBeNull());
    expect(routerStore.workbenchTab).toBe('library');
    shell.unmount();
  });
});

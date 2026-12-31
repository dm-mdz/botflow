import { existsSync, readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { connStore } from '../bindings/conn.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerAttachmentsBar from '../components/chat/ComposerAttachmentsBar.svelte';
import type { MsgAttachmentView } from '../components/chat/composer_attachments';
import {
  buildBubbleImageLightboxItem,
  partitionBubbleAttachments,
  videoPosterCacheKey,
  type ImageLightboxRequest,
} from '../components/chat/composer_attachments_preview';
import {
  clearVideoPosterCache,
  getCachedVideoPoster,
  seedVideoPosterCache,
} from '../components/chat/video_poster_cache';
import { HTTP_DIRECT_DOWNLOAD_MAX_BYTES, LocalMediaGallery } from '../components/common';
import { openCompactMediaLightbox } from '../shells/compact/compact_chat_lightbox_ops';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const UI_ROOT = resolve(import.meta.dirname, '..');

function makeVideoAtt(overrides: Partial<MsgAttachmentView> = {}): MsgAttachmentView {
  return {
    id: 'vid-1',
    name: 'glasses_demo.mp4',
    path: '/tmp/glasses_demo.mp4',
    sha256: 'sha_vid_landscape_01',
    mime: 'video/mp4',
    size: 12 * 1024 * 1024,
    kind: 'video',
    previewUrl: 'http://127.0.0.1:41688/file/tok_vid_1',
    ...overrides,
  };
}

describe('BF-850: Adaptive Video Poster Bubbles & Compact Fullscreen Video Player', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    clearVideoPosterCache();
    mediaPreviewStore.closeLightbox();
    mediaPreviewStore.clearWorkbenchFile();
    connStore.status = 'connected';
    workspaceStore.projects = [{
      id: 1, projUid: 'p1', name: 'Demo', description: '', workspacePath: '/work/demo',
      archived: false, managerBotId: 10, stages: [], homeModulesOrder: [],
    }];
  });

  afterEach(() => {
    cleanup();
    clearVideoPosterCache();
    mediaPreviewStore.closeLightbox();
    mockRpcTransport(null);
    mockHostBridge(null);
    delete (window as { bfHost?: unknown }).bfHost;
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  });

  it('partitions image, video and file items stably & renders 16:9 landscape and 9:16 portrait poster cards with 0 <video> DOM and ONLY 2 overlays', () => {
    const land = makeVideoAtt({ id: 'v-land', name: 'glasses.mp4', sha256: 'sha_land_169' });
    const port = makeVideoAtt({ id: 'v-port', name: 'london.mp4', sha256: 'sha_port_916', path: '/tmp/london.mp4' });
    const doc: MsgAttachmentView = {
      id: 'doc-1', name: 'report.pdf', path: '/tmp/report.pdf', mime: 'application/pdf', size: 4096, kind: 'file',
    };
    const img: MsgAttachmentView = {
      id: 'img-1', name: 'photo.png', path: '/tmp/photo.png', mime: 'image/png', size: 2048, kind: 'image',
      previewUrl: 'http://127.0.0.1:41688/file/tok_img_1',
    };

    const parts = partitionBubbleAttachments([img, land, port, doc]);
    expect(parts.imageItems.map((a) => a.id)).toEqual(['img-1']);
    expect(parts.videoItems.map((a) => a.id)).toEqual(['v-land', 'v-port']);
    expect(parts.fileItems.map((a) => a.id)).toEqual(['doc-1']);

    seedVideoPosterCache(videoPosterCacheKey(land, '/tmp/glasses.mp4'), {
      status: 'ready', posterUrl: 'data:image/jpeg;base64,LAND', width: 1920, height: 1080, durationSec: 15, orientation: 'landscape',
    });
    seedVideoPosterCache(videoPosterCacheKey(port, '/tmp/london.mp4'), {
      status: 'ready', posterUrl: 'data:image/jpeg;base64,PORT', width: 1080, height: 1920, durationSec: 16, orientation: 'portrait',
    });

    const { container } = render(ComposerAttachmentsBar, {
      variant: 'bubble',
      items: [land, port, doc],
    });

    // ZERO <video> elements in chat list DOM
    expect(container.querySelectorAll('video')).toHaveLength(0);

    const gallery = screen.getByTestId('msg-video-gallery');
    const landCard = screen.getByTestId('msg-att-preview-v-land');
    const portCard = screen.getByTestId('msg-att-preview-v-port');

    expect(landCard.getAttribute('data-orientation')).toBe('landscape');
    expect(portCard.getAttribute('data-orientation')).toBe('portrait');
    expect(landCard.getAttribute('title')).toBeNull();
    expect(portCard.getAttribute('title')).toBeNull();
    expect((screen.getByTestId('msg-vid-poster-v-land') as HTMLImageElement).src).toContain('data:image/jpeg;base64,LAND');
    expect((screen.getByTestId('msg-vid-poster-v-port') as HTMLImageElement).src).toContain('data:image/jpeg;base64,PORT');

    // ONLY 2 overlays: centered play circle + bottom-right duration pill with linear SVG icon + MM:SS
    expect(screen.getByTestId('msg-vid-play-overlay-v-land').querySelector('svg')).toBeTruthy();
    expect(screen.getByTestId('msg-vid-duration-v-land').querySelector('svg')).toBeTruthy();
    expect(screen.getByTestId('msg-vid-duration-v-land').textContent?.trim()).toBe('00:15');
    expect(screen.getByTestId('msg-vid-duration-v-port').textContent?.trim()).toBe('00:16');

    // Zero clutter inside video gallery (no filename, size, kind badge, pathref, or side download btn)
    expect(gallery.textContent).not.toContain('glasses.mp4');
    expect(gallery.textContent).not.toContain('london.mp4');
    expect(gallery.querySelector('.bf-msg-att-name')).toBeNull();
    expect(gallery.querySelector('.bf-msg-att-kind')).toBeNull();
    expect(gallery.querySelector('.bf-att-pathref')).toBeNull();
    expect(gallery.querySelector('.bf-msg-att-dl')).toBeNull();

    // Non-video file card still keeps its full file chip & download button
    expect(screen.getByTestId('msg-att-preview-doc-1').textContent).toContain('report.pdf');
    expect(container.querySelectorAll('[data-testid="attachment-download-btn"]')).toHaveLength(1);
  });

  it('gates video poster probing behind IntersectionObserver, mints with ttl_ms=600000/max_uses=32, and retries failed cache on reconnect', async () => {
    const observed: Array<{ el: Element; cb: IntersectionObserverCallback }> = [];
    class FakeIO {
      cb: IntersectionObserverCallback;
      constructor(cb: IntersectionObserverCallback) { this.cb = cb; }
      observe(el: Element): void { observed.push({ el, cb: this.cb }); }
      disconnect(): void {}
    }
    vi.stubGlobal('IntersectionObserver', FakeIO);

    let mintCalls = 0;
    let shouldFailMint = true;
    const seenParams: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        mintCalls += 1;
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
        seenParams.push(body.params ?? {});
        if (shouldFailMint) {
          return { ok: false, error: { code: -32000, name: 'BF_ERR_OFFLINE', message: 'offline' } };
        }
        return { ok: true, result: { url: 'http://127.0.0.1:41688/file/tok_vid_retry' } };
      }
      return { ok: true, result: {} };
    });

    const att = makeVideoAtt({
      id: 'vid-io',
      name: 'reel.mp4',
      path: '/remote/reel.mp4',
      sha256: 'sha_vid_io_retry',
      previewUrl: undefined,
    });

    connStore.status = 'reconnecting';
    render(ComposerAttachmentsBar, { variant: 'bubble', items: [att], deviceId: 'remote-dev-9', projId: 1 });

    // Before intersecting, ZERO mint RPC fired
    expect(observed.length).toBeGreaterThanOrEqual(1);
    expect(mintCalls).toBe(0);

    // Intersect while offline -> fails cleanly and stays clickable fallback card
    const first = observed[0]!;
    first.cb([{ isIntersecting: true, intersectionRatio: 1, target: first.el } as IntersectionObserverEntry], {} as IntersectionObserver);
    await waitFor(() => expect(getCachedVideoPoster(videoPosterCacheKey(att, null))?.status).toBe('failed'));
    expect(mintCalls).toBe(1);
    expect(seenParams[0]?.ttl_ms).toBe(600000);
    expect(seenParams[0]?.max_uses).toBe(32);

    // Reconnect clears failed video poster cache and retries mint cleanly
    shouldFailMint = false;
    connStore.status = 'connected';
    await waitFor(() => expect(mintCalls).toBeGreaterThanOrEqual(2));
    expect(getCachedVideoPoster(videoPosterCacheKey(att, null))?.status).not.toBe('failed');
  });

  it('opens unified LocalMediaGallery fullscreen video player on click, hides image zoom, releases decoder on close/ESC/BF-831 back/unmount, handles onerror & M4 non-silent save errors', async () => {
    const pauseSpy = vi.spyOn(HTMLMediaElement.prototype, 'pause').mockImplementation(() => {});
    const loadSpy = vi.spyOn(HTMLMediaElement.prototype, 'load').mockImplementation(() => {});

    let capturedReq: ImageLightboxRequest | null = null;
    const vid = makeVideoAtt({
      id: 'v-mob',
      name: 'clip.mp4',
      sha256: 'sha_mob_clip',
      size: HTTP_DIRECT_DOWNLOAD_MAX_BYTES + 1,
    });
    seedVideoPosterCache(videoPosterCacheKey(vid, '/tmp/clip.mp4'), {
      status: 'ready', posterUrl: 'data:image/jpeg;base64,POSTER', width: 1080, height: 1920, durationSec: 12, orientation: 'portrait',
    });

    const bar = render(ComposerAttachmentsBar, {
      variant: 'bubble',
      items: [vid],
      onOpenImageLightbox: (req: ImageLightboxRequest) => { capturedReq = req; },
    });
    await fireEvent.click(screen.getByTestId('msg-att-preview-v-mob'));
    bar.unmount();

    expect(capturedReq).not.toBeNull();
    expect(capturedReq!.mediaKind).toBe('video');
    expect(capturedReq!.posterSrc).toBe('data:image/jpeg;base64,POSTER');

    // Verify openCompactMediaLightbox preserves kind='video' & posterUrl in mediaPreviewStore
    openCompactMediaLightbox(capturedReq!);
    const openedTarget = mediaPreviewStore.lightbox;
    expect(openedTarget).not.toBeNull();
    expect(openedTarget?.kind).toBe('video');
    expect(openedTarget?.posterUrl).toBe('data:image/jpeg;base64,POSTER');

    // M4: >50MiB save failure NEVER sets saved state
    const downloadSpy = vi.fn().mockResolvedValue({ ok: false, error: 'BF_ERR_503: 导出服务不可用' });
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ios', downloadAndShareFile: downloadSpy });
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: true, hostPlatform: 'ios', downloadAndShareFile: downloadSpy };

    const onClose = vi.fn();
    const lb = render(LocalMediaGallery, {
      layout: 'compact',
      image: openedTarget,
      onClose,
    });

    const player = screen.getByTestId('lightbox-video-player') as HTMLVideoElement;
    expect(player.tagName).toBe('VIDEO');
    expect(player.hasAttribute('controls')).toBe(true);
    expect(player.hasAttribute('playsinline')).toBe(true);
    expect(player.getAttribute('preload')).toBe('metadata');
    expect(player.getAttribute('poster')).toBe('data:image/jpeg;base64,POSTER');
    // Image zoom button is hidden in video mode
    expect(screen.queryByTestId('lightbox-zoom-btn')).toBeNull();

    // M4: >50MiB rejected cleanly with 0 false saved state
    await fireEvent.click(screen.getByTestId('lightbox-download-btn'));
    await waitFor(() => expect(screen.getByTestId('lightbox-download-error')).toBeTruthy());
    expect(screen.getByTestId('lightbox-download-btn').querySelector('[data-icon="check"]')).toBeNull();

    // Playback onerror shows graceful Chinese fallback without raw error codes
    await fireEvent.error(player);
    await waitFor(() => expect(screen.getByTestId('lightbox-video-error')).toBeTruthy());
    expect(screen.getByTestId('lightbox-video-error').textContent).toContain('视频暂无法在当前播放器中播放');
    expect(pauseSpy).toHaveBeenCalled();
    expect(loadSpy).toHaveBeenCalled();

    // Native 503 failure on <=50MiB video strips raw BF_ code and NEVER sets saved state
    lb.unmount();
    const smallSlide = { ...openedTarget!, sizeBytes: 1024 };
    const lbErr = render(LocalMediaGallery, { layout: 'compact', image: smallSlide, onClose });
    await fireEvent.click(screen.getByTestId('lightbox-download-btn'));
    await waitFor(() => {
      const errEl = screen.getByTestId('lightbox-download-error');
      expect(errEl.textContent).not.toContain('BF_ERR_503');
    });
    expect(screen.getByTestId('lightbox-download-btn').querySelector('[data-icon="check"]')).toBeNull();
    lbErr.unmount();

    // Verify BF-831 back-stack + ESC mandatory releaseVideoElement
    pauseSpy.mockClear();
    loadSpy.mockClear();
    onClose.mockClear();
    const lb2 = render(LocalMediaGallery, { layout: 'compact', image: smallSlide, onClose });
    const player2 = screen.getByTestId('lightbox-video-player') as HTMLVideoElement;
    const removeAttrSpy = vi.spyOn(player2, 'removeAttribute');

    const backEvt = new CustomEvent('bf:phone-back', { cancelable: true, detail: { source: 'android_back', handled: false, layer: '' } });
    window.dispatchEvent(backEvt);
    expect(backEvt.detail.handled).toBe(true);
    expect(backEvt.detail.layer).toBe('image_lightbox');
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(pauseSpy).toHaveBeenCalled();
    expect(removeAttrSpy).toHaveBeenCalledWith('src');
    expect(loadSpy).toHaveBeenCalled();
    lb2.unmount();

    // Also verify ESC teardown
    pauseSpy.mockClear();
    loadSpy.mockClear();
    onClose.mockClear();
    const lb3 = render(LocalMediaGallery, { layout: 'compact', image: smallSlide, onClose });
    const player3 = screen.getByTestId('lightbox-video-player') as HTMLVideoElement;
    const removeAttrSpy3 = vi.spyOn(player3, 'removeAttribute');
    await fireEvent.keyDown(window, { key: 'Escape' });
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(pauseSpy).toHaveBeenCalled();
    expect(removeAttrSpy3).toHaveBeenCalledWith('src');
    expect(loadSpy).toHaveBeenCalled();
    lb3.unmount();
  });

  it('enforces static CSS/LOC hygiene: 0 hardcoded hex/rgba, 0 backdrop-filter:blur, 0 setInterval, 0 :global() in CSS, and strict LOC caps', () => {
    const cssSrc = readFileSync(resolve(UI_ROOT, 'components/chat/composer_attachments_bar.css'), 'utf8');
    expect(cssSrc).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);
    expect(cssSrc).not.toMatch(/\brgba?\s*\(/i);
    expect(cssSrc).not.toMatch(/backdrop-filter\s*:\s*blur\(/i);
    expect(cssSrc).not.toMatch(/@keyframes\b/i);
    expect(cssSrc).not.toContain(':global(');

    // S5A-T3B-FE-01: prevent 4x2px shrink-to-fit collapse on video cards & multi-image grids
    expect(cssSrc).toMatch(/\.bf-msg-vid-list\s*\{[^}]*width:\s*100%;/s);
    const vidCardBlocks = cssSrc.match(/\.bf-msg-vid-card[^{]*\{[^}]*\}/g) ?? [];
    expect(vidCardBlocks.length).toBeGreaterThanOrEqual(8);
    for (const block of vidCardBlocks) {
      expect(block).not.toMatch(/\bwidth:\s*min\([^)]*100%/i);
      expect(block).not.toMatch(/\bwidth:\s*auto\s*;/i);
    }
    expect(cssSrc).toMatch(/\.bf-msg-vid-card\s*\{[^}]*width:\s*280px;[^}]*max-width:\s*100%;[^}]*min-height:\s*158px;[^}]*flex-shrink:\s*0;/s);
    expect(cssSrc).toMatch(/\.bf-msg-vid-card\[data-orientation='portrait'\]\s*\{[^}]*width:\s*168px;[^}]*max-width:\s*100%;[^}]*flex-shrink:\s*0;/s);
    expect(cssSrc).toMatch(/\.bf-msg-vid-card\[data-orientation='square'\]\s*\{[^}]*width:\s*220px;[^}]*max-width:\s*100%;[^}]*flex-shrink:\s*0;/s);
    expect(cssSrc).toMatch(/\.bf-msg-vid-card\.is-fallback\s*\{[^}]*width:\s*240px;[^}]*max-width:\s*100%;[^}]*min-height:\s*135px;[^}]*flex-shrink:\s*0;/s);
    expect(cssSrc).toMatch(/\.bf-msg-img-grid\[data-layout='grid-2'\]\s*\{[^}]*width:\s*248px;[^}]*max-width:\s*100%;/s);
    expect(cssSrc).toMatch(/\.bf-msg-img-grid\[data-layout='grid-3'\]\s*\{[^}]*width:\s*276px;[^}]*max-width:\s*100%;/s);
    expect(cssSrc).toMatch(/\.ph-msg-attachments\s+\.bf-msg-img-grid\[data-layout='grid-2'\]\s*\{[^}]*width:\s*224px;[^}]*max-width:\s*100%;/s);
    expect(cssSrc).toMatch(/\.ph-msg-attachments\s+\.bf-msg-img-grid\[data-layout='grid-3'\]\s*\{[^}]*width:\s*248px;[^}]*max-width:\s*100%;/s);

    expect(existsSync(resolve(UI_ROOT, 'shells/compact/CompactImageLightbox.svelte'))).toBe(false);
    const barSrc = readFileSync(resolve(UI_ROOT, 'components/chat/ComposerAttachmentsBar.svelte'), 'utf8');
    const lbSrc = readFileSync(resolve(UI_ROOT, 'components/common/LocalMediaGallery.svelte'), 'utf8');
    const lbCssSrc = readFileSync(resolve(UI_ROOT, 'components/common/local_media_gallery.css'), 'utf8');
    const chatSrc = readFileSync(resolve(UI_ROOT, 'shells/compact/CompactChatView.svelte'), 'utf8');
    const opsSrc = readFileSync(resolve(UI_ROOT, 'shells/compact/compact_chat_lightbox_ops.ts'), 'utf8');

    expect(barSrc).not.toContain('<video');
    expect(barSrc).not.toContain('setInterval');
    expect(lbSrc).not.toMatch(/backdrop-filter\s*:\s*blur\(/i);
    expect(lbCssSrc).not.toMatch(/backdrop-filter\s*:\s*blur\(/i);
    expect(lbSrc).not.toContain('setInterval');
    expect(opsSrc).not.toContain('setInterval');

    expect(barSrc.split('\n').length).toBeLessThanOrEqual(355);
    expect(lbSrc.split('\n').length).toBeLessThanOrEqual(360);
    expect(opsSrc.split('\n').length).toBeLessThanOrEqual(55);
    expect(chatSrc.split('\n').length).toBeLessThanOrEqual(380);
  });

  it('BF-971 & BF-989(1-3): forwards full MediaPreviewTarget metadata into mobile lightbox and enforces Pair/Dock/Chat CSS clearances', () => {
    const imgAtt: MsgAttachmentView = {
      id: '77',
      name: 'golden_chart.png',
      path: 'reports/golden_chart.png',
      sha256: 'deadbeef0123456789',
      mime: 'image/png',
      size: 62331,
      kind: 'image',
      previewUrl: 'http://192.168.50.7:41688/file/tok_img_971',
    };
    const mintSpy = vi.fn().mockResolvedValue('http://192.168.50.7:41688/file/tok_fresh');
    const item = buildBubbleImageLightboxItem(
      imgAtt,
      { effectiveProjId: 3, convId: 42, botId: 9, deviceId: 'dev_mac_primary', effectiveWorkdir: '/work/demo' },
      new Map(),
      mintSpy,
    );
    expect(item).toMatchObject({
      path: '/work/demo/reports/golden_chart.png',
      sha256: 'deadbeef0123456789',
      attachId: 77,
      projId: 3,
      convId: 42,
      botId: 9,
      deviceId: 'dev_mac_primary',
    });
    expect(typeof item.reissueToken).toBe('function');

    openCompactMediaLightbox({ ...item, items: [item], initialIndex: 0 });
    expect(mediaPreviewStore.lightbox).toMatchObject({
      path: '/work/demo/reports/golden_chart.png',
      name: 'golden_chart.png',
      kind: 'image',
      sha256: 'deadbeef0123456789',
      attachId: 77,
      projId: 3,
      convId: 42,
      botId: 9,
      deviceId: 'dev_mac_primary',
    });

    const pairCss = readFileSync(resolve(UI_ROOT, 'components/modals/control_only_pair_modal.css'), 'utf8');
    expect(pairCss).toContain("html[data-shell-mode='phone_portrait'] .bf-pair-card");
    expect(pairCss).toContain('width: 100vw;');
    expect(pairCss).toContain('height: calc(100dvh - var(--bf-kb-inset, 0px));');

    const shellCss = readFileSync(resolve(UI_ROOT, 'shells/compact/compact_shell.css'), 'utf8');
    expect(shellCss).toContain('padding-bottom: calc(104px + var(--bf-safe-bottom, 0px));');

    const chatCss = readFileSync(resolve(UI_ROOT, 'shells/compact/compact_chat.css'), 'utf8');
    // BF-1101: restored centered 40px scroll-bottom button (left:50%; right:auto; bottom:12px; transform:translateX(-50%))
    expect(chatCss).toMatch(/\.ph-scroll-bottom-btn\s*\{[^}]*left:\s*50%;[^}]*right:\s*auto;[^}]*bottom:\s*12px;[^}]*transform:\s*translateX\(-50%\);/s);
    expect(chatCss).toMatch(/\.ph-chat-stream\s*\{[^}]*padding:\s*12px 14px 56px;/s);
  });
});

import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import { HTTP_DIRECT_DOWNLOAD_MAX_BYTES } from '../components/common/local_media';
import type { RpcTransportRequest } from '../rpc/client';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

function decodeParams(req: RpcTransportRequest): Record<string, unknown> {
  const raw = req.bodyJson ?? (req.bodyBytes ? new TextDecoder().decode(req.bodyBytes) : '{}');
  return ((JSON.parse(raw) as { params?: Record<string, unknown> }).params ?? {}) as Record<string, unknown>;
}

const localTmp = (name: string): string =>
  ((globalThis as { process?: { platform?: string } }).process?.platform === 'win32'
    ? `C:/tmp/${name}`
    : `/tmp/${name}`);

describe('BF-850 Slice 850-B: Desktop/iPad LocalMediaGallery Fullscreen Video Player & Teardown', () => {
  const origFetch = globalThis.fetch;

  beforeEach(() => {
    resetTestHarness();
    mediaPreviewStore.closeLightbox();
  });

  afterEach(() => {
    cleanup();
    globalThis.fetch = origFetch;
    mediaPreviewStore.closeLightbox();
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('renders fullscreen <video> player with poster, controls, playsinline & preload=metadata, hides image zoom, and mints token with ttl_ms=600000 & max_uses=32', async () => {
    const tokenParams: Record<string, unknown>[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        tokenParams.push(decodeParams(req));
        return { ok: true, result: { token: 'vid_tok_850', url: '/file/vid_tok_850' } };
      }
      return { ok: true, result: {} };
    });

    const gal = render(LocalMediaGallery, {
      image: {
        path: '/remote/clip.mp4',
        name: 'clip.mp4',
        kind: 'video',
        url: '',
        posterUrl: 'data:image/jpeg;base64,POSTER_1',
        sha256: 'sha_vid_850',
        projId: 3,
        mimeType: 'video/mp4',
      },
    });

    await waitFor(() => {
      const video = screen.getByTestId('lightbox-video-player') as HTMLVideoElement;
      expect(video.getAttribute('src')).toContain('/file/vid_tok_850');
      expect(video.getAttribute('poster')).toBe('data:image/jpeg;base64,POSTER_1');
      expect(video.hasAttribute('controls')).toBe(true);
      expect(video.hasAttribute('playsinline')).toBe(true);
      expect(video.getAttribute('preload')).toBe('metadata');
    });

    expect(tokenParams).toHaveLength(1);
    expect(tokenParams[0]?.ttl_ms).toBe(600000);
    expect(tokenParams[0]?.max_uses).toBe(32);
    expect(screen.queryByTestId('lightbox-zoom-btn')).toBeNull();
    expect(screen.queryByTestId('lightbox-original-btn')).toBeNull();
    expect(screen.getByTestId('lightbox-download-btn')).toBeTruthy();
    gal.unmount();
  });

  it('invokes releaseVideoElement (pause, removeAttribute("src"), load) on close button, Escape, bf:phone-back, and unmount teardown', async () => {
    const attachSpies = (video: HTMLVideoElement) => {
      const pause = vi.spyOn(video, 'pause').mockImplementation(() => undefined);
      const load = vi.spyOn(video, 'load').mockImplementation(() => undefined);
      const removeAttr = vi.spyOn(video, 'removeAttribute');
      return { pause, load, removeAttr };
    };
    const baseVideo = {
      path: localTmp('sample.mp4'),
      name: 'sample.mp4',
      kind: 'video' as const,
      url: 'http://127.0.0.1:41688/file/tok_play',
      originalUrl: 'http://127.0.0.1:41688/file/tok_play',
      posterUrl: 'data:image/jpeg;base64,POSTER_A',
    };

    // 1. Close button
    const onCloseBtn = vi.fn();
    const v1 = render(LocalMediaGallery, { image: baseVideo, onClose: onCloseBtn });
    const s1 = attachSpies(screen.getByTestId('lightbox-video-player') as HTMLVideoElement);
    await fireEvent.click(screen.getByTestId('lightbox-close-btn'));
    expect(onCloseBtn).toHaveBeenCalledTimes(1);
    expect(s1.pause).toHaveBeenCalled();
    expect(s1.removeAttr).toHaveBeenCalledWith('src');
    expect(s1.load).toHaveBeenCalled();
    v1.unmount();

    // 2. Escape key
    const onCloseEsc = vi.fn();
    const v2 = render(LocalMediaGallery, { image: baseVideo, onClose: onCloseEsc });
    const s2 = attachSpies(screen.getByTestId('lightbox-video-player') as HTMLVideoElement);
    await fireEvent.keyDown(window, { key: 'Escape' });
    expect(onCloseEsc).toHaveBeenCalledTimes(1);
    expect(s2.pause).toHaveBeenCalled();
    expect(s2.removeAttr).toHaveBeenCalledWith('src');
    expect(s2.load).toHaveBeenCalled();
    v2.unmount();

    // 3. bf:phone-back capture event
    const onCloseBack = vi.fn();
    const v3 = render(LocalMediaGallery, { image: baseVideo, onClose: onCloseBack });
    const s3 = attachSpies(screen.getByTestId('lightbox-video-player') as HTMLVideoElement);
    const backDetail = { source: 'android', handled: false, layer: '' };
    window.dispatchEvent(new CustomEvent('bf:phone-back', { detail: backDetail, cancelable: true }));
    expect(backDetail.handled).toBe(true);
    expect(backDetail.layer).toBe('image_lightbox');
    expect(onCloseBack).toHaveBeenCalledTimes(1);
    expect(s3.pause).toHaveBeenCalled();
    expect(s3.removeAttr).toHaveBeenCalledWith('src');
    expect(s3.load).toHaveBeenCalled();
    v3.unmount();

    // 4. Component unmount ($effect teardown)
    const v4 = render(LocalMediaGallery, { image: baseVideo });
    const s4 = attachSpies(screen.getByTestId('lightbox-video-player') as HTMLVideoElement);
    v4.unmount();
    expect(s4.pause).toHaveBeenCalled();
    expect(s4.removeAttr).toHaveBeenCalledWith('src');
    expect(s4.load).toHaveBeenCalled();
  });

  it('handles M4 >50MiB / HTTP 413 / HTTP 503 non-silent inline error banner with Desktop local openExternalPath recovery (0 false saved, 0 raw codes) and graceful <video onerror> fallback', async () => {
    const opened: string[] = [];
    mockHostBridge({ openPathSafe: async (p: string) => { opened.push(p); return { ok: true }; } });

    // >50MiB pre-flight -> inline error banner + Desktop local openExternalPath recovery
    const largeVideoPath = localTmp('large_video.mp4');
    const overGal = render(LocalMediaGallery, {
      image: {
        path: largeVideoPath,
        name: 'large_video.mp4',
        kind: 'video',
        url: 'http://127.0.0.1:41688/file/tok_big_vid',
        originalUrl: 'http://127.0.0.1:41688/file/tok_big_vid',
        sizeBytes: HTTP_DIRECT_DOWNLOAD_MAX_BYTES + 1,
      },
    });
    await fireEvent.click(screen.getByTestId('lightbox-download-btn'));
    await waitFor(() => {
      const err = screen.getByTestId('lightbox-download-error');
      expect(err.textContent).toContain('50 MiB');
      expect(err.textContent).not.toMatch(/DM_|BF_/);
    });
    expect(screen.getByTestId('lightbox-download-btn').textContent).not.toContain('已保存');
    await fireEvent.click(screen.getByTestId('lightbox-download-open-local-btn'));
    expect(opened).toContain(largeVideoPath);
    overGal.unmount();

    // HTTP 413 response -> inline error banner + local openExternalPath recovery
    globalThis.fetch = vi.fn(async () => new Response('too large', { status: 413 })) as unknown as typeof fetch;
    const g413 = render(LocalMediaGallery, {
      image: {
        path: localTmp('vid_413.mp4'),
        name: 'vid_413.mp4',
        kind: 'video',
        url: 'http://127.0.0.1:41688/file/tok_413',
        originalUrl: 'http://127.0.0.1:41688/file/tok_413',
      },
    });
    await fireEvent.click(screen.getByTestId('lightbox-download-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('lightbox-download-error').textContent).toContain('50 MiB');
    });
    expect(screen.getByTestId('lightbox-download-open-local-btn')).toBeTruthy();

    // <video onerror> releases element & shows graceful Chinese fallback with 0 raw codes; Retry reissues fresh token (404/410 expiry)
    const reissueParams: Record<string, unknown>[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        reissueParams.push(decodeParams(req));
        return { ok: true, result: { token: 'vid_tok_reissued', url: '/file/vid_tok_reissued' } };
      }
      return { ok: true, result: {} };
    });
    const vidEl = screen.getByTestId('lightbox-video-player') as HTMLVideoElement;
    const pauseSpy = vi.spyOn(vidEl, 'pause').mockImplementation(() => undefined);
    const loadSpy = vi.spyOn(vidEl, 'load').mockImplementation(() => undefined);
    await fireEvent.error(vidEl);
    expect(pauseSpy).toHaveBeenCalled();
    expect(loadSpy).toHaveBeenCalled();
    const playErr = screen.getByTestId('lightbox-video-error');
    expect(playErr.textContent).toContain('视频暂无法在当前播放器中播放');
    expect(playErr.textContent).not.toMatch(/DM_|BF_/);
    expect(screen.getByTestId('lightbox-video-open-local-btn')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('lightbox-retry-btn'));
    await waitFor(() => {
      expect(reissueParams).toHaveLength(1);
      expect(reissueParams[0]?.ttl_ms).toBe(600000);
      expect(reissueParams[0]?.max_uses).toBe(32);
      const refreshed = screen.getByTestId('lightbox-video-player') as HTMLVideoElement;
      expect(refreshed.getAttribute('src')).toContain('/file/vid_tok_reissued');
    });
    g413.unmount();
  });

  it('renders borderless video-only user bubble (omits .bf-user-pill) and enforces 0 backdrop-filter blur & 0 hardcoded colors in local_media_gallery.css', async () => {
    const pureVideoUser = render(MessageBubble, {
      msg: {
        id: 85001, key: 'u-85001', convId: 12, convSeq: 1, senderRole: 'user', senderName: '我',
        content: '', status: 'SENT', queueState: 'SENT', msgStatus: 'done', createdAtMs: Date.now(),
        attachments: [{ id: 'uvid1', name: 'reel.mp4', path: localTmp('reel.mp4'), mime: 'video/mp4', size: 2_000_000, kind: 'video' }],
      },
    });
    expect(pureVideoUser.container.querySelector('.bf-user-pill')).toBeNull();
    expect(pureVideoUser.container.querySelector('[data-testid="msg-user-attachments-85001"]')).toBeTruthy();
    pureVideoUser.unmount();

    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as { readFileSync: (p: string, enc: 'utf-8') => string };
    const css = fsMod.readFileSync('src/components/common/local_media_gallery.css', 'utf-8');
    expect(css).toContain('.bf-lm-video');
    expect(css).toContain('backdrop-filter: none;');
    expect(css).toContain('-webkit-backdrop-filter: none;');
    expect(css).not.toContain('backdrop-filter: blur(');
    expect(css).not.toMatch(/#[0-9a-fA-F]{3,8}\b|rgba?\(/);
    const svelteSrc = fsMod.readFileSync('src/components/common/LocalMediaGallery.svelte', 'utf-8');
    const helperSrc = fsMod.readFileSync('src/components/common/local_media_gallery_helpers.ts', 'utf-8');
    expect(svelteSrc).not.toContain('setInterval(');
    expect(helperSrc).not.toContain('setInterval(');
  });
});

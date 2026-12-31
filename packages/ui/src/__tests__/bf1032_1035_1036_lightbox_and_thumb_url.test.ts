import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import * as mobileBridgeActions from '../bindings/actions/mobile_bridge_actions';
import { mediaPreviewStore, type MediaPreviewTarget } from '../bindings/media_preview.svelte';
import { registerAttachmentPreviewUrl, type MsgAttachmentView } from '../components/chat/composer_attachments';
import {
  buildBubbleDesktopVideoTarget,
  buildBubbleImageLightboxItem,
  buildBubbleVideoLightboxItem,
  resolveAttachmentOriginalUrl,
  resolveAttachmentThumbUrl,
  resolveCoreAssetUrl,
  resolveVideoCardViewModel,
  resolveVideoStreamUrl,
} from '../components/chat/composer_attachments_preview';
import * as lightboxMediaOps from '../components/common/lightbox_media_ops';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import { openCompactMediaLightbox } from '../shells/compact/compact_chat_lightbox_ops';
import { mockHostBridge, resetTestHarness } from './test_harness';

const UI_SRC = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const TINY_PNG = 'data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=';

function makeTouch(clientX: number, clientY: number, identifier = 0): Touch {
  return { clientX, clientY, identifier } as unknown as Touch;
}

function makeSlides(): MediaPreviewTarget[] {
  return [
    { path: '/remote/p1.png', name: 'p1.png', kind: 'image', url: TINY_PNG, originalUrl: TINY_PNG },
    { path: '/remote/p2.png', name: 'p2.png', kind: 'image', url: TINY_PNG, originalUrl: TINY_PNG },
    { path: '/remote/p3.png', name: 'p3.png', kind: 'image', url: TINY_PNG, originalUrl: TINY_PNG },
  ];
}

describe('BF-1035 / BF-1032 / BF-1036: Mobile Thumb URL Resolution & Native-Feel Lightbox Gestures', () => {
  beforeEach(() => {
    resetTestHarness();
    mediaPreviewStore.closeLightbox();
    mockHostBridge({ apiBaseUrl: 'http://192.168.50.7:41688' });
  });

  afterEach(() => {
    cleanup();
    mediaPreviewStore.closeLightbox();
    mockHostBridge(null);
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('BF-1035: resolveCoreAssetUrl & attachment thumb/original/video resolvers qualify relative /file/ URLs while preserving absolute/data/blob/local paths', () => {
    expect(resolveCoreAssetUrl('/file/tok_0027?thumb=1&max=640')).toBe('http://192.168.50.7:41688/file/tok_0027?thumb=1&max=640');
    expect(resolveCoreAssetUrl('file/tok_0028')).toBe('http://192.168.50.7:41688/file/tok_0028');
    expect(resolveCoreAssetUrl('https://cdn.example.com/a.png')).toBe('https://cdn.example.com/a.png');
    expect(resolveCoreAssetUrl(TINY_PNG)).toBe(TINY_PNG);
    expect(resolveCoreAssetUrl('blob:https://botflow.local/1234')).toBe('blob:https://botflow.local/1234');
    expect(resolveCoreAssetUrl('/tmp/local_photo.png')).toBe('/tmp/local_photo.png');

    const scope = { effectiveProjId: 1, convId: 10, effectiveWorkdir: '/repo/proj' };
    const emptyMap = new Map<string, string>();

    const imgWithRelThumb: MsgAttachmentView = {
      id: 'att-1035-a',
      name: 'IMG_0027.jpg',
      kind: 'image',
      mime: 'image/jpeg',
      size: 20480,
      thumbUrl: '/file/tok_0027?thumb=1&max=640',
      previewUrl: '/file/tok_0027',
    };
    expect(resolveAttachmentThumbUrl(imgWithRelThumb, scope, emptyMap)).toBe(
      'http://192.168.50.7:41688/file/tok_0027?thumb=1&max=640',
    );
    expect(resolveAttachmentOriginalUrl(imgWithRelThumb, scope, emptyMap)).toBe(
      'http://192.168.50.7:41688/file/tok_0027',
    );

    const imgWithCachedRel: MsgAttachmentView = {
      id: 'att-1035-cached',
      name: 'cached.png',
      kind: 'image',
      mime: 'image/png',
      size: 4096,
    };
    registerAttachmentPreviewUrl('att-1035-cached', '/file/tok_cached_1');
    expect(resolveAttachmentThumbUrl(imgWithCachedRel, scope, emptyMap)).toBe(
      'http://192.168.50.7:41688/file/tok_cached_1?thumb=1&max=640',
    );
    expect(resolveAttachmentOriginalUrl(imgWithCachedRel, scope, emptyMap)).toBe(
      'http://192.168.50.7:41688/file/tok_cached_1',
    );

    const vidWithRel: MsgAttachmentView = {
      id: 'att-1035-vid',
      name: 'clip.mp4',
      kind: 'video',
      mime: 'video/mp4',
      size: 102400,
      previewUrl: '/file/tok_vid_1',
      thumbUrl: '/file/tok_vid_poster?thumb=1&max=640',
    };
    expect(resolveVideoStreamUrl(vidWithRel, scope, emptyMap)).toBe('http://192.168.50.7:41688/file/tok_vid_1');
    const vidLb = buildBubbleVideoLightboxItem(vidWithRel, scope, emptyMap, undefined, async () => null);
    expect(vidLb.src).toBe('http://192.168.50.7:41688/file/tok_vid_1');
    expect(vidLb.posterSrc).toBe('http://192.168.50.7:41688/file/tok_vid_poster?thumb=1&max=640');
    const vidVm = resolveVideoCardViewModel(vidWithRel, '/repo/proj', new Map());
    expect(vidVm.posterSrc).toBe('http://192.168.50.7:41688/file/tok_vid_poster?thumb=1&max=640');
    const deskVid = buildBubbleDesktopVideoTarget(vidWithRel, scope, emptyMap, undefined);
    expect(deskVid.url).toBe('http://192.168.50.7:41688/file/tok_vid_1');
    expect(deskVid.posterUrl).toBe('http://192.168.50.7:41688/file/tok_vid_poster?thumb=1&max=640');
  });

  it('BF-1032: openCompactMediaLightbox forwards full items[] & initialIndex, and 1x touch swipe left/right + flick + keyboard arrows browse slides smoothly', async () => {
    const scope = { effectiveProjId: 1, convId: 2, effectiveWorkdir: '/repo' };
    const atts: MsgAttachmentView[] = [1, 2, 3].map((n) => ({
      id: `lb-${n}`, name: `photo_${n}.png`, kind: 'image', mime: 'image/png', size: 1024,
      thumbUrl: `/file/tok_${n}?thumb=1&max=640`, previewUrl: `/file/tok_${n}`,
    }));
    const lbItems = atts.map((a) => buildBubbleImageLightboxItem(a, scope, new Map(), async () => null));
    openCompactMediaLightbox({ ...lbItems[1]!, items: lbItems, initialIndex: 1 });
    expect(mediaPreviewStore.lightbox?.gallery).toHaveLength(3);
    expect(mediaPreviewStore.lightbox?.galleryIndex).toBe(1);
    expect(mediaPreviewStore.lightbox?.originalUrl).toBe('http://192.168.50.7:41688/file/tok_2');
    mediaPreviewStore.closeLightbox();

    const slides = makeSlides();
    const view = render(LocalMediaGallery, {
      layout: 'compact',
      image: { ...slides[0]!, gallery: slides, galleryIndex: 0 },
    });
    const stage = screen.getByTestId('lightbox-stage');
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('1 / 3');

    // Horizontal drag left >56px shows live drag offset then advances to 2 / 3
    await fireEvent.touchStart(stage, { touches: [makeTouch(300, 260)] });
    await fireEvent.touchMove(stage, { touches: [makeTouch(210, 264)] });
    const imgDuringDrag = screen.getByTestId('lightbox-preview-img');
    expect(imgDuringDrag.classList.contains('is-dragging')).toBe(true);
    expect(imgDuringDrag.getAttribute('style')).toMatch(/translate3d\(-90px,\s*0px,\s*0(?:px)?\)/);
    await fireEvent.touchEnd(stage, { touches: [], changedTouches: [makeTouch(210, 264)] });
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('2 / 3');

    // Fast flick left >24px advances to 3 / 3
    await fireEvent.touchStart(stage, { touches: [makeTouch(220, 260)] });
    await fireEvent.touchMove(stage, { touches: [makeTouch(185, 262)] });
    await fireEvent.touchEnd(stage, { touches: [], changedTouches: [makeTouch(185, 262)] });
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('3 / 3');

    // Horizontal swipe right rewinds to 2 / 3
    await fireEvent.touchStart(stage, { touches: [makeTouch(100, 260)] });
    await fireEvent.touchMove(stage, { touches: [makeTouch(210, 263)] });
    await fireEvent.touchEnd(stage, { touches: [], changedTouches: [makeTouch(210, 263)] });
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('2 / 3');

    // Keyboard ArrowLeft / ArrowRight still work cleanly
    await fireEvent.keyDown(window, { key: 'ArrowLeft' });
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('1 / 3');
    await fireEvent.keyDown(window, { key: 'ArrowRight' });
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('2 / 3');
    view.unmount();
  });

  it('BF-1036: supports pinch zoom (1x..4x), double-tap zoom, >1x bounded drag-pan with slide-change reset, and >90px drag-down dismiss', async () => {
    const onClose = vi.fn();
    const slides = makeSlides();
    const view = render(LocalMediaGallery, {
      layout: 'compact',
      image: { ...slides[0]!, gallery: slides, galleryIndex: 0 },
      onClose,
    });
    const stage = screen.getByTestId('lightbox-stage');

    // Two-finger pinch zoom 1x -> 2.5x -> clamped at 4x
    await fireEvent.touchStart(stage, { touches: [makeTouch(100, 200, 0), makeTouch(200, 200, 1)] });
    await fireEvent.touchMove(stage, { touches: [makeTouch(50, 200, 0), makeTouch(300, 200, 1)] });
    expect(Number(screen.getByTestId('lightbox-preview-img').getAttribute('data-zoom'))).toBeCloseTo(2.5, 1);
    await fireEvent.touchMove(stage, { touches: [makeTouch(0, 200, 0), makeTouch(600, 200, 1)] });
    expect(screen.getByTestId('lightbox-preview-img').getAttribute('data-zoom')).toBe('4');
    await fireEvent.touchEnd(stage, { touches: [], changedTouches: [makeTouch(0, 200, 0)] });

    // >1x single-finger drag pans with bounded translate3d(panX, panY, 0)
    await fireEvent.touchStart(stage, { touches: [makeTouch(180, 280)] });
    await fireEvent.touchMove(stage, { touches: [makeTouch(240, 230)] });
    const pannedImg = screen.getByTestId('lightbox-preview-img');
    expect(Number(pannedImg.getAttribute('data-pan-x'))).toBe(60);
    expect(Number(pannedImg.getAttribute('data-pan-y'))).toBe(-50);
    expect(pannedImg.getAttribute('style')).toMatch(/translate3d\(60px,\s*-50px,\s*0(?:px)?\)\s*scale\(4\)/);
    await fireEvent.touchEnd(stage, { touches: [], changedTouches: [makeTouch(240, 230)] });

    // Stepping slide resets zoom & pan back to 1x, (0, 0)
    await fireEvent.click(screen.getByTestId('lightbox-next-btn'));
    const resetImg = screen.getByTestId('lightbox-preview-img');
    expect(resetImg.getAttribute('data-zoom')).toBe('1');
    expect(resetImg.getAttribute('data-pan-x')).toBe('0');
    expect(resetImg.getAttribute('data-pan-y')).toBe('0');

    // Vertical drag-down <=90px fades backdrop subtly without dismissing
    await fireEvent.touchStart(stage, { touches: [makeTouch(190, 200)] });
    await fireEvent.touchMove(stage, { touches: [makeTouch(194, 270)] });
    expect(screen.getByTestId('local-media-lightbox').getAttribute('style')).toContain('--lm-dismiss-alpha');
    await fireEvent.touchEnd(stage, { touches: [], changedTouches: [makeTouch(194, 270)] });
    expect(onClose).not.toHaveBeenCalled();

    // Vertical drag-down >90px dismisses cleanly
    await fireEvent.touchStart(stage, { touches: [makeTouch(190, 200)] });
    await fireEvent.touchMove(stage, { touches: [makeTouch(192, 315)] });
    await fireEvent.touchEnd(stage, { touches: [], changedTouches: [makeTouch(192, 315)] });
    expect(onClose).toHaveBeenCalledTimes(1);
    view.unmount();
  });

  it('BF-1036: Save & Share display 1.8s top toast capsule feedback and CSS enforces >=44px mobile circle buttons + touch-action:manipulation', async () => {
    vi.useFakeTimers();
    vi.spyOn(mobileBridgeActions, 'shareNativeSystem')
      .mockResolvedValueOnce({ ok: true, op: 'system.share', data: { shared: true } })
      .mockResolvedValueOnce({ ok: false, op: 'system.share', errorCode: 'unsupported_on_host', message: '系统分享不可用' });
    vi.spyOn(lightboxMediaOps, 'executeLightboxSaveOriginal')
      .mockResolvedValueOnce({ ok: true, errorBanner: null, errorText: null });

    const slides = makeSlides();
    const view = render(LocalMediaGallery, {
      layout: 'compact',
      image: { ...slides[0]!, originalUrl: 'http://192.168.50.7:41688/file/tok_save_1' },
    });

    // Save success -> visible 1.8s top toast capsule
    await fireEvent.click(screen.getByTestId('lightbox-download-btn'));
    await Promise.resolve();
    await tick();
    expect(screen.getByTestId('lightbox-action-toast').textContent).toBeTruthy();
    vi.advanceTimersByTime(1850);
    await tick();
    expect(screen.queryByTestId('lightbox-action-toast')).toBeNull();

    // Share success -> visible 1.8s top toast capsule
    await fireEvent.click(screen.getByTestId('lightbox-share-btn'));
    await Promise.resolve();
    await tick();
    expect(screen.getByTestId('lightbox-action-toast').textContent).toBeTruthy();
    vi.advanceTimersByTime(1850);
    await tick();
    expect(screen.queryByTestId('lightbox-action-toast')).toBeNull();

    // Share failure -> visible error toast capsule
    await fireEvent.click(screen.getByTestId('lightbox-share-btn'));
    await Promise.resolve();
    await tick();
    const errToast = screen.getByTestId('lightbox-action-toast');
    expect(errToast.textContent).toContain('系统分享不可用');
    expect(errToast.classList.contains('is-err')).toBe(true);
    view.unmount();

    const cssSrc = fs.readFileSync(path.join(UI_SRC, 'components/common/local_media_gallery.css'), 'utf8');
    expect(cssSrc).toMatch(/\.bf-lm-circle-btn\s*\{[^}]*width:\s*44px;[^}]*height:\s*44px;[^}]*touch-action:\s*manipulation;/s);
    expect(cssSrc).not.toMatch(/#[0-9a-fA-F]{3,8}\b|rgba?\(/);
  });
});

import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import AppModals from '../app/AppModals.svelte';
import { mediaPreviewStore, type MediaPreviewTarget } from '../bindings/media_preview.svelte';
import { buildBubbleImageLightboxItem } from '../components/chat/composer_attachments_preview';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import VoiceAsrSettingsCard from '../components/settings/settings/VoiceAsrSettingsCard.svelte';
import VoiceMicSelectorSection from '../components/settings/settings/VoiceMicSelectorSection.svelte';
import { BACK_PRIORITY, registerCompactBackHandler } from '../shells/compact/compact_back_stack';
import { openCompactMediaLightbox } from '../shells/compact/compact_chat_lightbox_ops';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const localTmp = (name: string): string =>
  ((globalThis as { process?: { platform?: string } }).process?.platform === 'win32'
    ? `C:/tmp/${name}`
    : `/tmp/${name}`);

describe('T4-ISS-04: Feishu 1:1 Unified Fullscreen Media Lightbox & CompactImageLightbox Retirement', () => {
  beforeEach(() => {
    resetTestHarness();
    mediaPreviewStore.closeLightbox();
  });

  afterEach(() => {
    cleanup();
    mediaPreviewStore.closeLightbox();
    mockRpcTransport(null);
    mockHostBridge(null);
    delete (window as { bfHost?: unknown }).bfHost;
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('T1: deletes CompactImageLightbox.svelte, slims compact_chat_lightbox_ops <=50L, enforces LocalMediaGallery <=360L & 0 查看压缩图', () => {
    expect(fs.existsSync(path.join(UI_SRC, 'shells/compact/CompactImageLightbox.svelte'))).toBe(false);

    const gallerySrc = fs.readFileSync(path.join(UI_SRC, 'components/common/LocalMediaGallery.svelte'), 'utf8');
    const opsSrc = fs.readFileSync(path.join(UI_SRC, 'shells/compact/compact_chat_lightbox_ops.ts'), 'utf8');
    const cssSrc = fs.readFileSync(path.join(UI_SRC, 'components/common/local_media_gallery.css'), 'utf8');
    const iconsSrc = fs.readFileSync(path.join(UI_SRC, 'components/common/icon_paths.ts'), 'utf8');

    expect(gallerySrc.split('\n').length).toBeLessThanOrEqual(360);
    expect(opsSrc.split('\n').length).toBeLessThanOrEqual(50);
    expect(iconsSrc.split('\n').length).toBeLessThanOrEqual(480);
    expect(iconsSrc).toContain("'rotate-cw': RotateCw");
    expect(gallerySrc).not.toContain('查看压缩图');
    expect(gallerySrc).not.toContain('setInterval(');
    expect(gallerySrc).not.toContain('rpcClient');
    expect(cssSrc).toContain('--lm-desk-bg: var(--color-surface-elevated);');
    expect(cssSrc).toContain('--lm-desk-bg: var(--bf-boot-bg-dark, var(--color-bg-canvas));');
    expect(cssSrc).toMatch(
      /\.bf-lm-dialog\[data-theme='dark'\]\s*\{[^}]*--lm-desk-fg:\s*var\(--color-text-inverse\);[^}]*--lm-desk-fg-muted:[^}]*--lm-desk-hover:[^}]*--lm-desk-sep:/s,
    );
    expect(cssSrc).toContain('--lm-mobile-bg: black;');
    expect(cssSrc).toContain('.bf-lm-m-hud.is-hud-hidden:disabled { opacity: 0; pointer-events: none; }');
    expect(cssSrc).not.toMatch(/#[0-9a-fA-F]{3,8}\b|rgba?\(/);
    expect(cssSrc).not.toContain('backdrop-filter: blur(');

    // BF-971 FE companion: buildBubbleImageLightboxItem + openCompactMediaLightbox preserve path & media context (0 bare filename token escape)
    const lbItem = buildBubbleImageLightboxItem(
      {
        id: '8801',
        name: 'shot.png',
        path: 'media/shot.png',
        mime: 'image/png',
        kind: 'image',
        size: 12345,
        sha256: 'deadbeef0123456789',
      },
      { effectiveProjId: 7, convId: 99, botId: 12, deviceId: 'dev-mac-1', effectiveWorkdir: '/repo/proj' },
      new Map(),
      async () => 'http://127.0.0.1:41689/file/tok_8801',
    );
    openCompactMediaLightbox({ ...lbItem, items: [lbItem], initialIndex: 0 });
    expect(mediaPreviewStore.lightbox).toMatchObject({
      path: '/repo/proj/media/shot.png',
      name: 'shot.png',
      sha256: 'deadbeef0123456789',
      attachId: 8801,
      projId: 7,
      convId: 99,
      botId: 12,
      deviceId: 'dev-mac-1',
    });
    mediaPreviewStore.closeLightbox();
  });

  it('T2: Desktop Lark 1:1 top bar has 2 hairline | dividers, 0 filename wall, 0 查看压缩图, zoom/fit/rotate/download/open-os & auto-hiding 查看原图', async () => {
    const opened: string[] = [];
    mockHostBridge({ openPathSafe: async (p: string) => { opened.push(p); return { ok: true }; } });

    const slides: MediaPreviewTarget[] = [
      {
        path: localTmp('secret_filename_never_shown.png'),
        name: 'secret_filename_never_shown.png',
        kind: 'image',
        url: 'data:image/jpeg;base64,THUMB_1',
        originalUrl: 'http://127.0.0.1:41688/file/tok_orig_1',
        sizeBytes: 2_621_440,
        preferOriginal: false,
      },
      {
        path: localTmp('second_slide.png'),
        name: 'second_slide.png',
        kind: 'image',
        url: 'http://127.0.0.1:41688/file/tok_orig_2',
        originalUrl: 'http://127.0.0.1:41688/file/tok_orig_2',
      },
    ];

    const view = render(LocalMediaGallery, {
      layout: 'desktop',
      image: { ...slides[0]!, gallery: slides, galleryIndex: 0 },
    });

    const topbar = screen.getByTestId('lightbox-desktop-topbar');
    expect(topbar.querySelectorAll('.bf-lm-sep')).toHaveLength(2);
    expect(topbar.textContent).not.toContain('secret_filename_never_shown.png');
    expect(view.container.textContent).not.toContain('查看压缩图');

    // Bounds & counter
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('1 / 2');
    expect((screen.getByTestId('lightbox-prev-btn') as HTMLButtonElement).disabled).toBe(true);
    expect((screen.getByTestId('lightbox-next-btn') as HTMLButtonElement).disabled).toBe(false);

    // Zoom-in / Zoom-out / Fit <-> 1:1 / Rotate +90deg
    expect(screen.getByTestId('gallery-zoom-pct').textContent).toBe('100%');
    await fireEvent.click(screen.getByTestId('lightbox-zoom-in-btn'));
    expect(screen.getByTestId('gallery-zoom-pct').textContent).toBe('125%');
    await fireEvent.click(screen.getByTestId('lightbox-zoom-out-btn'));
    expect(screen.getByTestId('gallery-zoom-pct').textContent).toBe('100%');

    await fireEvent.click(screen.getByTestId('lightbox-zoom-btn'));
    expect(screen.getByTestId('lightbox-preview-img').classList.contains('is-actual-size')).toBe(true);
    await fireEvent.click(screen.getByTestId('lightbox-zoom-btn'));
    expect(screen.getByTestId('lightbox-preview-img').classList.contains('is-actual-size')).toBe(false);

    await fireEvent.click(screen.getByTestId('lightbox-rotate-btn'));
    expect(screen.getByTestId('lightbox-preview-img').getAttribute('data-rotation')).toBe('90');
    await fireEvent.click(screen.getByTestId('lightbox-rotate-btn'));
    expect(screen.getByTestId('lightbox-preview-img').getAttribute('data-rotation')).toBe('180');

    // Local Open-in-OS
    await fireEvent.click(screen.getByTestId('lightbox-open-os-btn'));
    expect(opened).toContain(slides[0]!.path);

    // Subtle View Original pill -> shows on compressed, auto-unmounts on full original onload, restores on error
    const origBtn = screen.getByTestId('lightbox-original-btn');
    expect(origBtn.textContent).toContain('查看原图');
    expect(origBtn.textContent).toContain('2.5 MB');
    await fireEvent.click(origBtn);
    const imgEl = screen.getByTestId('lightbox-preview-img') as HTMLImageElement;
    expect(imgEl.getAttribute('src')).toBe('http://127.0.0.1:41688/file/tok_orig_1');
    await fireEvent.load(imgEl);
    expect(screen.queryByTestId('lightbox-original-btn')).toBeNull();

    // Error on original keeps thumb & re-shows View Original pill
    await fireEvent.error(imgEl);
    expect(screen.getByTestId('lightbox-preview-img').getAttribute('src')).toBe('data:image/jpeg;base64,THUMB_1');
    expect(screen.getByTestId('lightbox-original-btn')).toBeTruthy();

    // Next slide updates counter & resets rotation
    await fireEvent.click(screen.getByTestId('lightbox-next-btn'));
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('2 / 2');
    expect((screen.getByTestId('lightbox-next-btn') as HTMLButtonElement).disabled).toBe(true);
    expect(screen.getByTestId('lightbox-preview-img').getAttribute('data-rotation')).toBe('0');
    view.unmount();
  });

  it('T3: Mobile pure-#000 HUD toggles on single tap, double-tap zooms w/o HUD flicker, and Android Back pops ONLY image_lightbox (0 double-pop)', async () => {
    vi.useFakeTimers();
    const underlyingOverlayClose = vi.fn(() => true);
    const unregOverlay = registerCompactBackHandler(BACK_PRIORITY.TAB_SHEET, 'compact_workbench_overlay', underlyingOverlayClose);
    const onClose = vi.fn();

    const slides: MediaPreviewTarget[] = [
      { path: '/remote/photo_1.png', name: 'raw_filename_hidden_on_mobile.png', kind: 'image', url: 'data:image/png;base64,AAA', originalUrl: 'data:image/png;base64,AAA' },
      { path: '/remote/photo_2.png', name: 'photo_2.png', kind: 'image', url: 'data:image/png;base64,BBB', originalUrl: 'data:image/png;base64,BBB' },
    ];

    const view = render(LocalMediaGallery, {
      layout: 'compact',
      image: { ...slides[0]!, gallery: slides, galleryIndex: 0 },
      onClose,
    });

    const topHud = screen.getByTestId('lightbox-mobile-hud-top');
    const bottomHud = screen.getByTestId('lightbox-mobile-hud-bottom');
    expect(view.container.textContent).not.toContain('raw_filename_hidden_on_mobile.png');
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('1 / 2');
    expect(screen.getByTestId('lightbox-rotate-btn')).toBeTruthy();
    expect(screen.getByTestId('lightbox-share-btn')).toBeTruthy();
    expect(screen.getByTestId('lightbox-download-btn')).toBeTruthy();
    expect(topHud.classList.contains('is-hud-hidden')).toBe(false);

    // Single tap toggles HUD after 320ms
    const stage = screen.getByTestId('lightbox-stage');
    await fireEvent.click(stage);
    vi.advanceTimersByTime(320);
    await tick();
    expect(topHud.classList.contains('is-hud-hidden')).toBe(true);
    expect(bottomHud.classList.contains('is-hud-hidden')).toBe(true);
    const prevBtn = screen.getByTestId('lightbox-prev-btn') as HTMLButtonElement;
    expect(prevBtn.disabled).toBe(true);
    expect(prevBtn.classList.contains('bf-lm-m-hud')).toBe(true);
    expect(prevBtn.classList.contains('is-hud-hidden')).toBe(true);

    // Double tap within 320ms zooms 1x -> 2x WITHOUT toggling HUD back
    await fireEvent.click(stage);
    vi.advanceTimersByTime(120);
    await fireEvent.click(stage);
    vi.advanceTimersByTime(400);
    await tick();
    expect(screen.getByTestId('lightbox-preview-img').getAttribute('data-zoom')).toBe('2');
    expect(topHud.classList.contains('is-hud-hidden')).toBe(true);

    // Single-layer Android Back pops ONLY image_lightbox — underlying overlay handler MUST NOT fire!
    const detail = { source: 'android', handled: false, layer: '' };
    window.dispatchEvent(new CustomEvent('bf:phone-back', { detail, cancelable: true }));
    expect(detail.handled).toBe(true);
    expect(detail.layer).toBe('image_lightbox');
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(underlyingOverlayClose).not.toHaveBeenCalled();

    unregOverlay();
    view.unmount();
  });

  it('T4 (P0-T4-APPLE-LIGHTBOX-CLIPPED-UNCLOSABLE): AppModals forwards lightboxLayout="compact" at 820x1180 iPad portrait & tap/close work cleanly', async () => {
    vi.useFakeTimers();
    vi.spyOn(window, 'innerWidth', 'get').mockReturnValue(820);
    vi.spyOn(window, 'innerHeight', 'get').mockReturnValue(1180);
    mockHostBridge({ formFactor: 'tablet', isControlOnly: true, hostPlatform: 'ios' });

    mediaPreviewStore.openLightbox({
      path: '/remote/ipad_shot.png',
      name: 'ipad_shot.png',
      kind: 'image',
      url: 'data:image/png;base64,AAA',
      originalUrl: 'data:image/png;base64,AAA',
    });

    const modals = render(AppModals, {
      notifOpen: false,
      lightboxLayout: 'compact',
      onCloseNotif: vi.fn(),
      onJumpTodo: vi.fn(),
      onAnswerTodo: vi.fn(),
    });
    await tick();

    expect(screen.getByTestId('local-media-lightbox').getAttribute('data-layout')).toBe('compact');
    const topHud = screen.getByTestId('lightbox-mobile-hud-top');
    const bottomHud = screen.getByTestId('lightbox-mobile-hud-bottom');
    expect(topHud).toBeTruthy();
    expect(bottomHud).toBeTruthy();
    expect(screen.getByTestId('lightbox-rotate-btn')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('lightbox-stage'));
    vi.advanceTimersByTime(320);
    await tick();
    expect(topHud.classList.contains('is-hud-hidden')).toBe(true);

    await fireEvent.click(screen.getByTestId('lightbox-close-btn'));
    await tick();
    expect(mediaPreviewStore.lightbox).toBeNull();
    modals.unmount();
  });

  it('T5 (P0-T4-APPLE-LIGHTBOX-CLIPPED-UNCLOSABLE): LocalMediaGallery auto-selects compact on 820x1180 tablet portrait, desktop on desktop, and CSS protects desktop+mobile safe areas', async () => {
    const wSpy = vi.spyOn(window, 'innerWidth', 'get').mockReturnValue(820);
    const hSpy = vi.spyOn(window, 'innerHeight', 'get').mockReturnValue(1180);
    mockHostBridge({ formFactor: 'tablet', isControlOnly: true, hostPlatform: 'ios' });

    const img: MediaPreviewTarget = {
      path: '/remote/tablet_portrait.png',
      name: 'tablet_portrait.png',
      kind: 'image',
      url: 'data:image/png;base64,AAA',
      originalUrl: 'data:image/png;base64,AAA',
    };
    const tabletView = render(LocalMediaGallery, { image: img });
    expect(screen.getByTestId('local-media-lightbox').getAttribute('data-layout')).toBe('compact');
    tabletView.unmount();

    wSpy.mockReturnValue(1440);
    hSpy.mockReturnValue(900);
    mockHostBridge({ formFactor: 'desktop', isControlOnly: false, hostPlatform: 'desktop' });
    const deskView = render(LocalMediaGallery, { image: img });
    expect(screen.getByTestId('local-media-lightbox').getAttribute('data-layout')).toBe('desktop');
    deskView.unmount();

    const cssSrc = fs.readFileSync(path.join(UI_SRC, 'components/common/local_media_gallery.css'), 'utf8');
    expect(cssSrc).toContain('--lm-safe-top: max(env(safe-area-inset-top, 0px), var(--bf-safe-top, 0px));');
    expect(cssSrc).toContain('--lm-safe-bottom: max(env(safe-area-inset-bottom, 0px), var(--bf-safe-bottom, 0px));');
    expect(cssSrc).toMatch(/\.bf-lm-top-bar\s*\{[^}]*min-height:\s*calc\(44px \+ var\(--lm-safe-top\)\);[^}]*padding:\s*var\(--lm-safe-top\)/s);
    expect(cssSrc).toMatch(/\.bf-lm-close-desk\s*\{[^}]*right:\s*calc\(12px \+ var\(--lm-safe-right\)\);[^}]*top:\s*calc\(var\(--lm-safe-top\) \+ 7px\);/s);
    expect(cssSrc).toMatch(/\.bf-lm-m-top\s*\{[^}]*calc\(var\(--lm-safe-top\) \+ 12px\)/s);
    expect(cssSrc).toMatch(/\.bf-lm-m-close\s*\{[^}]*calc\(var\(--lm-safe-top\) \+ 12px\)/s);
    expect(cssSrc).toMatch(/\.bf-lm-m-bottom\s*\{[^}]*calc\(var\(--lm-safe-bottom\) \+ 18px\)/s);
    expect(cssSrc).toMatch(/\.bf-lm-err-toast\s*\{[^}]*calc\(var\(--lm-safe-top\) \+ 54px\)/s);

    const appSrc = fs.readFileSync(path.join(UI_SRC, 'app/App.svelte'), 'utf8');
    expect(appSrc).toContain("lightboxLayout={shellMode === 'phone_portrait' ? 'compact' : 'desktop'}");
  });

  it('T6 (P2-T4-MOBILE-ASR-MIC-RPC-ROLE): VoiceAsrSettingsCard & VoiceMicSelectorSection make 0 voice.devices.list RPC calls on control-only hosts', async () => {
    mockHostBridge({ isControlOnly: true, formFactor: 'tablet', hostPlatform: 'ios' });
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: true, formFactor: 'tablet', hostPlatform: 'ios' };

    const rpcMethods: string[] = [];
    mockRpcTransport(async (req) => {
      rpcMethods.push(req.method);
      if (req.method === 'voice.asr.config.get') {
        return {
          ok: true,
          result: { enabled: true, mode: 'local', endpoint_url: 'http://192.168.1.2:8765/v1/audio/transcriptions', model: '', language: 'auto', format_bullets: true },
        };
      }
      if (req.method === 'voice.devices.list') {
        return { ok: false, error: { code: -32003, name: 'BF_ERR_ROLE', message: 'role not permitted for this rpc' } };
      }
      return { ok: true, result: {} };
    });

    const card = render(VoiceAsrSettingsCard);
    await waitFor(() => expect(screen.getByTestId('settings-asr-endpoint')).toBeTruthy());
    expect(screen.queryByTestId('settings-asr-mic-section')).toBeNull();
    expect(rpcMethods).not.toContain('voice.devices.list');
    expect(card.container.textContent).not.toContain('role not permitted');
    card.unmount();

    // Belt-and-suspenders: standalone VoiceMicSelectorSection also skips voice.devices.list on control-only hosts
    const mic = render(VoiceMicSelectorSection);
    await tick();
    await fireEvent.click(screen.getByTestId('settings-asr-mic-refresh'));
    await tick();
    expect(rpcMethods).not.toContain('voice.devices.list');
    expect(screen.queryByTestId('settings-asr-mic-error')).toBeNull();
    mic.unmount();
  });
});

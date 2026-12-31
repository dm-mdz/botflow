// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { MediaPreviewTarget } from '../bindings/media_preview.svelte';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import MediaPreviewTab from '../components/workbench/workbench/MediaPreviewTab.svelte';
import { mediaPreviewTextCache } from '../components/workbench/workbench/media_preview_fetch';
import { mockHostBridge, resetTestHarness } from './test_harness';

function setViewportSize(width: number, height: number): void {
  Object.defineProperty(window, 'innerWidth', { configurable: true, value: width });
  Object.defineProperty(window, 'innerHeight', { configurable: true, value: height });
  Object.defineProperty(window, 'matchMedia', {
    configurable: true,
    value: vi.fn((query: string) => ({
      matches: query.includes('max-width: 640px') ? width <= 640 : false,
      media: query,
      addEventListener: vi.fn(),
      removeEventListener: vi.fn(),
      addListener: vi.fn(),
      removeListener: vi.fn(),
      dispatchEvent: vi.fn(),
    })),
  });
}

describe('BF-1173 (P1) + BF-1174 (P2): Mobile Landscape Lightbox Black Backdrop & 64-Char SHA Filename Truncation', () => {
  const sampleImage: MediaPreviewTarget = {
    path: '/tmp/sample.png',
    name: 'sample.png',
    kind: 'image',
    mimeType: 'image/png',
    url: 'https://lan.local:41688/file/tok_sample_img',
  };

  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mediaPreviewTextCache.clear();
    delete document.documentElement.dataset.hostPlatform;
    document.documentElement.dataset.theme = 'light';
  });

  afterEach(() => {
    cleanup();
    mediaPreviewTextCache.clear();
    delete document.documentElement.dataset.hostPlatform;
    delete document.documentElement.dataset.theme;
    mockHostBridge(null);
    vi.restoreAllMocks();
    vi.unstubAllGlobals();
  });

  it.each(['android', 'ios', 'harmonyos', 'android_tablet', 'ipad'] as const)(
    'BF-1173: keeps data-layout="compact" (pure-black mobile backdrop) on %s in Light-mode landscape 852x393 & across portrait->landscape rotation',
    async (platform) => {
      document.documentElement.dataset.hostPlatform = platform;
      document.documentElement.dataset.theme = 'light';
      mockHostBridge({
        apiBaseUrl: 'http://127.0.0.1:41688',
        hostPlatform: platform,
      });

      // Start portrait (393x852) -> rotate to landscape (852x393)
      setViewportSize(393, 852);
      const view = render(LocalMediaGallery, { props: { image: sampleImage } });
      await tick();

      const dialog = screen.getByTestId('local-media-lightbox');
      expect(dialog.getAttribute('data-layout')).toBe('compact');
      expect(screen.getByTestId('lightbox-mobile-hud-top')).toBeTruthy();
      expect(screen.queryByTestId('lightbox-desktop-topbar')).toBeNull();

      // Rotate to landscape 852x393 (exceeds 640px breakpoint)
      setViewportSize(852, 393);
      window.dispatchEvent(new Event('resize'));
      await tick();

      expect(dialog.getAttribute('data-layout')).toBe('compact');
      expect(screen.getByTestId('local-media-gallery').getAttribute('data-layout')).toBe('compact');
      expect(screen.getByTestId('lightbox-mobile-hud-top')).toBeTruthy();
      expect(screen.getByTestId('lightbox-mobile-hud-bottom')).toBeTruthy();
      expect(screen.queryByTestId('lightbox-desktop-topbar')).toBeNull();
      view.unmount();

      // Direct mount already in landscape 852x393 on mobile host
      setViewportSize(852, 393);
      const landscapeView = render(LocalMediaGallery, { props: { image: sampleImage } });
      await tick();
      expect(screen.getByTestId('local-media-lightbox').getAttribute('data-layout')).toBe('compact');
      expect(screen.queryByTestId('lightbox-desktop-topbar')).toBeNull();
      landscapeView.unmount();
    },
  );

  it('BF-1173: preserves desktop data-layout="desktop" on mac at 1280x800 and verifies pure-black --lm-mobile-bg CSS token', async () => {
    document.documentElement.dataset.hostPlatform = 'mac';
    document.documentElement.dataset.theme = 'light';
    mockHostBridge({
      apiBaseUrl: 'http://127.0.0.1:41688',
      hostPlatform: 'desktop',
      formFactor: 'desktop',
      isControlOnly: false,
    });
    setViewportSize(1280, 800);

    const view = render(LocalMediaGallery, { props: { image: sampleImage } });
    await tick();

    expect(screen.getByTestId('local-media-lightbox').getAttribute('data-layout')).toBe('desktop');
    expect(screen.getByTestId('lightbox-desktop-topbar')).toBeTruthy();
    expect(screen.queryByTestId('lightbox-mobile-hud-top')).toBeNull();
    view.unmount();

    const galleryCss = fs.readFileSync(
      path.resolve(__dirname, '../components/common/local_media_gallery.css'),
      'utf8',
    );
    expect(galleryCss).toMatch(/--lm-mobile-bg:\s*black;/);
    expect(galleryCss).toMatch(/\.bf-lm-dialog\[data-layout='compact'\]\s*\{[^}]*var\(--lm-mobile-bg\)/s);
    expect(galleryCss).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);
  });

  it('BF-1174: enforces flex min-width:0 + overflow:hidden + text-overflow:ellipsis on 64-char SHA filenames in both inline and fullscreen MediaPreviewTab headers', async () => {
    const css = fs.readFileSync(
      path.resolve(__dirname, '../components/workbench/workbench/media_preview_tab.css'),
      'utf8',
    );

    // Inline header guards
    expect(css).toMatch(/\.bf-mp-id\s*\{[^}]*min-width:\s*0;[^}]*flex:\s*1\s+1\s+auto;[^}]*overflow:\s*hidden;/s);
    expect(css).toMatch(
      /\.bf-mp-name\s*\{[^}]*flex:\s*1\s+1\s+auto;[^}]*min-width:\s*0;[^}]*overflow:\s*hidden;[^}]*text-overflow:\s*ellipsis;[^}]*white-space:\s*nowrap;/s,
    );
    expect(css).toMatch(/\.bf-mp-kind\s*\{[^}]*flex-shrink:\s*0;/s);

    // Fullscreen header guards
    expect(css).toMatch(/\.bf-mp-fs-head\s*\{[^}]*min-width:\s*0;[^}]*overflow:\s*hidden;/s);
    expect(css).toMatch(/\.bf-mp-fs-head\s+\.bf-mp-id\s*\{[^}]*flex:\s*1\s+1\s+auto;[^}]*min-width:\s*0;[^}]*overflow:\s*hidden;/s);
    expect(css).toMatch(
      /\.bf-mp-fs-head\s+\.bf-mp-name\s*\{[^}]*flex:\s*1\s+1\s+auto;[^}]*min-width:\s*0;[^}]*overflow:\s*hidden;[^}]*text-overflow:\s*ellipsis;[^}]*white-space:\s*nowrap;/s,
    );
    // BF-1174 R2: Unsupported/binary state card strong title wrap guard (0 hardcoded hex)
    expect(css).toMatch(
      /\.bf-mp-state\s*>\s*strong\s*\{[^}]*max-width:\s*100%;[^}]*overflow-wrap:\s*anywhere;[^}]*word-break:\s*break-word;/s,
    );
    expect(css).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);

    // Mount MediaPreviewTab with a 64-char SHA filename on mobile and verify inline + fullscreen header render cleanly
    const sha64Name = `${'a1b2c3d4'.repeat(8)}.md`;
    expect(sha64Name.length).toBe(67);
    const bytes = new TextEncoder().encode('# 64-char SHA 附件测试\n正文内容正常显示');
    vi.stubGlobal(
      'fetch',
      vi.fn(async () => ({
        ok: true,
        status: 200,
        headers: new Headers({ 'Content-Type': 'text/markdown; charset=utf-8' }),
        arrayBuffer: async () => bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength),
      })) as unknown as typeof fetch,
    );

    const view = render(MediaPreviewTab, {
      props: {
        file: {
          path: '',
          name: sha64Name,
          kind: 'markdown',
          mimeType: 'text/markdown',
          url: `http://127.0.0.1:41688/file/${sha64Name}`,
        },
        projId: 9,
        onClose: vi.fn(),
      },
    });

    await screen.findByTestId('media-preview-markdown');
    const inlineName = view.container.querySelector('.bf-mp-head .bf-mp-name');
    expect(inlineName?.textContent).toBe(sha64Name);
    expect(screen.getByTestId('media-preview-close-btn')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('media-preview-z2-btn'));
    await tick();
    const fsOverlay = screen.getByTestId('media-preview-text-fullscreen');
    const fsName = fsOverlay.querySelector('.bf-mp-fs-head .bf-mp-name');
    expect(fsName?.textContent).toBe(sha64Name);
    expect(screen.getByTestId('media-preview-fullscreen-close')).toBeTruthy();
    view.unmount();
  });
});

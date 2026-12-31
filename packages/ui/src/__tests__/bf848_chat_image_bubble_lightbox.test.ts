import { existsSync, readFileSync } from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { connStore } from '../bindings/conn.svelte';
import { filesStore } from '../bindings/files.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import {
  ComposerAttachmentsBar,
  partitionBubbleAttachments,
  type ImageLightboxRequest,
  type MsgAttachmentView,
} from '../components/chat';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import CompactLibraryTab from '../shells/compact/CompactLibraryTab.svelte';
import CompactMessageRow from '../shells/compact/CompactMessageRow.svelte';
import { HTTP_DIRECT_DOWNLOAD_MAX_BYTES, LocalMediaGallery } from '../components/common';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const readUi = (rel: string): string => readFileSync(path.resolve(process.cwd(), rel), 'utf8');
const TINY_PNG = 'data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=';

function makeImageAtt(id: string, overrides: Partial<MsgAttachmentView> = {}): MsgAttachmentView {
  return {
    id,
    name: `${id}.png`,
    kind: 'image',
    mime: 'image/png',
    size: 4096,
    thumbUrl: TINY_PNG,
    ...overrides,
  };
}

describe('BF-848 Slice 848-A: Pure Image Bubbles, Multi-Grid, CompactImageLightbox & M4 Save', () => {
  const origFetch = globalThis.fetch;

  beforeEach(() => {
    cleanup();
    resetTestHarness();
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
    mockRpcTransport(null);
    mockHostBridge(null);
    globalThis.fetch = origFetch;
    vi.restoreAllMocks();
  });

  it('renders pure borderless single & multi-image grids (0 filename/kind/size/path/tooltip/side-download) while keeping non-image cards & BF-844 intact', async () => {
    // Single image (including application/octet-stream with .jpeg extension)
    const singleItems: MsgAttachmentView[] = [
      makeImageAtt('img-oct', { name: 'photo.jpeg', kind: 'file', mime: 'application/octet-stream', path: '/work/demo/photo.jpeg', deliveryMode: 'path_ref' }),
    ];
    const singleView = render(ComposerAttachmentsBar, { items: singleItems, variant: 'bubble' });
    const gallery = singleView.getByTestId('msg-image-gallery');
    expect(gallery.getAttribute('data-layout')).toBe('single');
    const previewBtn = singleView.getByTestId('msg-att-preview-img-oct');
    expect(previewBtn.getAttribute('title')).toBeNull();
    expect(singleView.getByTestId('msg-img-thumb-img-oct')).toBeTruthy();
    expect(singleView.container.querySelector('.bf-msg-att-name')).toBeNull();
    expect(singleView.container.querySelector('.bf-msg-att-kind')).toBeNull();
    expect(singleView.container.querySelector('.bf-att-pathref')).toBeNull();
    expect(singleView.container.querySelector('.bf-msg-att-sub')).toBeNull();
    expect(singleView.container.querySelector('[data-testid="attachment-download-btn"]')).toBeNull();
    singleView.unmount();

    // Grid layout rules: 2 & 4 -> grid-2; 3 & 5 -> grid-3
    expect(partitionBubbleAttachments([makeImageAtt('a'), makeImageAtt('b')]).gridLayout).toBe('grid-2');
    expect(partitionBubbleAttachments([makeImageAtt('a'), makeImageAtt('b'), makeImageAtt('c')]).gridLayout).toBe('grid-3');
    expect(partitionBubbleAttachments([makeImageAtt('a'), makeImageAtt('b'), makeImageAtt('c'), makeImageAtt('d')]).gridLayout).toBe('grid-2');
    expect(partitionBubbleAttachments([makeImageAtt('a'), makeImageAtt('b'), makeImageAtt('c'), makeImageAtt('d'), makeImageAtt('e')]).gridLayout).toBe('grid-3');

    // Mixed [2 images + 2 non-image files]: 2 pure tiles + 2 file cards with download buttons
    const mixed: MsgAttachmentView[] = [
      makeImageAtt('m1', { previewUrl: 'http://127.0.0.1:41688/file/t1?thumb=1&max=640' }),
      makeImageAtt('m2', { previewUrl: 'http://127.0.0.1:41688/file/t2?thumb=1&max=640' }),
      { id: 'doc1', name: 'report.pdf', kind: 'file', mime: 'application/pdf', size: 2048, sha256: 'abc1' },
      { id: 'doc2', name: 'summary.html', kind: 'file', mime: 'text/html', size: 1024, sha256: 'abc2' },
    ];
    const mixedView = render(ComposerAttachmentsBar, { items: mixed, variant: 'bubble', projId: 1 });
    expect(mixedView.getByTestId('msg-image-gallery').getAttribute('data-layout')).toBe('grid-2');
    expect(mixedView.container.querySelectorAll('.bf-msg-img-tile')).toHaveLength(2);
    expect(mixedView.container.querySelectorAll('[data-testid="attachment-download-btn"]')).toHaveLength(2);

    // Clicking non-image PDF still routes to BF-844 Workbench preview
    await fireEvent.click(mixedView.getByTestId('msg-att-preview-doc1'));
    expect(routerStore.workbenchTab).toBe('preview');
    expect(mediaPreviewStore.workbenchFile?.name).toBe('report.pdf');
    mixedView.unmount();
  });

  it('handles failedMintKeys clickable fallback, attach_id-only minting, and >20MiB server thumb', async () => {
    const rpcParams: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
        const p = body.params ?? {};
        rpcParams.push(p);
        if (p.attach_id === 901) {
          return { ok: true, result: { token: 'tok_big', url: '/file/tok_big' } };
        }
        return { ok: false, error: { code: -1, name: 'DM_ERR', message: 'mint_unavailable' } };
      }
      return { ok: true, result: {} };
    });

    const items: MsgAttachmentView[] = [
      // attach_id-only + >20MiB -> should mint and display server ?thumb=1&max=640
      { id: '901', name: 'huge.png', kind: 'image', mime: 'image/png', size: 25 * 1024 * 1024 },
      // failing mint -> transitions from loading to clickable fallback tile (0 filename/path/raw error)
      { id: '902', name: 'broken.png', kind: 'image', mime: 'image/png', size: 1024, sha256: 'deadbeef' },
    ];
    const view = render(ComposerAttachmentsBar, { items, variant: 'bubble', projId: 1 });
    await waitFor(() => {
      const thumb = view.getByTestId('msg-img-thumb-901') as HTMLImageElement;
      expect(thumb.getAttribute('src')).toContain('/file/tok_big?thumb=1&max=640');
    });
    expect(rpcParams.some((p) => p.attach_id === 901)).toBe(true);

    await waitFor(() => {
      const fb = view.getByTestId('msg-img-fallback-902');
      expect(fb.textContent).not.toContain('broken.png');
      expect(fb.textContent).not.toContain('mint_unavailable');
    });

    // img onerror also transitions cleanly to fallback tile
    await fireEvent.error(view.getByTestId('msg-img-thumb-901'));
    await tick();
    expect(view.getByTestId('msg-img-fallback-901')).toBeTruthy();
    view.unmount();
  });

  it('upgrades 480px thumb-only attachment to full-res /file/<token> in CompactChatView -> unified LocalMediaGallery', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        return { ok: true, result: { token: 'tok_full_res', url: '/file/tok_full_res' } };
      }
      return { ok: true, result: { messages: [] } };
    });

    chatStore.conversations = [{ id: 55, projId: 1, title: 'Chat', isGroup: false, dissolved: false, memberBotIds: [10], lastMsgMs: Date.now() }];
    chatStore.setConvMessagesBatch([{
      convId: 55,
      list: [{
        id: 5501, convId: 55, convSeq: 1, senderRole: 'user', senderName: 'me', content: '',
        status: 'SENT', queueState: 'SENT', msgStatus: 'done', createdAtMs: Date.now(),
        attachments: [makeImageAtt('sent-1', { sha256: 'sha_sent_1', thumbUrl: TINY_PNG })],
      }],
    }]);

    const gal = render(LocalMediaGallery, { layout: 'compact' });
    render(CompactChatView, {
      convId: 55, projId: 1, botId: 10,
      onBack: vi.fn(), onOpenBotSpace: vi.fn(), onOpenPreviewUrl: vi.fn(),
    });

    await fireEvent.click(screen.getByTestId('msg-att-preview-sent-1'));
    await waitFor(() => {
      const img = screen.getByTestId('lightbox-preview-img') as HTMLImageElement;
      expect(img.getAttribute('src')).toContain('/file/tok_full_res');
      expect(img.getAttribute('src')).not.toContain('thumb=1');
    });
    gal.unmount();
  });

  it('unified LocalMediaGallery supports desktop zoom + compact double-tap zoom, multi-image Prev/Next, BF-831 back + ESC, and M4 zero-false-saved-state', async () => {
    const onClose = vi.fn();
    const downloadSpy = vi.fn(async () => ({ ok: true }));
    mockHostBridge({
      isControlOnly: true,
      hostPlatform: 'ios',
      downloadAndShareFile: downloadSpy,
    });
    (window as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      downloadAndShareFile: downloadSpy,
    };

    const slides = [
      { path: 'one.png', name: 'one.png', kind: 'image' as const, url: 'http://127.0.0.1:41688/file/img1', originalUrl: 'http://127.0.0.1:41688/file/img1', mimeType: 'image/png', sizeBytes: 2048 },
      { path: 'two.png', name: 'two.png', kind: 'image' as const, url: 'http://127.0.0.1:41688/file/img2', originalUrl: 'http://127.0.0.1:41688/file/img2', mimeType: 'image/png', sizeBytes: HTTP_DIRECT_DOWNLOAD_MAX_BYTES + 1 },
    ];
    const galleryTarget = { ...slides[0]!, gallery: slides, galleryIndex: 0 };

    // Desktop zoom steps 100% -> 125% -> 150% -> 200% -> 250% -> 300% and Fit/1:1 reset
    const deskView = render(LocalMediaGallery, { layout: 'desktop', image: galleryTarget, onClose });
    expect(deskView.getByTestId('lightbox-gallery-counter').textContent).toBe('1 / 2');
    expect(deskView.getByTestId('gallery-zoom-pct').textContent?.trim()).toBe('100%');
    await fireEvent.click(deskView.getByTestId('lightbox-zoom-in-btn'));
    expect(deskView.getByTestId('gallery-zoom-pct').textContent?.trim()).toBe('125%');
    await fireEvent.click(deskView.getByTestId('lightbox-zoom-in-btn'));
    expect(deskView.getByTestId('gallery-zoom-pct').textContent?.trim()).toBe('150%');
    await fireEvent.click(deskView.getByTestId('lightbox-zoom-in-btn'));
    expect(deskView.getByTestId('gallery-zoom-pct').textContent?.trim()).toBe('200%');
    await fireEvent.click(deskView.getByTestId('lightbox-zoom-in-btn'));
    expect(deskView.getByTestId('gallery-zoom-pct').textContent?.trim()).toBe('250%');
    await fireEvent.click(deskView.getByTestId('lightbox-zoom-in-btn'));
    expect(deskView.getByTestId('gallery-zoom-pct').textContent?.trim()).toBe('300%');
    await fireEvent.click(deskView.getByTestId('lightbox-zoom-btn'));
    expect(deskView.getByTestId('gallery-zoom-pct').textContent?.trim()).toBe('100%');
    deskView.unmount();

    // Compact layout: double-tap zoom 1x <-> 2x, Prev/Next, M4 zero-false-saved-state, BF-831 back & ESC
    const view = render(LocalMediaGallery, { layout: 'compact', image: galleryTarget, onClose });
    expect(view.getByTestId('lightbox-gallery-counter').textContent).toBe('1 / 2');

    // Double-tap toggles 1x <-> 2x
    const imgEl = view.getByTestId('lightbox-preview-img');
    await fireEvent.click(imgEl);
    await fireEvent.click(imgEl);
    expect(imgEl.getAttribute('data-zoom')).toBe('2');
    await fireEvent.click(imgEl);
    await fireEvent.click(imgEl);
    expect(imgEl.getAttribute('data-zoom')).toBe('1');

    // Save Original succeeds on <=50MiB slide 1
    await fireEvent.click(view.getByTestId('lightbox-download-btn'));
    await waitFor(() => expect(view.getByTestId('lightbox-download-btn').querySelector('[data-icon="check"]')).toBeTruthy());
    expect(view.queryByTestId('lightbox-download-error')).toBeNull();
    expect(downloadSpy).toHaveBeenCalledTimes(1);

    // Next slide (>50MiB+1B): MUST NOT show saved state (M4 zero false saved state!)
    await fireEvent.click(view.getByTestId('lightbox-next-btn'));
    expect(view.getByTestId('lightbox-gallery-counter').textContent).toBe('2 / 2');
    await fireEvent.click(view.getByTestId('lightbox-download-btn'));
    await waitFor(() => expect(view.getByTestId('lightbox-download-error')).toBeTruthy());
    expect(view.getByTestId('lightbox-download-btn').querySelector('[data-icon="check"]')).toBeNull();

    // Native !ok failure also never shows saved state
    downloadSpy.mockResolvedValueOnce({ ok: false, error: 'DM_ERR_IO: disk full' } as never);
    await fireEvent.click(view.getByTestId('lightbox-prev-btn'));
    await fireEvent.click(view.getByTestId('lightbox-download-btn'));
    await waitFor(() => {
      const errEl = view.getByTestId('lightbox-download-error');
      expect(errEl.textContent).not.toContain('DM_ERR_IO');
    });
    expect(view.getByTestId('lightbox-download-btn').querySelector('[data-icon="check"]')).toBeNull();

    // BF-831 bf:phone-back unwinds lightbox
    const backEv = new CustomEvent('bf:phone-back', { cancelable: true, detail: { source: 'android_back', handled: false, layer: '' } });
    window.dispatchEvent(backEv);
    expect(backEv.detail.handled).toBe(true);
    expect(backEv.detail.layer).toBe('image_lightbox');
    expect(onClose).toHaveBeenCalledTimes(1);

    // Escape key also dismisses
    await fireEvent.keyDown(window, { key: 'Escape' });
    expect(onClose).toHaveBeenCalledTimes(2);
    view.unmount();
  });

  it('wires CompactMessageRow SafeMarkdown <img> click & CompactLibraryTab full-res Save Original + enforces LOC/0-blur/0-setInterval redlines', async () => {
    const opened: ImageLightboxRequest[] = [];
    const rowView = render(CompactMessageRow, {
      msg: {
        key: 'msg:88',
        id: 88, convId: 55, convSeq: 2, senderRole: 'assistant', senderName: 'Bot',
        content: 'Preview:\n![chart](http://127.0.0.1:41688/file/md_tok_1?thumb=1&max=640)',
        status: 'SENT', queueState: 'SENT', msgStatus: 'done', createdAtMs: Date.now(),
      },
      idx: 0, convId: 55, projId: 1, resolvedBotId: 10, perspective: 'dialog',
      onOpenPreviewUrl: vi.fn(),
      onOpenImageLightbox: (req: ImageLightboxRequest) => opened.push(req),
      onQuote: vi.fn(), onRetry: vi.fn(),
    });
    const mdImg = rowView.container.querySelector('img');
    expect(mdImg).toBeTruthy();
    await fireEvent.click(mdImg!);
    expect(opened).toHaveLength(1);
    expect(opened[0]?.src).toContain('/file/md_tok_1');
    expect(opened[0]?.src).not.toContain('thumb=1');
    rowView.unmount();

    // CompactLibraryTab opens image in unified LocalMediaGallery with attach_id token mint
    const mintedIds: number[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { attach_id?: number } };
        if (body.params?.attach_id) mintedIds.push(body.params.attach_id);
        return { ok: true, result: { url: '/file/lib701' } };
      }
      return { ok: true, result: {} };
    });
    filesStore.items = [{
      id: 701, projId: 1, name: 'lib.png', mime: 'image/png', category: 'image',
      sizeBytes: 1234, sha256: 'abc', createdAtMs: Date.now(),
    } as never];
    vi.spyOn(filesStore, 'refresh').mockResolvedValue(undefined as never);
    const galView = render(LocalMediaGallery, { layout: 'compact' });
    const libView = render(CompactLibraryTab, { activeProjId: 1, onOpenPreviewUrl: vi.fn() });
    await fireEvent.click(libView.getByTestId('phone-lib-file-701'));
    await waitFor(() => {
      const img = screen.getByTestId('lightbox-preview-img');
      expect(img.getAttribute('src')).toContain('/file/lib701');
    });
    expect(mintedIds).toContain(701);
    libView.unmount();
    galView.unmount();

    // Physical LOC ceilings, 0 backdrop-filter: blur(, 0 setInterval, CompactImageLightbox deleted
    expect(existsSync(path.resolve(process.cwd(), 'src/shells/compact/CompactImageLightbox.svelte'))).toBe(false);
    const barSvelte = readUi('src/components/chat/ComposerAttachmentsBar.svelte');
    const barCss = readUi('src/components/chat/composer_attachments_bar.css');
    const lbSvelte = readUi('src/components/common/LocalMediaGallery.svelte');
    const lbCss = readUi('src/components/common/local_media_gallery.css');
    const chatViewSvelte = readUi('src/shells/compact/CompactChatView.svelte');
    const opsTs = readUi('src/shells/compact/compact_chat_lightbox_ops.ts');
    expect(barSvelte.split(/\r?\n/).length).toBeLessThanOrEqual(355);
    expect(chatViewSvelte.split(/\r?\n/).length).toBeLessThanOrEqual(375);
    expect(lbSvelte.split(/\r?\n/).length).toBeLessThanOrEqual(360);
    expect(opsTs.split(/\r?\n/).length).toBeLessThanOrEqual(55);
    expect(barCss).not.toMatch(/backdrop-filter\s*:\s*blur\(/i);
    expect(lbSvelte).not.toMatch(/backdrop-filter\s*:\s*blur\(/i);
    expect(lbCss).not.toMatch(/backdrop-filter\s*:\s*blur\(/i);
    expect(lbSvelte).not.toMatch(/\bsetInterval\s*\(/);
    expect(opsTs).not.toMatch(/\bsetInterval\s*\(/);
  });
});

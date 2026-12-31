// @vitest-environment jsdom
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import type { RpcTransportRequest } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { filesStore } from '../bindings/files.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { isImageAttachmentView, isImageFileOrMime } from '../components/chat';
import { LocalMediaGallery } from '../components/common';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import CompactLibraryTab from '../shells/compact/CompactLibraryTab.svelte';
import CompactMessageRow from '../shells/compact/CompactMessageRow.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const decoder = new TextDecoder();
function decodeRpcParams(req: RpcTransportRequest): Record<string, unknown> {
  try {
    const parsed = JSON.parse(decoder.decode(req.bodyBytes)) as { params?: Record<string, unknown> };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

const TINY_PNG_DATA_URL =
  'data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8/5+hHgAHggJ/PchI7wAAAABJRU5ErkJggg==';
const PREVIEW_HTTP_URL = 'http://127.0.0.1:8080/file/img_0021.jpeg';

function seedWorkspaceAndConv(): void {
  resetTestHarness();
  filesStore.items = [];
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-1',
      name: 'BotFlow_C',
      description: 'BF-810 test',
      workspacePath: '/tmp/bf',
      archived: false,
      managerBotId: 101,
      stages: [],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.bots = [
    {
      id: 101,
      botUid: 'bot-101',
      projId: 1,
      groupId: 10,
      name: '总监·mac',
      role: 'director',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      reasoningTier: 'high',
      permMode: 'default',
      isManager: true,
      orgRole: 'worker',
      hidden: false,
      pinned: false,
      sortOrder: 0,
      bindEpoch: 1,
      handoffSummary: '',
      extraDirs: [],
      dmConvId: 501,
      execDeviceId: 'dev_mac_1',
    },
  ];
  chatStore.conversations = [
    {
      id: 501,
      projId: 1,
      title: '总监·mac',
      kind: 'dm_human',
      isGroup: false,
      memberBotIds: [101],
      unreadCount: 0,
      lastSeq: 2,
      dissolved: false,
    },
  ];
}

describe('T4-R2-S3c BF-810 & BF-811: Compact attachments rendering & in-app image lightbox', () => {
  beforeEach(() => {
    cleanup();
    seedWorkspaceAndConv();
    draftsStore.clear(501);
    window.bfHost = undefined;
  });

  afterEach(() => {
    cleanup();
    draftsStore.clear(501);
    filesStore.items = [];
    window.bfHost = undefined;
  });

  it('BF-810: recognizes image extensions & kind even when mime is application/octet-stream', () => {
    expect(isImageFileOrMime({ name: 'IMG_0021.jpeg', mime: 'image/jpeg' })).toBe(true);
    expect(isImageFileOrMime({ name: 'IMG_0021.jpeg', mime: 'application/octet-stream' })).toBe(true);
    expect(isImageFileOrMime({ name: 'photo.HEIC', mime: '' })).toBe(true);
    expect(isImageFileOrMime({ name: 'blob_no_ext', mime: 'application/octet-stream', kind: 'image' })).toBe(true);
    expect(isImageFileOrMime({ name: 'report.pdf', mime: 'application/pdf' })).toBe(false);
    expect(
      isImageAttachmentView({
        id: 'a1',
        name: 'IMG_0021.jpeg',
        mime: 'application/octet-stream',
        size: 1024,
        kind: 'file',
      }),
    ).toBe(true);
  });

  it('BF-810: CompactMessageRow renders visible <img> thumbnails for BOTH user & assistant (image/jpeg & application/octet-stream) plus file chips', async () => {
    mockRpcTransport(async (req: RpcTransportRequest) => {
      if (req.method === 'tool.file.preview_token') {
        return { ok: true, result: { url: PREVIEW_HTTP_URL } };
      }
      return { ok: true, result: { ok: true } };
    });

    const openedLightbox: Array<{ src: string; name: string }> = [];
    const openedExternal: Array<{ url: string; title?: string }> = [];

    const userRow = render(CompactMessageRow, {
      msg: {
        key: 'm-8101',
        id: 8101,
        convId: 501,
        convSeq: 1,
        senderRole: 'user',
        senderName: '我',
        content: '看看这张真机截图',
        status: 'SENT',
        queueState: 'SENT',
        msgStatus: 'done',
        createdAtMs: 1_760_000_001_000,
        attachments: [
          {
            id: 'att-jpeg',
            name: 'IMG_0021.jpeg',
            mime: 'image/jpeg',
            kind: 'image',
            size: 420_000,
            path: '/tmp/IMG_0021.jpeg',
            previewUrl: TINY_PNG_DATA_URL,
          },
          {
            id: 'att-octet',
            name: 'IMG_0021_legacy.jpeg',
            mime: 'application/octet-stream',
            kind: 'file',
            size: 310_000,
            path: '/tmp/IMG_0021_legacy.jpeg',
            previewUrl: TINY_PNG_DATA_URL,
          },
          {
            id: 'att-doc',
            name: 'design.pdf',
            mime: 'application/pdf',
            kind: 'file',
            size: 18_432,
            path: '/tmp/design.pdf',
          },
        ],
      },
      idx: 0,
      convId: 501,
      projId: 1,
      resolvedBotId: 101,
      bot: workspaceStore.bots[0],
      perspective: 'dialog',
      onOpenPreviewUrl: (url: string, title?: string) => openedExternal.push({ url, title }),
      onOpenImageLightbox: (img: { src: string; name: string }) => openedLightbox.push(img),
      onQuote: vi.fn(),
      onRetry: vi.fn(),
    });

    await waitFor(() => {
      const imgs = userRow.container.querySelectorAll('img.bf-msg-att-thumb');
      expect(imgs.length).toBe(2);
    });
    const imgs = userRow.container.querySelectorAll('img.bf-msg-att-thumb');
    expect(imgs[0]?.getAttribute('alt')).toBe('IMG_0021.jpeg');
    expect(imgs[1]?.getAttribute('alt')).toBe('IMG_0021_legacy.jpeg');
    expect(userRow.container.textContent).toContain('design.pdf');

    // Tapping an image thumbnail invokes in-app lightbox callback
    const firstThumbBtn = userRow.getByTestId('msg-att-preview-att-jpeg') as HTMLButtonElement;
    expect(firstThumbBtn).toBeTruthy();
    await fireEvent.click(firstThumbBtn);
    expect(openedLightbox.length).toBe(1);
    expect(openedLightbox[0]?.name).toBe('IMG_0021.jpeg');
    userRow.unmount();

    // Assistant message also renders visible image attachments
    const botRow = render(CompactMessageRow, {
      msg: {
        key: 'm-8102',
        id: 8102,
        convId: 501,
        convSeq: 2,
        senderRole: 'assistant',
        senderName: '总监·mac',
        senderBotId: 101,
        content: '这是对比图',
        status: 'SENT',
        queueState: 'SENT',
        msgStatus: 'done',
        createdAtMs: 1_760_000_002_000,
        attachments: [
          {
            id: 'att-bot-img',
            name: 'diff_shot.png',
            mime: 'application/octet-stream',
            kind: 'file',
            size: 96_000,
            path: '/tmp/diff_shot.png',
            previewUrl: TINY_PNG_DATA_URL,
          },
        ],
      },
      idx: 1,
      convId: 501,
      projId: 1,
      resolvedBotId: 101,
      bot: workspaceStore.bots[0],
      perspective: 'dialog',
      onOpenPreviewUrl: (url: string, title?: string) => openedExternal.push({ url, title }),
      onOpenImageLightbox: (img: { src: string; name: string }) => openedLightbox.push(img),
      onQuote: vi.fn(),
      onRetry: vi.fn(),
    });

    await waitFor(() => {
      const botImgs = botRow.container.querySelectorAll('img.bf-msg-att-thumb');
      expect(botImgs.length).toBe(1);
      expect(botImgs[0]?.getAttribute('alt')).toBe('diff_shot.png');
    });
    expect(openedExternal.length).toBe(0);
    botRow.unmount();
  });

  it('BF-810: CompactChatView native media pick normalizes octet-stream image metadata into draftsStore & opens in-app lightbox on bubble tap', async () => {
    window.bfHost = {
      mediaPickAndUpload: vi.fn(async () => ({
        ok: true,
        path: '/uploads/IMG_0021.jpeg',
        fileName: 'IMG_0021.jpeg',
        mimeType: 'application/octet-stream',
        sizeBytes: 245_760,
        nativePickerUsed: true,
      })),
    };
    mockRpcTransport(async (req: RpcTransportRequest) => {
      if (req.method === 'chat.msg.history') return { ok: true, result: { items: [], has_more: false } };
      if (req.method === 'tool.file.preview_token') return { ok: true, result: { url: PREVIEW_HTTP_URL } };
      return { ok: true, result: { ok: true } };
    });

    chatStore.messagesByConv = {
      501: [
        {
          id: 8110,
          convId: 501,
          convSeq: 1,
          senderRole: 'user',
          senderName: '我',
          content: '',
          status: 'SENT',
          queueState: 'SENT',
          msgStatus: 'done',
          createdAtMs: 1_760_000_005_000,
          attachments: [
            {
              id: 'sent-img-1',
              name: 'IMG_0021.jpeg',
              mime: 'application/octet-stream',
              kind: 'file',
              size: 245_760,
              path: '/uploads/IMG_0021.jpeg',
              previewUrl: TINY_PNG_DATA_URL,
            },
          ],
        },
      ],
    };

    const view = render(CompactChatView, {
      convId: 501,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
      onOpenVoiceSheet: vi.fn(),
    });
    await tick();

    // 1) Native media pick normalizes mime from application/octet-stream -> image/jpeg
    await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
    await tick();
    await fireEvent.click(screen.getByTestId('phone-add-ctx-image'));
    await waitFor(() => {
      const atts = draftsStore.get(501).attachments;
      expect(atts.length).toBe(1);
      expect(atts[0]?.name).toBe('IMG_0021.jpeg');
      expect(atts[0]?.mime).toBe('image/jpeg');
    });

    // 2) Tapping bubble thumbnail opens unified LocalMediaGallery (compact mode) & closes cleanly
    const gal = render(LocalMediaGallery, { layout: 'compact' });
    await waitFor(() => expect(view.container.querySelector('img.bf-msg-att-thumb')).toBeTruthy());
    await fireEvent.click(screen.getByTestId('msg-att-preview-sent-img-1'));
    await tick();
    expect(screen.getByTestId('local-media-gallery')).toBeTruthy();
    expect(screen.getByTestId('lightbox-preview-img').getAttribute('src')).toBe(TINY_PNG_DATA_URL);
    await fireEvent.click(screen.getByTestId('lightbox-close-btn'));
    await tick();
    expect(screen.queryByTestId('local-media-gallery')).toBeNull();
    gal.unmount();
    view.unmount();
  });

  it('BF-811: CompactLibraryTab opens in-app CompactImageLightbox for images (0 freeze, close/backdrop/Escape unmount cleanly, tabs & rows stay 100% interactive)', async () => {
    let previewUrlCalls = 0;
    mockRpcTransport(async (req: RpcTransportRequest) => {
      if (req.method === 'tool.file.attach.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                id: 701,
                proj_id: 1,
                name: 'IMG_0021.jpeg',
                mime_type: 'image/jpeg',
                size_bytes: 512_000,
                created_ms: 1_760_000_010_000,
              },
              {
                id: 702,
                proj_id: 1,
                name: 'IMG_0022.png',
                mime_type: 'application/octet-stream',
                size_bytes: 128_000,
                created_ms: 1_760_000_020_000,
              },
              {
                id: 703,
                proj_id: 1,
                name: 'spec.md',
                mime_type: 'text/markdown',
                size_bytes: 4_096,
                created_ms: 1_760_000_030_000,
              },
            ],
          },
        };
      }
      if (req.method === 'tool.file.preview_token') {
        previewUrlCalls += 1;
        const parsed = decodeRpcParams(req);
        const fid = Number(parsed.attach_id ?? 0);
        if (fid === 703) return { ok: true, result: { url: 'http://127.0.0.1:8080/preview/spec.md' } };
        return { ok: true, result: { url: `http://127.0.0.1:8080/file/img_${fid}.png` } };
      }
      return { ok: true, result: { ok: true } };
    });

    const onOpenPreviewUrl = vi.fn();
    const gal = render(LocalMediaGallery, { layout: 'compact' });
    const lib = render(CompactLibraryTab, {
      activeProjId: 1,
      onOpenPreviewUrl,
    });

    await waitFor(() => expect(screen.getByTestId('phone-lib-file-701')).toBeTruthy());

    // 1) Tap image row -> opens unified in-app LocalMediaGallery (does NOT call native onOpenPreviewUrl)
    await fireEvent.click(screen.getByTestId('phone-lib-file-701'));
    await waitFor(() => {
      const img = screen.getByTestId('lightbox-preview-img');
      expect(img.getAttribute('src')).toBe('http://127.0.0.1:8080/file/img_701.png');
    });
    expect(onOpenPreviewUrl).not.toHaveBeenCalled();

    // 2) Close via Close button -> lightbox unmounts completely (0 stuck scrim)
    await fireEvent.click(screen.getByTestId('lightbox-close-btn'));
    await tick();
    expect(screen.queryByTestId('local-media-gallery')).toBeNull();

    // 3) Tap second image (with application/octet-stream MIME!) -> opens lightbox -> dismiss via bf:phone-back
    await fireEvent.click(screen.getByTestId('phone-lib-file-702'));
    await waitFor(() => expect(screen.getByTestId('lightbox-preview-img')).toBeTruthy());
    const backDetail = { source: 'android', handled: false, layer: '' };
    window.dispatchEvent(new CustomEvent('bf:phone-back', { detail: backDetail, cancelable: true }));
    await tick();
    expect(backDetail.handled).toBe(true);
    expect(backDetail.layer).toBe('image_lightbox');
    expect(screen.queryByTestId('local-media-gallery')).toBeNull();

    // 4) Re-open & dismiss via Escape
    await fireEvent.click(screen.getByTestId('phone-lib-file-701'));
    await waitFor(() => expect(screen.getByTestId('lightbox-preview-img')).toBeTruthy());
    window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }));
    await tick();
    expect(screen.queryByTestId('local-media-gallery')).toBeNull();

    // 5) Category filters & subsequent non-image preview remain 100% interactive
    await fireEvent.click(screen.getByTestId('phone-lib-cat-image'));
    await tick();
    expect(screen.getByTestId('phone-lib-cat-image').getAttribute('aria-selected')).toBe('true');
    await fireEvent.click(screen.getByTestId('phone-lib-cat-all'));
    await tick();
    expect(screen.getByTestId('phone-lib-cat-all').getAttribute('aria-selected')).toBe('true');

    mediaPreviewStore.clearWorkbenchFile();
    await fireEvent.click(screen.getByTestId('phone-lib-file-703'));
    await waitFor(() => {
      expect(mediaPreviewStore.workbenchFile).toMatchObject({
        name: 'spec.md',
        kind: 'markdown',
        url: 'http://127.0.0.1:8080/preview/spec.md',
        attachId: 703,
      });
    });
    expect(onOpenPreviewUrl).not.toHaveBeenCalled();
    expect(previewUrlCalls).toBeGreaterThanOrEqual(3);
    gal.unmount();
    lib.unmount();
  });
});

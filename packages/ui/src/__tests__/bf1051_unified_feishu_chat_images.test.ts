// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import type { MsgAttachmentView } from '../components/chat/composer_attachments';
import { openUnifiedMediaLightbox, toImageLightboxMediaTarget, type ImageLightboxRequest } from '../components/chat/composer_attachments_preview';
import CompactMessageRow from '../shells/compact/CompactMessageRow.svelte';
import { openCompactMediaLightbox } from '../shells/compact/compact_chat_lightbox_ops';
import { mockHostBridge, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');
const TINY_PNG = 'data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=';

function makeImgAtt(id: string, url: string): MsgAttachmentView {
  return { id, name: `${id}.png`, kind: 'image', mime: 'image/png', size: 2048, previewUrl: url, thumbUrl: `${url}?thumb=1&max=640` };
}

function makeMsg(overrides: Partial<ChatTimelineMsg>): ChatTimelineMsg {
  return {
    key: 'msg:1051',
    id: 1051,
    convId: 42,
    convSeq: 1,
    senderRole: 'assistant',
    senderName: 'Bot',
    content: '',
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'done',
    createdAtMs: Date.now(),
    ...overrides,
  };
}

describe('P1 BF-1051: Unified Feishu-Style Chat Images & Single Swipeable Gallery Lightbox', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mediaPreviewStore.closeLightbox();
    mockHostBridge({ apiBaseUrl: 'http://192.168.50.7:41688' });
    workspaceStore.projects = [{
      id: 1, projUid: 'p1', name: 'Demo', description: '', workspacePath: '/workspace/demo',
      archived: false, managerBotId: 10, stages: [], homeModulesOrder: [],
    }];
  });

  afterEach(() => {
    cleanup();
    mediaPreviewStore.closeLightbox();
    mockHostBridge(null);
    vi.restoreAllMocks();
  });

  it('Human->Bot and Bot->Human both render via the exact same unified Feishu image gallery component & open the same swipeable Lightbox with full gallery + galleryIndex', async () => {
    const atts = [
      makeImgAtt('u1', '/file/tok_a'),
      makeImgAtt('u2', '/file/tok_b'),
      makeImgAtt('u3', '/file/tok_c'),
    ];

    // Human -> Bot message (Desktop wide, no onOpenImageLightbox prop)
    const userView = render(MessageBubble, {
      msg: makeMsg({ id: 201, key: 'msg:201', senderRole: 'user', senderName: 'Me', content: '', attachments: atts }),
      projId: 1,
    });
    const userGallery = userView.getByTestId('msg-image-gallery');
    expect(userGallery.getAttribute('data-unified-feishu-gallery')).toBe('true');
    expect(userGallery.getAttribute('data-layout')).toBe('grid-3');
    expect(userView.container.querySelector('.bf-msg-attachments.bf-user-attachments')).toBeTruthy();

    await fireEvent.click(userView.getByTestId('msg-att-preview-u2'));
    expect(mediaPreviewStore.lightbox?.gallery).toHaveLength(3);
    expect(mediaPreviewStore.lightbox?.galleryIndex).toBe(1);
    expect(mediaPreviewStore.lightbox?.originalUrl).toBe('http://192.168.50.7:41688/file/tok_b');
    userView.unmount();
    mediaPreviewStore.closeLightbox();

    // Bot -> Human message (Compact mobile via CompactMessageRow -> openCompactMediaLightbox)
    const botView = render(CompactMessageRow, {
      msg: makeMsg({ id: 202, key: 'msg:202', senderRole: 'assistant', senderName: 'Bot', content: '', attachments: atts }),
      idx: 1, convId: 42, projId: 1, resolvedBotId: 10, perspective: 'dialog',
      onOpenPreviewUrl: vi.fn(),
      onOpenImageLightbox: (req: ImageLightboxRequest) => openCompactMediaLightbox(req),
      onQuote: vi.fn(), onRetry: vi.fn(),
    });
    const botGallery = botView.getByTestId('msg-image-gallery');
    expect(botGallery.getAttribute('data-unified-feishu-gallery')).toBe('true');
    expect(botGallery.getAttribute('data-layout')).toBe('grid-3');
    expect(botView.container.querySelector('.bf-msg-attachments')).toBeTruthy();

    await fireEvent.click(botView.getByTestId('msg-att-preview-u3'));
    expect(mediaPreviewStore.lightbox?.gallery).toHaveLength(3);
    expect(mediaPreviewStore.lightbox?.galleryIndex).toBe(2);
    expect(mediaPreviewStore.lightbox?.originalUrl).toBe('http://192.168.50.7:41688/file/tok_c');
    botView.unmount();
  });

  it('clicking any inline Markdown <img> collects ALL inline + attachment images in the message into the same swipeable gallery Lightbox on BOTH Desktop & Compact', async () => {
    const mdContent = [
      'Here are the screenshots:',
      '![first](http://192.168.50.7:41688/file/md_1?thumb=1&max=640)',
      '![second](http://192.168.50.7:41688/file/md_2?thumb=1&max=640)',
    ].join('\n\n');
    const att = makeImgAtt('att_3', '/file/att_3');

    // Desktop (no onOpenImageLightbox prop -> unified direct mediaPreviewStore.openLightbox)
    const view = render(MessageBubble, {
      msg: makeMsg({ id: 301, key: 'msg:301', content: mdContent, attachments: [att] }),
      projId: 1,
    });
    await tick();

    const mdImgs = view.container.querySelectorAll<HTMLImageElement>('.bf-markdown img');
    expect(mdImgs).toHaveLength(2);
    expect(mdImgs[0]?.classList.contains('bf-md-img')).toBe(true);
    expect(mdImgs[1]?.getAttribute('data-bf-unified-img')).toBe('true');

    // Click second inline Markdown image -> opens 3-slide gallery (md_1, md_2, att_3) at index 1
    await fireEvent.click(mdImgs[1]!);
    expect(mediaPreviewStore.lightbox?.gallery).toHaveLength(3);
    expect(mediaPreviewStore.lightbox?.galleryIndex).toBe(1);
    expect(mediaPreviewStore.lightbox?.originalUrl).toBe('http://192.168.50.7:41688/file/md_2');
    expect(mediaPreviewStore.lightbox?.gallery?.map((g) => g.originalUrl)).toEqual([
      'http://192.168.50.7:41688/file/md_1',
      'http://192.168.50.7:41688/file/md_2',
      'http://192.168.50.7:41688/file/att_3',
    ]);
    view.unmount();
  });

  it('uproots divergent desktop-vs-mobile lightbox branches in ComposerAttachmentsBar and aligns SafeMarkdown .bf-md-img CSS with Feishu .bf-msg-img-tile tokens', () => {
    const barSvelte = readUi('components/chat/ComposerAttachmentsBar.svelte');
    expect(barSvelte).toContain('openUnifiedMediaLightbox');
    expect(barSvelte).not.toContain('buildBubbleDesktopImageTarget');
    expect(barSvelte).not.toContain('buildBubbleDesktopVideoTarget');

    const safeMd = readUi('components/common/SafeMarkdown.svelte');
    expect(safeMd).toContain('.bf-md-block :global(img.bf-md-img)');
    expect(safeMd).toContain('border-radius: 12px;');
    expect(safeMd).toContain('object-fit: cover;');

    // Direct helper check: openUnifiedMediaLightbox & toImageLightboxMediaTarget resolve relative /file/ URLs
    const target = toImageLightboxMediaTarget({ src: '/file/tok_x?thumb=1&max=640', name: 'x.png' });
    expect(target.originalUrl).toBe('http://192.168.50.7:41688/file/tok_x');
    openUnifiedMediaLightbox({ src: TINY_PNG, name: 'tiny.png' });
    expect(mediaPreviewStore.lightbox?.url).toBe(TINY_PNG);
  });
});

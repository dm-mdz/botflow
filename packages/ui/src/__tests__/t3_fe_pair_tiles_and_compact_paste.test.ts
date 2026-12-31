// @vitest-environment jsdom
import { readFileSync } from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { flushSync, tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  decodeBase64ClipboardImageToFile,
  extractClipboardPasteFiles,
  hostBridge,
  type NativeClipboardImageResult,
} from '../app/host_platform_adapter';
import { chatStore } from '../bindings/chat.svelte';
import { normalizeChatMessage } from '../bindings/chat_normalizers';
import { normalizeSendMessageAck } from '../bindings/chat_send_actions';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerAttachmentsBar from '../components/chat/ComposerAttachmentsBar.svelte';
import type { ImageLightboxRequest } from '../components/chat/composer_attachments_preview';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import ControlOnlyPairModal from '../components/modals/ControlOnlyPairModal.svelte';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const TINY_PNG_BASE64 =
  'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO7Z0s0AAAAASUVORK5CYII=';

describe('T3-FE-P3 + T3-FE-P4-web (S1229-034101): Pair Modal Horizontal Swipe Tiles & CompactChatComposer Image Paste', () => {
  beforeEach(() => {
    cleanup();
    prefsStore.setLang('zh-CN');
    delete (window as unknown as { bfHost?: unknown }).bfHost;
  });

  afterEach(() => {
    cleanup();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('T3-FE-P3: ControlOnlyPairModal renders uniform single-row horizontal swipe tile cards with 3 fixed fields, selection highlight & aria-pressed', async () => {
    const css = readFileSync(
      path.resolve(process.cwd(), 'src/components/modals/control_only_pair_modal.css'),
      'utf8',
    );
    expect(css).toMatch(/\.bf-pair-peers\s*\{[^}]*flex-wrap:\s*nowrap/s);
    expect(css).toMatch(/\.bf-pair-peers\s*\{[^}]*overflow-x:\s*auto/s);
    expect(css).toMatch(/\.bf-pair-peers\s*\{[^}]*scroll-snap-type:\s*x mandatory/s);
    expect(css).toMatch(/\.bf-pair-peer-tile\s*\{[^}]*flex:\s*0 0 148px/s);
    expect(css).toMatch(/\.bf-pair-peer-tile\s*\{[^}]*scroll-snap-align:\s*start/s);
    expect(css).toMatch(/\.bf-pair-peer-name\s*\{[^}]*text-overflow:\s*ellipsis/s);
    expect(css).toMatch(/\.bf-pair-peer-ip\s*\{[^}]*font-family:\s*var\(--font-mono\)/s);

    const peers = [
      {
        host: '192.168.50.30',
        port: 41689,
        deviceName: 'POWERPC-Very-Long-Workstation-Name-2026',
        role: 'follower',
        accountHint: 'alice',
      },
      {
        host: '192.168.50.10',
        port: 41689,
        deviceName: 'mrzdeMac-Mini',
        role: 'primary',
        accountHint: 'boss',
      },
      {
        host: '192.168.50.45',
        port: 41689,
        deviceName: 'WORKPC-Win11',
        isPrimary: false,
        role: 'follower',
      },
    ];

    (window as unknown as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      nativeDiscoverLan: async () => ({ ok: true, peers }),
    };

    const view = render(ControlOnlyPairModal, { open: true, onPaired: vi.fn() });
    await waitFor(() => {
      expect(screen.getByTestId('control-only-pair-peers-rail')).toBeTruthy();
      expect(screen.getAllByTestId('control-only-pair-peer-tile')).toHaveLength(3);
    });

    const rail = screen.getByTestId('control-only-lan-peers');
    const tiles = Array.from(rail.querySelectorAll<HTMLButtonElement>('[data-testid="control-only-pair-peer-tile"]'));
    expect(tiles).toHaveLength(3);

    // Primary sorted first and auto-selected with 3 fixed child fields only
    expect(tiles[0]!.children).toHaveLength(3);
    expect(tiles[0]!.querySelector('.bf-pair-peer-name')?.textContent?.trim()).toBe('mrzdeMac-Mini');
    expect(tiles[0]!.querySelector('.bf-pair-peer-role')?.textContent?.trim()).toBe('主控');
    expect(tiles[0]!.querySelector('.bf-pair-peer-ip')?.textContent?.trim()).toBe('192.168.50.10');
    expect(tiles[0]!.classList.contains('is-selected')).toBe(true);
    expect(tiles[0]!.getAttribute('aria-pressed')).toBe('true');

    // Follower tile shows fixed 3 fields (name, 从节点, bare IP without port/account clutter)
    expect(tiles[1]!.children).toHaveLength(3);
    expect(tiles[1]!.querySelector('.bf-pair-peer-role')?.textContent?.trim()).toBe('从节点');
    expect(tiles[1]!.querySelector('.bf-pair-peer-ip')?.textContent?.trim()).not.toContain(':41689');
    expect(tiles[1]!.textContent).not.toContain('alice');
    expect(tiles[1]!.getAttribute('aria-pressed')).toBe('false');

    // Clicking a follower tile updates selection, aria-pressed, and host input
    await fireEvent.click(tiles[1]!);
    expect(tiles[1]!.classList.contains('is-selected')).toBe(true);
    expect(tiles[1]!.getAttribute('aria-pressed')).toBe('true');
    expect(tiles[0]!.getAttribute('aria-pressed')).toBe('false');
    expect((screen.getByTestId('control-only-host-input') as HTMLInputElement).value).toBe(
      `${tiles[1]!.getAttribute('data-peer-host')}:41689`,
    );

    // QR scan & quick-connect actions remain rendered cleanly
    expect(screen.getByTestId('control-only-login-btn')).toBeTruthy();
    expect(screen.getByTestId('control-only-pair-btn')).toBeTruthy();

    // English labels check
    prefsStore.setLang('en-US');
    await waitFor(() => {
      expect(tiles[0]!.querySelector('.bf-pair-peer-role')?.textContent?.trim()).toBe('Primary');
      expect(tiles[1]!.querySelector('.bf-pair-peer-role')?.textContent?.trim()).toBe('Follower');
    });

    view.unmount();
  });

  it('T3-FE-P4-web: CompactChatComposer pastes clipboard image strictly from files (never also items) even when WebKit clones different lastModified', () => {
    const added: Array<{ files: File[]; kind: string }> = [];
    const view = render(CompactChatComposer, {
      convId: 101,
      projId: 1,
      draftText: '',
      isStreaming: false,
      sending: false,
      sendError: null,
      modelChipLabel: 'gemini-4',
      permLabel: '标准审批',
      onDraftChange: vi.fn(),
      onSend: vi.fn(),
      onStop: vi.fn(),
      onAddFiles: (files: FileList | File[], kind: string) => added.push({ files: Array.from(files), kind }),
    });

    // Simulate WebKit populating BOTH clipboardData.files and clipboardData.items with distinct File instances/timestamps
    const imgFromFiles = new File([new Uint8Array([137, 80, 78, 71])], 'shot.png', { type: 'image/png', lastModified: 100 });
    const imgFromItems = new File([new Uint8Array([137, 80, 78, 71])], 'image.png', { type: 'image/png', lastModified: 105 });
    const itemsGetAsFileSpy = vi.fn(() => imgFromItems);
    const dtBoth = {
      files: [imgFromFiles],
      items: [{ kind: 'file', getAsFile: itemsGetAsFileSpy }],
      getData: () => '',
    } as unknown as DataTransfer;

    const extractedBoth = extractClipboardPasteFiles(dtBoth);
    expect(extractedBoth).toHaveLength(1);
    expect(extractedBoth[0]).toBe(imgFromFiles);
    expect(itemsGetAsFileSpy).not.toHaveBeenCalled();

    // When files is empty, falls back strictly to items
    const dtItemsOnly = {
      files: [],
      items: [{ kind: 'file', getAsFile: () => imgFromItems }],
      getData: () => '',
    } as unknown as DataTransfer;
    expect(extractClipboardPasteFiles(dtItemsOnly)).toEqual([imgFromItems]);

    const textarea = screen.getByTestId('phone-composer-input');
    const pasteEv = new Event('paste', { bubbles: true, cancelable: true });
    Object.defineProperty(pasteEv, 'clipboardData', { value: dtBoth });
    textarea.dispatchEvent(pasteEv);

    expect(pasteEv.defaultPrevented).toBe(true);
    expect(added).toHaveLength(1);
    expect(added[0]!.kind).toBe('image');
    expect(added[0]!.files).toHaveLength(1);
    expect(added[0]!.files[0]!.name).toBe('shot.png');
    expect(added[0]!.files[0]!.type).toBe('image/png');

    view.unmount();
  });

  it('T3-FE-P4-web (QA R1229-040703 P2): guards against double-attach when onpaste + bf:native-paste-image fire within same gesture, while allowing subsequent paste', async () => {
    vi.useFakeTimers();
    try {
      const added: Array<{ files: File[]; kind: string }> = [];
      const view = render(CompactChatComposer, {
        convId: 104,
        projId: 1,
        draftText: '',
        isStreaming: false,
        sending: false,
        sendError: null,
        modelChipLabel: 'gemini-4',
        permLabel: '标准审批',
        onDraftChange: vi.fn(),
        onSend: vi.fn(),
        onStop: vi.fn(),
        onAddFiles: (files: FileList | File[], kind: string) => added.push({ files: Array.from(files), kind }),
      });

      const textarea = screen.getByTestId('phone-composer-input');
      const imgFile = new File([new Uint8Array([137, 80, 78, 71])], 'gesture-1.png', { type: 'image/png' });

      // Direction A: onpaste fires first, then bf:native-paste-image fires 20ms later in the same gesture -> 1 attachment ONLY
      const pasteEv = new Event('paste', { bubbles: true, cancelable: true });
      Object.defineProperty(pasteEv, 'clipboardData', {
        value: { files: [imgFile], items: [], getData: () => '' },
      });
      textarea.dispatchEvent(pasteEv);
      vi.advanceTimersByTime(20);
      window.dispatchEvent(
        new CustomEvent('bf:native-paste-image', {
          detail: { name: 'gesture-1-native.png', mime: 'image/png', dataBase64: TINY_PNG_BASE64 },
        }),
      );
      expect(added).toHaveLength(1);
      expect(added[0]!.files[0]!.name).toBe('gesture-1.png');

      // Direction B: >300ms later (new gesture), bf:native-paste-image fires first, then onpaste fires 20ms later -> 1 new attachment ONLY
      vi.advanceTimersByTime(400);
      window.dispatchEvent(
        new CustomEvent('bf:native-paste-image', {
          detail: { name: 'gesture-2-native.png', mime: 'image/png', dataBase64: TINY_PNG_BASE64 },
        }),
      );
      vi.advanceTimersByTime(20);
      const pasteEv2 = new Event('paste', { bubbles: true, cancelable: true });
      Object.defineProperty(pasteEv2, 'clipboardData', {
        value: { files: [imgFile], items: [], getData: () => '' },
      });
      textarea.dispatchEvent(pasteEv2);
      expect(added).toHaveLength(2);
      expect(added[1]!.files[0]!.name).toBe('gesture-2-native.png');

      view.unmount();
    } finally {
      vi.useRealTimers();
    }
  });

  it('T3-FE-P4-web: falls back to hostBridge.nativeReadClipboardImage() on empty iOS WKWebView paste (and skips when plain text exists)', async () => {
    const readSpy = vi.fn<() => Promise<NativeClipboardImageResult | null>>(async () => ({
      ok: true,
      name: 'ios-screenshot.png',
      mime: 'image/png',
      dataBase64: TINY_PNG_BASE64,
      sizeBytes: 68,
    }));
    (window as unknown as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      nativeReadClipboardImage: readSpy,
    };

    expect(typeof hostBridge.nativeReadClipboardImage).toBe('function');

    const added: Array<{ files: File[]; kind: string }> = [];
    const view = render(CompactChatComposer, {
      convId: 102,
      projId: 1,
      draftText: '',
      isStreaming: false,
      sending: false,
      sendError: null,
      modelChipLabel: 'gemini-4',
      permLabel: '标准审批',
      onDraftChange: vi.fn(),
      onSend: vi.fn(),
      onStop: vi.fn(),
      onAddFiles: (files: FileList | File[], kind: string) => added.push({ files: Array.from(files), kind }),
    });

    const textarea = screen.getByTestId('phone-composer-input');

    // 1. Plain-text paste must NOT invoke nativeReadClipboardImage fallback
    const textPaste = new Event('paste', { bubbles: true, cancelable: true });
    Object.defineProperty(textPaste, 'clipboardData', {
      value: { files: [], items: [], getData: (t: string) => (t === 'text/plain' ? 'hello world' : '') },
    });
    textarea.dispatchEvent(textPaste);
    await Promise.resolve();
    expect(readSpy).not.toHaveBeenCalled();
    expect(added).toHaveLength(0);

    // 2. Empty clipboardData (classic iOS WKWebView screenshot paste) invokes nativeReadClipboardImage()
    const emptyPaste = new Event('paste', { bubbles: true, cancelable: true });
    Object.defineProperty(emptyPaste, 'clipboardData', {
      value: { files: [], items: [], getData: () => '' },
    });
    textarea.dispatchEvent(emptyPaste);

    await waitFor(() => {
      expect(readSpy).toHaveBeenCalledTimes(1);
      expect(added).toHaveLength(1);
    });
    expect(added[0]!.kind).toBe('image');
    expect(added[0]!.files[0]!.name).toBe('ios-screenshot.png');
    expect(added[0]!.files[0]!.type).toBe('image/png');
    expect(added[0]!.files[0]!.size).toBeGreaterThan(0);

    view.unmount();
  });

  it('T3-FE-P4-web: listens for window bf:native-paste-image CustomEvent and cleans up on unmount', () => {
    const added: Array<{ files: File[]; kind: string }> = [];
    const view = render(CompactChatComposer, {
      convId: 103,
      projId: 1,
      draftText: '',
      isStreaming: false,
      sending: false,
      sendError: null,
      modelChipLabel: 'gemini-4',
      permLabel: '标准审批',
      onDraftChange: vi.fn(),
      onSend: vi.fn(),
      onStop: vi.fn(),
      onAddFiles: (files: FileList | File[], kind: string) => added.push({ files: Array.from(files), kind }),
    });

    window.dispatchEvent(
      new CustomEvent('bf:native-paste-image', {
        detail: {
          name: 'native-paste.jpg',
          mime: 'image/jpeg',
          dataBase64: `data:image/jpeg;base64,${TINY_PNG_BASE64}`,
        },
      }),
    );

    expect(added).toHaveLength(1);
    expect(added[0]!.kind).toBe('image');
    expect(added[0]!.files[0]!.name).toBe('native-paste.jpg');
    expect(added[0]!.files[0]!.type).toBe('image/jpeg');
    expect(added[0]!.files[0]!.size).toBeGreaterThan(0);

    // Invalid base64 safely returns null without throwing
    expect(decodeBase64ClipboardImageToFile({ dataBase64: '!!!not-base64!!!' })).toBeNull();

    // Unmount cleans up window listener
    view.unmount();
    window.dispatchEvent(
      new CustomEvent('bf:native-paste-image', {
        detail: { name: 'after-unmount.png', mime: 'image/png', dataBase64: TINY_PNG_BASE64 },
      }),
    );
    expect(added).toHaveLength(1);
  });

  it('P2-VIVO-LIGHTBOX-BACK: Android Back (bf:phone-back) with global LocalMediaGallery open over CompactChatView pops ONLY lightbox and leaves CompactChatView open', async () => {
    resetTestHarness();
    mediaPreviewStore.closeLightbox();
    mockRpcTransport(async () => ({ ok: true, result: { items: [], messages: [], has_more: false } }));
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-lb-back',
        name: 'LB Back Proj',
        description: '',
        workspacePath: '/tmp/lb-back',
        managerBotId: 11,
        stages: [],
        homeModulesOrder: [],
        archived: false,
      },
    ];
    chatStore.conversations = [
      { id: 901, projId: 1, title: 'Chat', kind: 'dm_human', isGroup: false, dissolved: false, memberBotIds: [] },
    ];
    chatStore.messagesByConv = { 901: [] };
    routerStore.projId = 1;
    routerStore.convId = 901;
    routerStore.activePane = 'chat';

    // 1) Mount CompactShell FIRST (attaches compact_back_stack SHELL_ROOT listener before lightbox opens)
    const shellView = render(CompactShell, { initialTab: 'master', initialChatConvId: 901 });
    const galleryView = render(LocalMediaGallery);
    await tick();
    expect(screen.getByTestId('phone-chat-view')).toBeTruthy();

    // 2) Open global image lightbox AFTER CompactShell is mounted
    mediaPreviewStore.openLightbox({
      path: '/tmp/lb-back/photo.png',
      name: 'photo.png',
      kind: 'image',
      url: `data:image/png;base64,${TINY_PNG_BASE64}`,
    });
    flushSync();
    await tick();
    expect(screen.getByTestId('local-media-gallery')).toBeTruthy();

    // 3) First Android Back closes ONLY LocalMediaGallery; CompactChatView stays mounted & activePane === 'chat'
    const back1 = { source: 'android_back', handled: false, layer: '' };
    const ev1 = new CustomEvent('bf:phone-back', { cancelable: true, detail: back1 });
    window.dispatchEvent(ev1);
    flushSync();
    await tick();

    expect(ev1.defaultPrevented).toBe(true);
    expect(back1).toEqual({ source: 'android_back', handled: true, layer: 'image_lightbox' });
    expect(mediaPreviewStore.lightbox).toBeNull();
    expect(screen.queryByTestId('local-media-gallery')).toBeNull();
    expect(routerStore.activePane).toBe('chat');
    expect(screen.getByTestId('phone-chat-view')).toBeTruthy();

    // 4) Second Android Back now exits CompactChatView cleanly to Home
    const back2 = { source: 'android_back', handled: false, layer: '' };
    const ev2 = new CustomEvent('bf:phone-back', { cancelable: true, detail: back2 });
    window.dispatchEvent(ev2);
    flushSync();
    await tick();

    expect(ev2.defaultPrevented).toBe(true);
    expect(back2).toEqual({ source: 'android_back', handled: true, layer: 'fullscreen_chat' });
    expect(screen.queryByTestId('phone-chat-view')).toBeNull();

    galleryView.unmount();
    shellView.unmount();
    mockRpcTransport(null);
  });

  it('P0 SVELTE_EACH_KEY_DUPLICATE: ComposerAttachmentsBar (composer + bubble image/video/file) & LocalMediaGallery render duplicate content-addressed attachment_id cleanly with exact slide index', async () => {
    resetTestHarness();
    mediaPreviewStore.closeLightbox();
    const dupId = 'att_7e3ed44a3cc3d2bf';
    const dataImg = `data:image/png;base64,${TINY_PNG_BASE64}`;
    const dupComposerItems = [
      { id: dupId, name: 'paste-1.png', mime: 'image/png', size: 120, kind: 'image' as const, thumbUrl: dataImg, previewUrl: dataImg },
      { id: dupId, name: 'paste-2.png', mime: 'image/png', size: 120, kind: 'image' as const, thumbUrl: dataImg, previewUrl: dataImg },
    ];

    // 1) Composer variant with 2 identical att.id renders both thumbnails without Svelte 5 each_key_duplicate
    const compView = render(ComposerAttachmentsBar, {
      variant: 'composer',
      items: dupComposerItems,
      onRemove: vi.fn(),
    });
    expect(compView.container.querySelectorAll('img.bf-cp-att-thumb')).toHaveLength(2);
    compView.unmount();

    // 2) Immediate send ACK & history reload normalization with duplicate content-addressed attachment_id
    const rawDupWire = [
      { attachment_id: dupId, name: 'shot-a.png', mime_type: 'image/png', size_bytes: 2048, sha256: '7e3ed44a3cc3d2bf', thumb_url: dataImg, preview_url: dataImg },
      { attachment_id: dupId, name: 'shot-b.png', mime_type: 'image/png', size_bytes: 2048, sha256: '7e3ed44a3cc3d2bf', thumb_url: dataImg, preview_url: dataImg },
      { attachment_id: 'att_dup_vid', name: 'clip-1.mp4', mime_type: 'video/mp4', size_bytes: 4096, path: '/tmp/clip.mp4', thumb_url: dataImg },
      { attachment_id: 'att_dup_vid', name: 'clip-2.mp4', mime_type: 'video/mp4', size_bytes: 4096, path: '/tmp/clip.mp4', thumb_url: dataImg },
      { attachment_id: 'att_dup_pdf', name: 'doc-1.pdf', mime_type: 'application/pdf', size_bytes: 1024, path: '/tmp/doc.pdf' },
      { attachment_id: 'att_dup_pdf', name: 'doc-2.pdf', mime_type: 'application/pdf', size_bytes: 1024, path: '/tmp/doc.pdf' },
    ];
    const { sent } = normalizeSendMessageAck({
      convId: 902,
      clientMsgId: 'cmid-dup-1',
      trimmed: '',
      attachments: rawDupWire,
      existingList: [],
      res: { msg_id: 9002, conv_seq: 1, effective_queue_state: 'SENT' },
    });
    const reloaded = normalizeChatMessage({
      msg_id: 9002,
      conv_id: 902,
      conv_seq: 1,
      sender_type: 'human',
      body_text: '',
      attachments_json: JSON.stringify(rawDupWire),
    });

    for (const msg of [sent, reloaded]) {
      const opened: ImageLightboxRequest[] = [];
      const bubView = render(ComposerAttachmentsBar, {
        variant: 'bubble',
        items: msg.attachments ?? [],
        onOpenImageLightbox: (req: ImageLightboxRequest) => opened.push(req),
      });
      const imgThumbs = bubView.container.querySelectorAll('img.bf-msg-img-thumb');
      expect(imgThumbs).toHaveLength(2);
      expect(bubView.container.querySelectorAll('.bf-msg-vid-card')).toHaveLength(2);
      expect(bubView.container.querySelectorAll('[data-testid^="chat-file-card-"]')).toHaveLength(2);

      // Clicking 2nd duplicate image tile opens gallery at initialIndex=1 (not collapsed to 0!)
      const imgTiles = bubView.container.querySelectorAll('.bf-msg-img-tile');
      await fireEvent.click(imgTiles[0]!);
      await waitFor(() => expect(opened).toHaveLength(1));
      await fireEvent.click(imgTiles[1]!);
      await waitFor(() => expect(opened).toHaveLength(2));
      expect(opened[0]!.initialIndex).toBe(0);
      expect(opened[0]!.items).toHaveLength(2);
      expect(opened[1]!.initialIndex).toBe(1);
      expect(opened[1]!.items).toHaveLength(2);
      bubView.unmount();
    }

    // 3) Desktop LocalMediaGallery opens duplicate-ID image gallery cleanly & navigates 1/2 -> 2/2 without crash
    const deskBub = render(ComposerAttachmentsBar, {
      variant: 'bubble',
      items: sent.attachments!.filter((a) => a.kind === 'image'),
    });
    const gal = render(LocalMediaGallery);
    const deskTiles = deskBub.container.querySelectorAll('.bf-msg-img-tile');
    await fireEvent.click(deskTiles[1]!);
    flushSync();
    await tick();
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('2 / 2');
    await fireEvent.click(screen.getByTestId('lightbox-prev-btn'));
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('1 / 2');
    gal.unmount();
    deskBub.unmount();
  });
});

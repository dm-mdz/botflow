// @vitest-environment jsdom
import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { purgeAccountStores } from '../bindings/account_switch_purge';
import { clusterStore } from '../bindings/cluster.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerAttachmentsBar from '../components/chat/ComposerAttachmentsBar.svelte';
import {
  clearAttachmentPreviewUrlCache,
  getAttachmentPreviewUrl,
  MAX_ATTACHMENT_PREVIEW_CACHE_URLS,
  registerAttachmentPreviewUrl,
  revokeAttachmentPreviewUrl,
  type MsgAttachmentView,
} from '../components/chat/composer_attachments';
import {
  mintAttachmentPreviewUrlViaAction,
  resolveAttachmentThumbUrl,
  type AttachmentPreviewScope,
} from '../components/chat/composer_attachments_preview';
import SafeMarkdown from '../components/common/SafeMarkdown.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

describe('P0 BF-1134: Chat Image Attachments & Markdown Inline Preview Recovery', () => {
  let prevBfHost: unknown;

  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prevBfHost = (window as { bfHost?: unknown }).bfHost;
    (window as { bfHost?: Record<string, unknown> }).bfHost = {
      ...((prevBfHost as Record<string, unknown> | undefined) ?? {}),
      windowChromeStyle: 'mac',
    };
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41688', formFactor: 'desktop' });
    workspaceStore.projects = [{
      id: 1, projUid: 'p1', name: 'Demo', description: '', workspacePath: '/workspace/demo',
      archived: false, managerBotId: 10, stages: [], homeModulesOrder: [],
    }];
  });

  afterEach(() => {
    cleanup();
    clearAttachmentPreviewUrlCache();
    mediaPreviewStore.closeLightbox();
    if (prevBfHost === undefined) delete (window as { bfHost?: unknown }).bfHost;
    else (window as { bfHost?: unknown }).bfHost = prevBfHost;
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('auto-recovers expired /file/<tok>?thumb=1 by falling back to original then re-minting fresh 5696 token (never trapped in grey placeholder)', async () => {
    let mintCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        mintCalls += 1;
        return { ok: true, result: { token: `fresh_tok_${mintCalls}`, url: `/file/fresh_tok_${mintCalls}` } };
      }
      return { ok: true, result: {} };
    });

    const att: MsgAttachmentView = {
      id: 'att_expired_1',
      name: 'screenshot.png',
      path: '/data/attachments/abc_screenshot.png',
      sha256: 'deadbeef1234',
      mime: 'image/png',
      size: 4096,
      kind: 'image',
      thumbUrl: 'http://127.0.0.1:41688/file/expired_tok?thumb=1&max=640',
      previewUrl: 'http://127.0.0.1:41688/file/expired_tok',
    };

    const view = render(ComposerAttachmentsBar, {
      items: [att],
      variant: 'bubble',
      projId: 1,
      convId: 42,
    });

    const img1 = view.getByTestId('msg-img-thumb-att_expired_1') as HTMLImageElement;
    expect(img1.getAttribute('src')).toBe('http://127.0.0.1:41688/file/expired_tok?thumb=1&max=640');

    // 1st error on ?thumb=1 -> falls back to original URL without losing <img>
    await fireEvent.error(img1);
    await vi.waitFor(() => {
      const img2 = view.getByTestId('msg-img-thumb-att_expired_1') as HTMLImageElement;
      expect(img2.getAttribute('src')).toBe('http://127.0.0.1:41688/file/expired_tok');
    });

    // 2nd error on expired token -> auto-mints fresh 5696 token and renders live <img>!
    await fireEvent.error(view.getByTestId('msg-img-thumb-att_expired_1'));
    await vi.waitFor(() => {
      expect(mintCalls).toBe(1);
      const img3 = view.getByTestId('msg-img-thumb-att_expired_1') as HTMLImageElement;
      expect(img3.getAttribute('src')).toBe('http://127.0.0.1:41688/file/fresh_tok_1');
    });
    expect(view.queryByTestId('msg-img-fallback-att_expired_1')).toBeNull();
    view.unmount();
  });

  it('retries 5696 locally without device_id when bot execDeviceId proxy misses a Primary-stored screenshot', async () => {
    const seenDeviceIds: Array<string | undefined> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
        const devId = body.params?.device_id as string | undefined;
        seenDeviceIds.push(devId);
        if (devId === 'dev-powerpc') {
          return { ok: false, error: { code: -100001, name: 'DM_NOT_FOUND', message: 'not found on peer' } };
        }
        return { ok: true, result: { token: 'local_primary_tok', url: '/file/local_primary_tok' } };
      }
      return { ok: true, result: {} };
    });

    const att: MsgAttachmentView = {
      id: 'att_remote_bot_1',
      name: 'shot.png',
      path: '/data/attachments/sha_shot.png',
      sha256: 'cafebabe99',
      mime: 'image/png',
      size: 2048,
      kind: 'image',
    };
    const scope: AttachmentPreviewScope = {
      effectiveProjId: 1,
      convId: 42,
      deviceId: 'dev-powerpc',
      effectiveWorkdir: '/workspace/demo',
    };
    const minted = await mintAttachmentPreviewUrlViaAction(att, scope);
    expect(seenDeviceIds).toEqual(['dev-powerpc', undefined]);
    expect(minted?.url).toBe('http://127.0.0.1:41688/file/local_primary_tok');
  });

  it('falls back to safe local file:// on Desktop Electron when multi-node PRIMARY 5696 rejects an outside-workspace screenshot path', async () => {
    clusterStore.status = {
      ...clusterStore.status,
      role: 'PRIMARY',
      localDeviceId: 'dev-mac',
      primaryDeviceId: 'dev-mac',
      epoch: 1,
    };
    clusterStore.nodes = [
      { deviceId: 'dev-mac', name: 'MacMini', isLocal: true, isPrimary: true, online: true } as never,
      { deviceId: 'dev-win', name: 'POWERPC', isLocal: false, isPrimary: false, online: true } as never,
    ];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        return { ok: false, error: { code: -204001, name: 'BF_TOOL_E_PATH_ESCAPE', message: 'path outside authorized workspace roots' } };
      }
      return { ok: true, result: {} };
    });

    const desktopShot: MsgAttachmentView = {
      id: 'att_desk_shot',
      name: 'Screenshot 2026.png',
      path: '/Users/example/Desktop/Screenshot 2026.png',
      mime: 'image/png',
      size: 102400,
      kind: 'image',
    };
    const view = render(ComposerAttachmentsBar, {
      items: [desktopShot],
      variant: 'bubble',
      projId: 1,
      convId: 42,
    });

    await vi.waitFor(() => {
      const img = view.getByTestId('msg-img-thumb-att_desk_shot') as HTMLImageElement;
      expect(img.getAttribute('src')).toBe('file:///Users/example/Desktop/Screenshot%202026.png');
    });
    expect(view.queryByTestId('msg-img-fallback-att_desk_shot')).toBeNull();

    // Optional P2: clicking the Desktop out-of-workspace screenshot opens Lightbox with matching local file:// fallback
    await fireEvent.click(view.getByTestId('msg-att-preview-att_desk_shot'));
    expect(mediaPreviewStore.lightbox?.originalUrl).toBe('file:///Users/example/Desktop/Screenshot%202026.png');
    view.unmount();
  });

  it('P1-3: revokes & deletes ALL alias keys, enforces LRU eviction with blob revocation, and clears cache on account switch purge', () => {
    const revoked: string[] = [];
    const origRevoke = URL.revokeObjectURL;
    URL.revokeObjectURL = vi.fn((u: string) => { revoked.push(u); });
    try {
      // 1) All alias keys (draftId, serverId, sha:, path:) purged when revoked
      registerAttachmentPreviewUrl('draft_1', 'blob:draft-img-1', { sha256: 'sha_hand_1', path: '/data/attachments/sha_hand_1.png' });
      registerAttachmentPreviewUrl('att_server_99', 'blob:draft-img-1', { sha256: 'sha_hand_1', path: '/data/attachments/sha_hand_1.png' });
      expect(getAttachmentPreviewUrl('att_server_99', 'sha_hand_1')).toBe('blob:draft-img-1');
      expect(getAttachmentPreviewUrl('att_other', undefined, '/data/attachments/sha_hand_1.png')).toBe('blob:draft-img-1');
      revokeAttachmentPreviewUrl('draft_1');
      expect(revoked).toContain('blob:draft-img-1');
      expect(getAttachmentPreviewUrl('draft_1')).toBeUndefined();
      expect(getAttachmentPreviewUrl('att_server_99')).toBeUndefined();
      expect(getAttachmentPreviewUrl('any', 'sha_hand_1')).toBeUndefined();
      expect(getAttachmentPreviewUrl('any', undefined, '/data/attachments/sha_hand_1.png')).toBeUndefined();

      // 2) Bounded LRU eviction revokes oldest blob URL
      revoked.length = 0;
      for (let i = 0; i <= MAX_ATTACHMENT_PREVIEW_CACHE_URLS; i += 1) {
        registerAttachmentPreviewUrl(`id_${i}`, `blob:lru-${i}`, { sha256: `sha_${i}` });
      }
      expect(revoked).toContain('blob:lru-0');
      expect(getAttachmentPreviewUrl('id_0', 'sha_0')).toBeUndefined();
      expect(getAttachmentPreviewUrl(`id_${MAX_ATTACHMENT_PREVIEW_CACHE_URLS}`)).toBe(`blob:lru-${MAX_ATTACHMENT_PREVIEW_CACHE_URLS}`);

      // 3) Account-switch purge hook revokes all remaining blobs & clears aliases
      revoked.length = 0;
      purgeAccountStores({ nextAccountId: 'acct_b' });
      expect(revoked.length).toBe(MAX_ATTACHMENT_PREVIEW_CACHE_URLS);
      expect(getAttachmentPreviewUrl(`id_${MAX_ATTACHMENT_PREVIEW_CACHE_URLS}`, `sha_${MAX_ATTACHMENT_PREVIEW_CACHE_URLS}`)).toBeUndefined();
    } finally {
      URL.revokeObjectURL = origRevoke;
    }

    const att: MsgAttachmentView = {
      id: 'att_stale',
      name: 'a.png',
      path: '/workspace/demo/a.png',
      mime: 'image/png',
      size: 1024,
      kind: 'image',
      thumbUrl: 'http://127.0.0.1:41688/file/old_tok?thumb=1',
    };
    const scope: AttachmentPreviewScope = { effectiveProjId: 1, effectiveWorkdir: '/workspace/demo' };
    const freshMap = new Map<string, string>([['att_stale:/workspace/demo/a.png:', 'http://127.0.0.1:41688/file/new_tok']]);
    expect(resolveAttachmentThumbUrl(att, scope, freshMap)).toBe('http://127.0.0.1:41688/file/new_tok?thumb=1&max=640');
  });

  it('P1-4: shares single in-flight 5696 mint promise across duplicate data-bf-local-img elements in SafeMarkdown', async () => {
    let mintCalls = 0;
    let mintedPath = '';
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        mintCalls += 1;
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
        mintedPath = String(body.params?.file_path ?? '');
        await new Promise((r) => setTimeout(r, 15));
        return { ok: true, result: { token: 'md_shot_tok', url: '/file/md_shot_tok' } };
      }
      return { ok: true, result: {} };
    });

    const view = render(SafeMarkdown, {
      source: '![win-shot-1](C:\\Users\\example\\Desktop\\shot.png)\n\n![win-shot-2](C:\\Users\\example\\Desktop\\shot.png)',
      projId: 1,
      convId: 42,
    });
    await vi.waitFor(() => {
      const imgs = Array.from(view.container.querySelectorAll<HTMLImageElement>('img[data-bf-local-img]'));
      expect(imgs).toHaveLength(2);
      expect(imgs[0]?.getAttribute('src')).toBe('http://127.0.0.1:41688/file/md_shot_tok?thumb=1&max=640');
      expect(imgs[1]?.getAttribute('src')).toBe('http://127.0.0.1:41688/file/md_shot_tok?thumb=1&max=640');
      expect(mintedPath).toBe('C:/Users/example/Desktop/shot.png');
    });
    expect(mintCalls).toBe(1);
    view.unmount();
  });
});

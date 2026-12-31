// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerAttachmentsBar from '../components/chat/ComposerAttachmentsBar.svelte';
import type { MsgAttachmentView } from '../components/chat/composer_attachments';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const TINY_DATA_PNG =
  'data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=';

describe('P1 BF-1184 (#1519): Evict Failed Image Token Cache, Bounded Re-Mint Retry & Tap-to-Retry', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41688', formFactor: 'phone', isControlOnly: true });
    workspaceStore.projects = [{
      id: 1, projUid: 'p1', name: 'Demo', description: '', workspacePath: '/workspace/demo',
      archived: false, managerBotId: 10, stages: [], homeModulesOrder: [],
    }];
  });

  afterEach(() => {
    vi.useRealTimers();
    cleanup();
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('evicts failed cached coreResolvedUrls entry, re-mints up to 2x with 300ms/900ms backoff, and appends cache-buster if same URL returns', async () => {
    vi.useFakeTimers();
    let mintCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        mintCalls += 1;
        if (mintCalls === 1) return { ok: true, result: { token: 'tok_initial', url: '/file/tok_initial' } };
        if (mintCalls === 2) return { ok: true, result: { token: 'tok_initial', url: '/file/tok_initial' } }; // same URL -> must cache-bust
        return { ok: true, result: { token: 'tok_fresh_2', url: '/file/tok_fresh_2' } };
      }
      return { ok: true, result: {} };
    });

    const att: MsgAttachmentView = {
      id: 'att_cached_1',
      name: 'sent.png',
      path: '/data/attachments/sent.png',
      sha256: 'sha_bf1184_1',
      mime: 'image/png',
      size: 4096,
      kind: 'image',
    };

    const view = render(ComposerAttachmentsBar, { items: [att], variant: 'bubble', projId: 1, convId: 42 });

    // Initial auto-mint populates coreResolvedUrls with tok_initial
    await vi.waitFor(() => {
      const img = view.getByTestId('msg-img-thumb-att_cached_1') as HTMLImageElement;
      expect(img.getAttribute('src')).toBe('http://127.0.0.1:41688/file/tok_initial?thumb=1&max=640');
    });
    expect(mintCalls).toBe(1);

    // 1) ?thumb=1 error -> falls back to original tok_initial
    await fireEvent.error(view.getByTestId('msg-img-thumb-att_cached_1'));
    await tick();
    expect(view.getByTestId('msg-img-thumb-att_cached_1').getAttribute('src')).toBe('http://127.0.0.1:41688/file/tok_initial');

    // 2) Cached coreResolvedUrls tok_initial expires/fails -> evicts cache & schedules attempt #1 after 300ms
    await fireEvent.error(view.getByTestId('msg-img-thumb-att_cached_1'));
    await tick();
    // Duplicate concurrent error while timer pending must NOT double-mint
    expect(mintCalls).toBe(1);
    expect(view.getByTestId('msg-img-loading-att_cached_1')).toBeTruthy();

    await vi.advanceTimersByTimeAsync(299);
    expect(mintCalls).toBe(1);
    await vi.advanceTimersByTimeAsync(1);
    await vi.waitFor(() => {
      expect(mintCalls).toBe(2);
      const img = view.getByTestId('msg-img-thumb-att_cached_1') as HTMLImageElement;
      // Same URL string returned -> cache-buster _r=1 appended so <img> reloads cleanly
      expect(img.getAttribute('src')).toBe('http://127.0.0.1:41688/file/tok_initial?_r=1');
    });

    // 3) Attempt #1 URL also fails -> evicts & schedules attempt #2 after 900ms
    await fireEvent.error(view.getByTestId('msg-img-thumb-att_cached_1'));
    await tick();
    await vi.advanceTimersByTimeAsync(899);
    expect(mintCalls).toBe(2);
    await vi.advanceTimersByTimeAsync(1);
    await vi.waitFor(() => {
      expect(mintCalls).toBe(3);
      const img = view.getByTestId('msg-img-thumb-att_cached_1') as HTMLImageElement;
      expect(img.getAttribute('src')).toBe('http://127.0.0.1:41688/file/tok_fresh_2');
    });

    // onload clears retry budget so future expiries can recover again
    await fireEvent.load(view.getByTestId('msg-img-thumb-att_cached_1'));
    await tick();
    view.unmount();
  });

  it('preserves working local previewUrl (data:/blob:) when remote /file/<token> fails while re-minting or after exhaustion', async () => {
    vi.useFakeTimers();
    let mintCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        mintCalls += 1;
        return { ok: false, error: { code: -1, name: 'ERR_TEMP', message: 'core_restarting' } };
      }
      return { ok: true, result: {} };
    });

    const att: MsgAttachmentView = {
      id: 'att_local_keep',
      name: 'photo.png',
      path: '/data/attachments/photo.png',
      sha256: 'sha_local_keep',
      mime: 'image/png',
      size: 2048,
      kind: 'image',
      thumbUrl: 'http://127.0.0.1:41688/file/stale_tok?thumb=1&max=640',
      previewUrl: TINY_DATA_PNG,
    };

    const view = render(ComposerAttachmentsBar, { items: [att], variant: 'bubble', projId: 1, convId: 42 });
    const img0 = view.getByTestId('msg-img-thumb-att_local_keep') as HTMLImageElement;
    expect(img0.getAttribute('src')).toBe('http://127.0.0.1:41688/file/stale_tok?thumb=1&max=640');

    // 1st error -> falls back to original /file/stale_tok
    await fireEvent.error(img0);
    await tick();
    // 2nd error -> skips stale remote URL, immediately keeps local data: previewUrl alive during re-mint backoff!
    await fireEvent.error(view.getByTestId('msg-img-thumb-att_local_keep'));
    await tick();

    const keptImg = view.getByTestId('msg-img-thumb-att_local_keep') as HTMLImageElement;
    expect(keptImg.getAttribute('src')).toBe(TINY_DATA_PNG);
    expect(view.queryByTestId('msg-img-fallback-att_local_keep')).toBeNull();

    // Even after both automatic retries fail (300ms + 900ms), local previewUrl stays alive (never drops to broken icon)
    await vi.advanceTimersByTimeAsync(300);
    await vi.advanceTimersByTimeAsync(900);
    await vi.waitFor(() => {
      expect(mintCalls).toBe(2);
    });
    expect(view.getByTestId('msg-img-thumb-att_local_keep').getAttribute('src')).toBe(TINY_DATA_PNG);
    expect(view.queryByTestId('msg-img-fallback-att_local_keep')).toBeNull();
    view.unmount();
  });

  it('shows clickable tap-to-retry button (chat-att-retry-btn) after 2 exhausted retries and recovers immediately on tap', async () => {
    vi.useFakeTimers();
    let mintCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        mintCalls += 1;
        if (mintCalls <= 3) {
          // 1st auto-mint + 2 automatic re-mint attempts fail or return broken tokens
          if (mintCalls === 1) return { ok: true, result: { token: 'tok_bad_1', url: '/file/tok_bad_1' } };
          return { ok: false, error: { code: -1, name: 'ERR_NET', message: 'offline' } };
        }
        return { ok: true, result: { token: 'tok_recovered', url: '/file/tok_recovered' } };
      }
      return { ok: true, result: {} };
    });

    const att: MsgAttachmentView = {
      id: 'att_exhaust_1',
      name: 'retry.png',
      path: '/data/attachments/retry.png',
      sha256: 'sha_retry_1',
      mime: 'image/png',
      size: 4096,
      kind: 'image',
    };

    const view = render(ComposerAttachmentsBar, { items: [att], variant: 'bubble', projId: 1, convId: 42 });
    await vi.waitFor(() => {
      expect(view.getByTestId('msg-img-thumb-att_exhaust_1').getAttribute('src')).toContain('/file/tok_bad_1');
    });

    // Fail thumb -> original -> trigger automatic retries (300ms + 900ms)
    await fireEvent.error(view.getByTestId('msg-img-thumb-att_exhaust_1'));
    await tick();
    await fireEvent.error(view.getByTestId('msg-img-thumb-att_exhaust_1'));
    await tick();

    await vi.advanceTimersByTimeAsync(300);
    await vi.advanceTimersByTimeAsync(900);

    await vi.waitFor(() => {
      expect(mintCalls).toBe(3);
      const retryBtn = view.getByTestId('chat-att-retry-btn');
      expect(retryBtn.textContent).toContain('重试');
    });

    // Tap retry -> resets attempts & immediately re-mints fresh token without waiting backoff!
    await fireEvent.click(view.getByTestId('chat-att-retry-btn'));
    await vi.waitFor(() => {
      expect(mintCalls).toBe(4);
      const img = view.getByTestId('msg-img-thumb-att_exhaust_1') as HTMLImageElement;
      expect(img.getAttribute('src')).toBe('http://127.0.0.1:41688/file/tok_recovered');
    });
    expect(view.queryByTestId('chat-att-retry-btn')).toBeNull();
    view.unmount();
  });

  it('negative/boundary: cleans up pending backoff timers on unmount (0 stray RPC calls) and CSS has 0 hardcoded hex/rgba/blur', async () => {
    vi.useFakeTimers();
    let mintCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        mintCalls += 1;
        return { ok: true, result: { token: `tok_${mintCalls}`, url: `/file/tok_${mintCalls}` } };
      }
      return { ok: true, result: {} };
    });

    const att: MsgAttachmentView = {
      id: 'att_unmount_1',
      name: 'unmount.png',
      path: '/data/attachments/unmount.png',
      sha256: 'sha_unmount_1',
      mime: 'image/png',
      size: 4096,
      kind: 'image',
      thumbUrl: 'http://127.0.0.1:41688/file/old_unmount',
    };

    const view = render(ComposerAttachmentsBar, { items: [att], variant: 'bubble', projId: 1, convId: 42 });
    // Trigger error -> schedules 300ms backoff timer
    await fireEvent.error(view.getByTestId('msg-img-thumb-att_unmount_1'));
    await tick();
    expect(mintCalls).toBe(0);

    // Unmount before 300ms fires -> timer MUST be cleared, 0 stray RPC calls!
    view.unmount();
    await vi.advanceTimersByTimeAsync(2000);
    expect(mintCalls).toBe(0);

    // Static CSS redline check: 0 hardcoded hex/rgba, 0 backdrop-filter: blur
    const css = fs.readFileSync(
      path.resolve(__dirname, '../components/chat/composer_attachments_bar.css'),
      'utf8',
    );
    expect(css).toMatch(/\.bf-msg-img-retry-btn\s*\{/);
    expect(css).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);
    expect(css).not.toMatch(/rgba?\s*\(/i);
    expect(css).not.toMatch(/backdrop-filter\s*:/i);
  });
});

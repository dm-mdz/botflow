import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { workspaceStore } from '../bindings/workspace.svelte';
import {
  clearPlushAvatarCache,
  flushPlushLookHintsNow,
  getPlushDataUrlSync,
  MAX_LOOK_HINTS,
  PLUSH_CACHE_MAX_BYTES,
  PLUSH_CACHE_MAX_ENTRIES,
  readPlushLookHint,
  readPlushLookHintAsLook,
  syncPlushLookHintsIncremental,
  writePlushDataUrl,
  writePlushLookHint,
} from '../components/common/plush_avatar_cache';
import {
  bakePlushPixelsInWorker,
  canUsePlushBakeWorker,
  disposePlushBakeWorker,
  scheduleChunkedMainThreadBake,
} from '../components/common/plush_bake_worker';
import {
  clearPlushStaticSpriteCache,
  drawCanvasMipmap,
  getCachedPlushStaticDataUrl,
  getPlushStaticDataUrl,
  STATIC_SPRITE_CACHE_LIMIT,
} from '../components/common/plush_motion';
import {
  CANONICAL_DEFAULT_PLUSH_LOOK,
  plushLookKey,
  serializePlushLook,
  type PlushLook,
} from '../components/common/plush_presets';
import { resetTestHarness } from './test_harness';

describe('P1 BF-1061 (320 Avatar Cache + Full lookKey + Debounced Incremental Sync) & BF-1060#2 (Async Plush Bake)', () => {
  beforeEach(() => {
    vi.useFakeTimers();
    resetTestHarness();
    clearPlushAvatarCache({ clearHints: true });
    clearPlushStaticSpriteCache();
    disposePlushBakeWorker();
  });

  afterEach(() => {
    clearPlushAvatarCache({ clearHints: true });
    clearPlushStaticSpriteCache();
    disposePlushBakeWorker();
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('raises persistent cache & sprite caps (>=256) and keeps CANONICAL_DEFAULT_PLUSH_LOOK blue-cloud untouched', () => {
    expect(PLUSH_CACHE_MAX_ENTRIES).toBe(320);
    expect(PLUSH_CACHE_MAX_BYTES).toBe(12 * 1024 * 1024);
    expect(MAX_LOOK_HINTS).toBe(512);
    expect(STATIC_SPRITE_CACHE_LIMIT).toBe(256);

    // HARD REDLINE: blue-cloud canonical fallback remains bit-exact
    expect(CANONICAL_DEFAULT_PLUSH_LOOK).toEqual({
      shape: 'cloud',
      color: '#4D8DFF',
      eyes: 'sparkle',
      eyewear: null,
      accessories: [],
      accessoryColors: {},
    });
  });

  it('persists full eyewear, accessories & accessoryColors in PlushLookHint so cold-start lookKey matches 100% (0% miss)', () => {
    const richLook: PlushLook = {
      shape: 'squircle',
      color: '#FF8A3D',
      eyes: 'smile',
      eyewear: 'round',
      accessories: ['cap', 'scarf', 'vest'],
      accessoryColors: { cap: '#2B3A67', scarf: '#D5A779', vest: '#272639' },
    };
    const expectedKey = plushLookKey(richLook);
    writePlushLookHint(42, richLook);
    flushPlushLookHintsNow();

    // Simulate cold start (clear in-memory cache while preserving persisted localStorage hints)
    clearPlushAvatarCache({ clearHints: false });
    const restoredHint = readPlushLookHint(42);
    const restoredLook = readPlushLookHintAsLook(42);
    expect(restoredHint?.lookKey).toBe(expectedKey);
    expect(restoredLook).toEqual(richLook);
    expect(plushLookKey(restoredLook!)).toBe(expectedKey);
  });

  it('debounces writePlushLookHintsRaw (250ms) and flushes immediately on pagehide/visibilitychange', () => {
    const setItemSpy = vi.spyOn(Storage.prototype, 'setItem');
    for (let i = 1; i <= 120; i += 1) {
      writePlushLookHint(i, {
        shape: 'cloud',
        color: '#4D8DFF',
        eyes: 'sparkle',
        eyewear: i % 2 === 0 ? 'square' : null,
        accessories: ['cap'],
        accessoryColors: { cap: '#2B3A67' },
      });
    }
    // 0 synchronous localStorage writes during 120 rapid updates
    const beforeCalls = setItemSpy.mock.calls.filter(([k]) => String(k).includes('plush')).length;
    expect(beforeCalls).toBe(0);

    // 250ms debounce coalesces all 120 hints into exactly 1 localStorage write
    vi.advanceTimersByTime(260);
    const afterDebounce = setItemSpy.mock.calls.filter(([k]) => String(k).includes('plush')).length;
    expect(afterDebounce).toBe(1);

    // pagehide flushes pending writes immediately before 250ms
    writePlushLookHint(121, {
      shape: 'round',
      color: '#12B5A5',
      eyes: 'smile',
      eyewear: 'round',
      accessories: ['scarf'],
      accessoryColors: { scarf: '#EFE3CB' },
    });
    window.dispatchEvent(new Event('pagehide'));
    const afterPagehide = setItemSpy.mock.calls.filter(([k]) => String(k).includes('plush')).length;
    expect(afterPagehide).toBe(2);
  });

  it('syncPlushLookHintsIncremental skips unchanged bots (0 writes/0 re-bakes), invalidates changed bots, and prunes deleted IDs on full snapshot', async () => {
    const lookA: PlushLook = { shape: 'cloud', color: '#4D8DFF', eyes: 'sparkle', eyewear: 'round', accessories: ['cap'], accessoryColors: { cap: '#2B3A67' } };
    const lookB: PlushLook = { shape: 'drop', color: '#12B5A5', eyes: 'smile', eyewear: null, accessories: ['scarf'], accessoryColors: { scarf: '#EFE3CB' } };
    const lookAUpdated: PlushLook = { ...lookA, color: '#E7B416', eyewear: 'square' };

    const prebakedKeys: string[] = [];
    const prebake = (look: PlushLook) => { prebakedKeys.push(plushLookKey(look)); };

    // Initial full snapshot: 2 bots updated + queued for idle pre-bake
    const r1 = syncPlushLookHintsIncremental(
      [
        { id: 1, avatarJson: serializePlushLook(lookA) },
        { id: 2, avatarJson: serializePlushLook(lookB) },
      ],
      { isFullSnapshot: true, prebake },
    );
    expect(r1).toEqual({ unchanged: 0, updated: 2, removed: 0 });
    flushPlushLookHintsNow();
    vi.advanceTimersByTime(30);
    expect(prebakedKeys).toEqual([plushLookKey(lookA), plushLookKey(lookB)]);

    // Populate memory cache for lookA
    await writePlushDataUrl(plushLookKey(lookA), 36, 'data:image/png;base64,OLD_A');
    expect(getPlushDataUrlSync(plushLookKey(lookA), 36)).toBe('data:image/png;base64,OLD_A');

    // Re-sync identical bots -> 0 writes, 0 re-bakes!
    prebakedKeys.length = 0;
    const setItemSpy = vi.spyOn(Storage.prototype, 'setItem');
    const r2 = syncPlushLookHintsIncremental(
      [
        { id: 1, avatarJson: serializePlushLook(lookA) },
        { id: 2, avatarJson: serializePlushLook(lookB) },
      ],
      { isFullSnapshot: true, prebake },
    );
    expect(r2).toEqual({ unchanged: 2, updated: 0, removed: 0 });
    vi.advanceTimersByTime(300);
    expect(setItemSpy.mock.calls.filter(([k]) => String(k).includes('plush'))).toHaveLength(0);
    expect(prebakedKeys).toHaveLength(0);

    // Update bot 1 + delete bot 2 in full snapshot -> evicts stale lookA cache, prunes bot 2, queues lookAUpdated
    const r3 = syncPlushLookHintsIncremental(
      [{ id: 1, avatarJson: serializePlushLook(lookAUpdated) }],
      { isFullSnapshot: true, prebake },
    );
    expect(r3).toEqual({ unchanged: 0, updated: 1, removed: 1 });
    expect(getPlushDataUrlSync(plushLookKey(lookA), 36)).toBeNull();
    expect(readPlushLookHint(2)).toBeNull();
    vi.advanceTimersByTime(30);
    expect(prebakedKeys).toEqual([plushLookKey(lookAUpdated)]);

    // workspaceStore.applySnapshot automatically invokes incremental sync hook
    workspaceStore.applySnapshot({
      projects: [{ id: 1, proj_uid: 'p1', name: 'P1', workspace_path: '/p1' }],
      bots: [{ id: 9, bot_uid: 'b9', proj_id: 1, name: 'Bot9', role: 'dev', vendor: 'agy', model: 'gemini', avatar_json: serializePlushLook(lookB) }],
    });
    expect(readPlushLookHint(9)?.lookKey).toBe(plushLookKey(lookB));
    expect(readPlushLookHint(1)).toBeNull();
  });

  it('BF-1060#2: removes willReadFrequently on mipmap/export canvases, chunks main-thread fallback (<=2/frame), and supports OffscreenCanvas Worker capability path', async () => {
    const ctxOpts: Array<unknown> = [];
    vi.spyOn(HTMLCanvasElement.prototype, 'getContext').mockImplementation(function (this: HTMLCanvasElement, _kind: string, opts?: unknown) {
      ctxOpts.push(opts);
      return {
        imageSmoothingEnabled: true,
        imageSmoothingQuality: 'high',
        drawImage: vi.fn(),
      } as unknown as CanvasRenderingContext2D;
    });
    vi.spyOn(HTMLCanvasElement.prototype, 'toDataURL').mockReturnValue('data:image/png;base64,GPU_OK');

    const src = document.createElement('canvas');
    src.width = 448;
    src.height = 448;
    const outCtx = src.getContext('2d')!;
    ctxOpts.length = 0;

    drawCanvasMipmap(src, outCtx, 64, 64);
    const url = getPlushStaticDataUrl('gpu-look', src, 40, 2);
    expect(url).toBe('data:image/png;base64,GPU_OK');
    expect(getCachedPlushStaticDataUrl('gpu-look', 40, 2)).toBe('data:image/png;base64,GPU_OK');
    expect(ctxOpts.every((o) => !(o && typeof o === 'object' && (o as { willReadFrequently?: boolean }).willReadFrequently === true))).toBe(true);

    // Chunked main-thread fallback executes at most 2 bakes per frame slice
    const ran: number[] = [];
    const promises = [1, 2, 3, 4, 5].map((n) => scheduleChunkedMainThreadBake(() => { ran.push(n); return n; }));
    expect(ran).toEqual([]);
    vi.advanceTimersByTime(16);
    expect(ran.length).toBeLessThanOrEqual(2);
    vi.advanceTimersByTime(64);
    expect(await Promise.all(promises)).toEqual([1, 2, 3, 4, 5]);

    // Worker capability detection works purely via runtime globals (0 platform branches)
    expect(canUsePlushBakeWorker()).toBe(false);
    const origWorker = globalThis.Worker;
    const origOffscreen = (globalThis as { OffscreenCanvas?: unknown }).OffscreenCanvas;
    const origCreateUrl = URL.createObjectURL;
    const origRevokeUrl = URL.revokeObjectURL;
    class FakeWorker {
      onmessage: ((ev: MessageEvent) => void) | null = null;
      onerror: ((ev: Event) => void) | null = null;
      postMessage(msg: { id: number }): void {
        queueMicrotask(() => this.onmessage?.({ data: { id: msg.id, url: 'data:image/png;base64,WORKER_PNG' } } as MessageEvent));
      }
      terminate(): void { /* noop */ }
    }
    (globalThis as { Worker: unknown }).Worker = FakeWorker;
    (globalThis as { OffscreenCanvas?: unknown }).OffscreenCanvas = class FakeOffscreen {};
    URL.createObjectURL = vi.fn(() => 'blob:plush-worker');
    URL.revokeObjectURL = vi.fn();
    try {
      expect(canUsePlushBakeWorker()).toBe(true);
      const baked = await bakePlushPixelsInWorker({
        bodyRgba: new Uint8ClampedArray(16),
        size: 2,
        drawPx: 2,
        eyes: [[1, 1, 1, 1]],
        eyeStyle: 'sparkle',
      });
      expect(baked).toBe('data:image/png;base64,WORKER_PNG');
    } finally {
      disposePlushBakeWorker();
      (globalThis as { Worker: unknown }).Worker = origWorker;
      (globalThis as { OffscreenCanvas?: unknown }).OffscreenCanvas = origOffscreen;
      URL.createObjectURL = origCreateUrl;
      URL.revokeObjectURL = origRevokeUrl;
    }
  });
});

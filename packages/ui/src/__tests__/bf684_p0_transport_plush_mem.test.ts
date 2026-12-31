import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ALLOWED_DIAG_KEYS, clientDiagRing } from '../lib/client_diag_ring';
import { MEM_HIGH_THRESHOLD_BYTES, startMemWatchdog } from '../lib/mem_watchdog';
import { FRAME_FLAGS } from '@botflow/core/protocol';
import { buildRpcHttpRequest, executeHttpRpcTransport } from '../rpc/http_transport';
import { minuteClock } from '../bindings/minute_clock.svelte';
import {
  PLUSH_RIG_CACHE_LIMIT,
  PLUSH_STRIP_CACHE_LIMIT,
} from '../components/common/plush_compositor';
import {
  clearPlushStaticSpriteCache,
  getCachedPlushStaticDataUrl,
  getPlushStaticDataUrl,
  STATIC_SPRITE_CACHE_LIMIT,
} from '../components/common/plush_motion';
import { resetTestHarness } from './test_harness';

describe('BF-684 P0 http_transport Zero-Uint8Array, Plush Caps & 5m MEM_HIGH Watchdog (FE-BF684-B)', () => {
  beforeEach(() => {
    resetTestHarness();
    clientDiagRing.clear();
    clearPlushStaticSpriteCache();
  });

  afterEach(() => {
    vi.restoreAllMocks();
    vi.unstubAllGlobals();
    clearPlushStaticSpriteCache();
  });

  it('sends non-sensitive HTTP RPCs as direct JSON string with zero Uint8Array allocations while preserving lazy bodyBytes', async () => {
    const encodeSpy = vi.spyOn(TextEncoder.prototype, 'encode');
    let observedBody: unknown = null;
    vi.stubGlobal(
      'fetch',
      vi.fn(async (_url: RequestInfo | URL, init?: RequestInit) => {
        observedBody = init?.body;
        return {
          status: 200,
          json: async () => ({ ok: true, result: { pong: 1 } }),
        } as unknown as Response;
      }),
    );

    const req = buildRpcHttpRequest(1, 'chat.snapshot', 5900, { proj_id: 3 }, 0, undefined, false);
    expect(typeof req.bodyJson).toBe('string');
    const resp = await executeHttpRpcTransport(req);
    expect(resp.ok).toBe(true);
    expect(typeof observedBody).toBe('string');
    expect(encodeSpy).toHaveBeenCalledTimes(0);

    // Lazy bodyBytes getter still works for test harnesses & native bridge callers
    const lazyBytes = req.bodyBytes;
    expect(ArrayBuffer.isView(lazyBytes) && lazyBytes.BYTES_PER_ELEMENT === 1).toBe(true);
    expect(encodeSpy).toHaveBeenCalledTimes(1);
    expect(new TextDecoder().decode(lazyBytes)).toBe(req.bodyJson);
  });

  it('keeps sensitive HTTP RPCs strictly binary Uint8Array without bodyJson and wipes transmitted copy', async () => {
    let observedBody: Uint8Array | null = null;
    let decodedDuringFetch = '';
    vi.stubGlobal(
      'fetch',
      vi.fn(async (_url: RequestInfo | URL, init?: RequestInit) => {
        observedBody = init?.body as Uint8Array;
        decodedDuringFetch = new TextDecoder().decode(observedBody);
        return {
          status: 200,
          json: async () => ({ ok: true, result: {} }),
        } as unknown as Response;
      }),
    );

    const req = buildRpcHttpRequest(
      2,
      'sec.vault.submit',
      6201,
      { secret: 'super-secret-value' },
      FRAME_FLAGS.DM_FRAME_F_SENSITIVE,
      undefined,
      true,
    );
    expect(req.bodyJson).toBeUndefined();
    expect(ArrayBuffer.isView(req.bodyBytes) && req.bodyBytes.byteLength > 0).toBe(true);

    const resp = await executeHttpRpcTransport(req);
    expect(resp.ok).toBe(true);
    const sentBody = observedBody as Uint8Array | null;
    expect(sentBody !== null && ArrayBuffer.isView(sentBody) && sentBody.byteLength > 0).toBe(true);
    expect(decodedDuringFetch).toContain('super-secret-value');
    // Transmitted copy MUST be zeroed in finally
    expect(Array.from(sentBody!).every((b) => b === 0)).toBe(true);
  });

  it('holds 45 distinct bot avatars in static plush sprite cache with 0 evictions under 256/32/4 caps', () => {
    expect(PLUSH_RIG_CACHE_LIMIT).toBe(4);
    expect(PLUSH_STRIP_CACHE_LIMIT).toBe(32);
    expect(STATIC_SPRITE_CACHE_LIMIT).toBe(256);

    let toDataUrlCount = 0;
    vi.spyOn(HTMLCanvasElement.prototype, 'getContext').mockImplementation(
      () =>
        ({
          imageSmoothingEnabled: true,
          imageSmoothingQuality: 'high',
          drawImage: vi.fn(),
        }) as unknown as CanvasRenderingContext2D,
    );
    vi.spyOn(HTMLCanvasElement.prototype, 'toDataURL').mockImplementation(() => {
      toDataUrlCount += 1;
      return `data:image/png;base64,AV_${toDataUrlCount}`;
    });

    const src = document.createElement('canvas');
    src.width = 448;
    src.height = 448;

    const firstUrls: string[] = [];
    for (let i = 0; i < 45; i += 1) {
      const url = getPlushStaticDataUrl(`bot-look-${i}`, src, 28);
      expect(url).toBeTruthy();
      firstUrls.push(url!);
    }
    expect(toDataUrlCount).toBe(45);

    // Re-querying all 45 avatars hits cache 45/45 with 0 evictions and 0 extra toDataURL calls
    for (let i = 0; i < 45; i += 1) {
      expect(getCachedPlushStaticDataUrl(`bot-look-${i}`, 28)).toBe(firstUrls[i]);
      expect(getPlushStaticDataUrl(`bot-look-${i}`, src, 28)).toBe(firstUrls[i]);
    }
    expect(toDataUrlCount).toBe(45);
  });

  it('emits CLI_IPC/4/MEM_HIGH via minuteClock.tickNow(explicitMs) with 5m throttle, hidden guard, 38-key allowlist & listener isolation', () => {
    expect(ALLOWED_DIAG_KEYS.size).toBe(38);

    let hidden = true;
    let fakeHeapBytes = MEM_HIGH_THRESHOLD_BYTES + 64 * 1024 * 1024;
    const stopThrowing = minuteClock.onTick(() => {
      throw new Error('broken sibling listener');
    });
    const stopWatchdog = startMemWatchdog({
      getUsedJsHeapBytes: () => fakeHeapBytes,
      isHidden: () => hidden,
    });

    const baseTs = 1_700_000_000_000;
    // Hidden -> 0 records
    minuteClock.tickNow(baseTs);
    expect(clientDiagRing.snapshot().filter((e) => e.ev === 'MEM_HIGH')).toHaveLength(0);

    // Visible & above 1.5 GiB -> records 1 MEM_HIGH with strictly allowed fields
    hidden = false;
    minuteClock.tickNow(baseTs + 60_000);
    let entries = clientDiagRing.snapshot().filter((e) => e.ev === 'MEM_HIGH');
    expect(entries).toHaveLength(1);
    expect(entries[0]?.mod).toBe('CLI_IPC');
    expect(entries[0]?.lvl).toBe(4);
    expect(entries[0]?.fields).toEqual({
      bytes: fakeHeapBytes,
      count: 1,
      src: 'js_heap',
      state: 'high',
    });

    // Within 5 minutes -> throttled (still 1)
    minuteClock.tickNow(baseTs + 240_000);
    expect(clientDiagRing.snapshot().filter((e) => e.ev === 'MEM_HIGH')).toHaveLength(1);

    // After 5+ minutes & still high -> records 2nd entry
    minuteClock.tickNow(baseTs + 400_000);
    entries = clientDiagRing.snapshot().filter((e) => e.ev === 'MEM_HIGH');
    expect(entries).toHaveLength(2);
    expect(entries[1]?.fields.count).toBe(2);

    // Below threshold -> no record
    fakeHeapBytes = 512 * 1024 * 1024;
    minuteClock.tickNow(baseTs + 800_000);
    expect(clientDiagRing.snapshot().filter((e) => e.ev === 'MEM_HIGH')).toHaveLength(2);

    stopThrowing();
    stopWatchdog();
  });
});

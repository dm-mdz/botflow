import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  clampVideoAspectRatioCss,
  classifyVideoOrientation,
  clearFailedVideoPosterCache,
  clearVideoPosterCache,
  formatVideoDuration,
  getCachedVideoPoster,
  MAX_CONCURRENT_VIDEO_PROBES,
  MAX_VIDEO_POSTER_CACHE,
  observeVideoPosterElement,
  probeVideoPoster,
  releaseVideoElement,
  seedVideoPosterCache,
  VIDEO_PROBE_TIMEOUT_MS,
} from '../components/chat/video_poster_cache';

interface FakeVideoElement {
  muted: boolean;
  playsInline: boolean;
  preload: string;
  crossOrigin: string | null;
  videoWidth: number;
  videoHeight: number;
  duration: number;
  currentTime: number;
  src: string;
  onloadedmetadata: (() => void) | null;
  onseeked: (() => void) | null;
  onloadeddata: (() => void) | null;
  onerror: (() => void) | null;
  pause: ReturnType<typeof vi.fn>;
  removeAttribute: ReturnType<typeof vi.fn>;
  load: ReturnType<typeof vi.fn>;
}

function makeFakeVideo(w = 1920, h = 1080, duration = 15): FakeVideoElement {
  const el: FakeVideoElement = {
    muted: false,
    playsInline: false,
    preload: '',
    crossOrigin: null,
    videoWidth: w,
    videoHeight: h,
    duration,
    currentTime: 0,
    src: '',
    onloadedmetadata: null,
    onseeked: null,
    onloadeddata: null,
    onerror: null,
    pause: vi.fn(),
    removeAttribute: vi.fn((attr: string) => {
      if (attr === 'src') el.src = '';
    }),
    load: vi.fn(),
  };
  return el;
}

describe('BF-850 video_poster_cache: 48-LRU, concurrency=1, mandatory decoder teardown, reconnect clear & helpers', () => {
  beforeEach(() => {
    clearVideoPosterCache();
  });

  afterEach(() => {
    clearVideoPosterCache();
    vi.useRealTimers();
    vi.restoreAllMocks();
    vi.unstubAllGlobals();
  });

  it('formatVideoDuration & classifyVideoOrientation match BF-850 landscape/portrait/square & clamping rules', () => {
    expect(MAX_VIDEO_POSTER_CACHE).toBe(48);
    expect(MAX_CONCURRENT_VIDEO_PROBES).toBe(1);
    expect(VIDEO_PROBE_TIMEOUT_MS).toBe(6000);

    expect(formatVideoDuration(0)).toBe('00:00');
    expect(formatVideoDuration(15)).toBe('00:15');
    expect(formatVideoDuration(75)).toBe('01:15');
    expect(formatVideoDuration(3661)).toBe('1:01:01');
    expect(formatVideoDuration(Number.NaN)).toBe('');
    expect(formatVideoDuration(-1)).toBe('');
    expect(formatVideoDuration(undefined)).toBe('');

    expect(classifyVideoOrientation(1920, 1080)).toBe('landscape');
    expect(classifyVideoOrientation(1080, 1920)).toBe('portrait');
    expect(classifyVideoOrientation(1000, 1000)).toBe('square');
    expect(classifyVideoOrientation(1100, 1000)).toBe('square');
    expect(classifyVideoOrientation(undefined, undefined)).toBe('landscape');

    expect(clampVideoAspectRatioCss(4000, 400)).toBe('2.2 / 1');
    expect(clampVideoAspectRatioCss(200, 2000)).toBe('0.5 / 1');
    expect(clampVideoAspectRatioCss(undefined, undefined)).toBe('16 / 9');
  });

  it('enforces bounded 48-entry LRU eviction and clearFailedVideoPosterCache preserves ready entries for M2 reconnect retry', () => {
    for (let i = 1; i <= 48; i += 1) {
      seedVideoPosterCache(`vid-${i}`, {
        status: i % 10 === 0 ? 'failed' : 'ready',
        durationSec: i,
      });
    }
    // Touch vid-1 to promote to MRU before adding vid-49 -> vid-2 evicted, vid-1 retained
    expect(getCachedVideoPoster('vid-1')?.durationSec).toBe(1);
    seedVideoPosterCache('vid-49', { status: 'ready', durationSec: 49 });
    expect(getCachedVideoPoster('vid-1')?.durationSec).toBe(1);
    expect(getCachedVideoPoster('vid-2')).toBeUndefined();
    expect(getCachedVideoPoster('vid-49')?.durationSec).toBe(49);

    // clearFailedVideoPosterCache drops ONLY status==='failed' entries (10, 20, 30, 40)
    const cleared = clearFailedVideoPosterCache();
    expect(cleared).toBe(4);
    expect(getCachedVideoPoster('vid-10')).toBeUndefined();
    expect(getCachedVideoPoster('vid-1')?.status).toBe('ready');
    expect(getCachedVideoPoster('vid-49')?.status).toBe('ready');
  });

  it('serializes offscreen probes to concurrency=1, captures 480px JPEG poster, never attaches <video> to DOM, and tears down decoder on success/error/timeout', async () => {
    const createdVideos: FakeVideoElement[] = [];
    const origCreateEl = document.createElement.bind(document);
    let lastCanvasSize = { w: 0, h: 0 };

    vi.spyOn(document, 'createElement').mockImplementation(((tag: string) => {
      if (tag === 'video') {
        const v = makeFakeVideo(1920, 1080, 15);
        createdVideos.push(v);
        return v as unknown as HTMLElement;
      }
      if (tag === 'canvas') {
        const canvas = {
          width: 0,
          height: 0,
          getContext: () => ({
            drawImage: () => { lastCanvasSize = { w: canvas.width, h: canvas.height }; },
          }),
          toDataURL: (mime: string, q: number) => {
            expect(mime).toBe('image/jpeg');
            expect(q).toBe(0.78);
            return 'data:image/jpeg;base64,POSTER_OK';
          },
        };
        return canvas as unknown as HTMLElement;
      }
      return origCreateEl(tag);
    }) as typeof document.createElement);

    const p1 = probeVideoPoster('k1', 'http://127.0.0.1:41688/file/v1');
    const p2 = probeVideoPoster('k2', 'http://127.0.0.1:41688/file/v2');
    await Promise.resolve();
    expect(createdVideos).toHaveLength(1);
    expect(document.querySelectorAll('video')).toHaveLength(0);

    const v1 = createdVideos[0]!;
    expect(v1.muted).toBe(true);
    expect(v1.playsInline).toBe(true);
    expect(v1.preload).toBe('metadata');
    expect(v1.crossOrigin).toBe('anonymous');

    v1.onloadedmetadata?.();
    expect(v1.currentTime).toBe(0.1);
    v1.onseeked?.();
    const res1 = await p1;
    expect(res1).toEqual({
      status: 'ready',
      orientation: 'landscape',
      posterUrl: 'data:image/jpeg;base64,POSTER_OK',
      width: 1920,
      height: 1080,
      durationSec: 15,
    });
    expect(lastCanvasSize).toEqual({ w: 480, h: 270 });
    expect(v1.pause).toHaveBeenCalledTimes(1);
    expect(v1.removeAttribute).toHaveBeenCalledWith('src');
    expect(v1.load).toHaveBeenCalledTimes(1);

    // Cache hit on k1 creates 0 new decoders
    const cached1 = await probeVideoPoster('k1', 'http://127.0.0.1:41688/file/v1');
    expect(cached1).toEqual(res1);

    // Next queued probe v2 runs -> error path tears down decoder
    await Promise.resolve();
    expect(createdVideos).toHaveLength(2);
    const v2 = createdVideos[1]!;
    v2.onerror?.();
    const res2 = await p2;
    expect(res2).toEqual({ status: 'failed' });
    expect(v2.pause).toHaveBeenCalledTimes(1);
    expect(v2.removeAttribute).toHaveBeenCalledWith('src');
    expect(v2.load).toHaveBeenCalledTimes(1);

    // Timeout path (6000ms) tears down decoder
    vi.useFakeTimers();
    const p3 = probeVideoPoster('k3', 'http://127.0.0.1:41688/file/v3');
    await Promise.resolve();
    expect(createdVideos).toHaveLength(3);
    const v3 = createdVideos[2]!;
    vi.advanceTimersByTime(6000);
    const res3 = await p3;
    expect(res3).toEqual({ status: 'failed' });
    expect(v3.pause).toHaveBeenCalledTimes(1);
    expect(v3.removeAttribute).toHaveBeenCalledWith('src');
    expect(v3.load).toHaveBeenCalledTimes(1);

    // Reconnect retry clears failed k2/k3 while preserving ready k1
    expect(clearFailedVideoPosterCache()).toBe(2);
    expect(getCachedVideoPoster('k1')?.status).toBe('ready');
    expect(getCachedVideoPoster('k2')).toBeUndefined();
    expect(getCachedVideoPoster('k3')).toBeUndefined();
    expect(() => releaseVideoElement(null)).not.toThrow();
    expect(() => releaseVideoElement(undefined)).not.toThrow();
  });

  it('observeVideoPosterElement uses rootMargin 160px and disconnects immediately on first trigger or unmount', () => {
    const observeSpy = vi.fn();
    const disconnectSpy = vi.fn();
    const holder: {
      cb: ((entries: Array<{ isIntersecting: boolean; intersectionRatio: number }>) => void) | null;
      opts?: IntersectionObserverInit;
    } = { cb: null };

    vi.stubGlobal(
      'IntersectionObserver',
      class FakeIO {
        constructor(
          cb: (entries: Array<{ isIntersecting: boolean; intersectionRatio: number }>) => void,
          opts?: IntersectionObserverInit,
        ) {
          holder.cb = cb;
          holder.opts = opts;
        }
        observe = observeSpy;
        disconnect = disconnectSpy;
      },
    );

    const div = document.createElement('div');
    const onVis = vi.fn();
    const stop = observeVideoPosterElement(div, onVis);
    expect(holder.opts).toEqual({ rootMargin: '160px' });
    expect(observeSpy).toHaveBeenCalledWith(div);

    holder.cb?.([{ isIntersecting: false, intersectionRatio: 0 }]);
    expect(onVis).not.toHaveBeenCalled();
    expect(disconnectSpy).not.toHaveBeenCalled();

    holder.cb?.([{ isIntersecting: true, intersectionRatio: 0.5 }]);
    holder.cb?.([{ isIntersecting: true, intersectionRatio: 1 }]);
    expect(onVis).toHaveBeenCalledTimes(1);
    expect(disconnectSpy).toHaveBeenCalledTimes(1);
    stop();
  });
});

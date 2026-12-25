import { render } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import BotAvatar from '../view/common/BotAvatar.svelte';
import {
  PLUSH_RIG_CACHE_LIMIT,
  PLUSH_STRIP_CACHE_LIMIT,
  bakePlushLayers,
  getCachedPlushLayers,
} from '../view/common/plush-compositor';
import {
  PLUSH_MAX_DPR,
  PLUSH_STATIC_MIN_PX,
  STATIC_SPRITE_CACHE_LIMIT,
  clearPlushStaticSpriteCache,
  computePlushLayerPx,
  computePlushRigDrawPx,
  computePlushStaticDrawPx,
  drawCanvasMipmap,
  drawPlushRigLayer,
  getCachedPlushStaticDataUrl,
  getPlushStaticDataUrl,
  resolvePlushDpr,
} from '../view/common/plush-motion';
import { defaultPlushLookFor } from '../view/common/plush-catalog';
import {
  CANONICAL_DEFAULT_AVATAR_JSON,
  CANONICAL_DEFAULT_PLUSH_LOOK,
  parsePlushLookJson,
  plushLookKey,
  type PlushLook,
} from '../view/common/plush-presets';

interface DrawCall {
  sw: number;
  sh: number;
  dw: number;
  dh: number;
  smoothingEnabled: boolean;
  smoothingQuality: ImageSmoothingQuality;
}

function setWindowDpr(dpr: number): () => void {
  const desc = Object.getOwnPropertyDescriptor(window, 'devicePixelRatio');
  Object.defineProperty(window, 'devicePixelRatio', {
    configurable: true,
    value: dpr,
  });
  return () => {
    if (desc) Object.defineProperty(window, 'devicePixelRatio', desc);
    else Reflect.deleteProperty(window, 'devicePixelRatio');
  };
}

function mockCanvas2D() {
  const drawCalls: DrawCall[] = [];
  const createdCanvases: HTMLCanvasElement[] = [];
  let toDataUrlCount = 0;

  const origCreate = document.createElement.bind(document);
  const createSpy = vi.spyOn(document, 'createElement').mockImplementation(((tag: string) => {
    const el = origCreate(tag);
    if (tag.toLowerCase() === 'canvas') {
      createdCanvases.push(el as HTMLCanvasElement);
    }
    return el;
  }) as typeof document.createElement);

  const getContextSpy = vi
    .spyOn(HTMLCanvasElement.prototype, 'getContext')
    .mockImplementation(function (this: HTMLCanvasElement, kind: string) {
      if (kind !== '2d') return null;
      const ctx = {
        imageSmoothingEnabled: false,
        imageSmoothingQuality: 'low' as ImageSmoothingQuality,
        clearRect: vi.fn(),
        drawImage(
          _src: CanvasImageSource,
          _sx: number,
          _sy: number,
          sw: number,
          sh: number,
          _dx?: number,
          _dy?: number,
          dw?: number,
          dh?: number,
        ) {
          drawCalls.push({
            sw,
            sh,
            dw: dw ?? sw,
            dh: dh ?? sh,
            smoothingEnabled: ctx.imageSmoothingEnabled,
            smoothingQuality: ctx.imageSmoothingQuality,
          });
        },
      };
      return ctx as unknown as CanvasRenderingContext2D;
    });

  const toDataUrlSpy = vi
    .spyOn(HTMLCanvasElement.prototype, 'toDataURL')
    .mockImplementation(function (this: HTMLCanvasElement) {
      toDataUrlCount += 1;
      return `data:image/png;base64,MOCK_${this.width}x${this.height}_${toDataUrlCount}`;
    });

  return {
    drawCalls,
    createdCanvases,
    getToDataUrlCount: () => toDataUrlCount,
    restore() {
      createSpy.mockRestore();
      getContextSpy.mockRestore();
      toDataUrlSpy.mockRestore();
    },
  };
}

describe('Plush Avatar HD Rendering, 3x DPR, Mipmap Downsampling & BF-P3-058 Invariants', () => {
  afterEach(() => {
    clearPlushStaticSpriteCache();
    vi.restoreAllMocks();
  });

  it('supports up to 3x DPR without clamping at 2x and unifies static/rig physical pixel resolution (BF-377)', () => {
    expect(PLUSH_MAX_DPR).toBe(3);
    expect(PLUSH_STATIC_MIN_PX).toBe(16);

    const restore3 = setWindowDpr(3);
    try {
      expect(resolvePlushDpr()).toBe(3);
      // BF-377: Compact 28px static avatar aligns 1:1 with physical pixels (40 * 3 = 120), matching live rig
      expect(computePlushStaticDrawPx(28, 448)).toBe(120);
      // Hero 56px avatar uses full 3x DPR (78 * 3 = 234)
      expect(computePlushStaticDrawPx(56, 448)).toBe(234);
      // Large 112px modal avatar caps at native 448px (no wasteful upscaling)
      expect(computePlushStaticDrawPx(112, 448)).toBe(448);
      // Live rig canvas uses identical physical resolution across all sizes
      expect(computePlushRigDrawPx(28, 448)).toBe(120);
      expect(computePlushRigDrawPx(56, 448)).toBe(234);
      expect(computePlushRigDrawPx(112, 448)).toBe(448);
    } finally {
      restore3();
    }

    const restore4 = setWindowDpr(4);
    try {
      expect(resolvePlushDpr()).toBe(3);
    } finally {
      restore4();
    }

    const restore2 = setWindowDpr(2);
    try {
      expect(resolvePlushDpr()).toBe(2);
      for (const sz of [20, 24, 28, 32, 44, 48, 56, 112]) {
        expect(computePlushStaticDrawPx(sz, 448)).toBe(computePlushRigDrawPx(sz, 448));
      }
      expect(computePlushStaticDrawPx(28, 448)).toBe(80);
    } finally {
      restore2();
    }

    const restore1 = setWindowDpr(1);
    try {
      expect(resolvePlushDpr()).toBe(1);
      expect(computePlushStaticDrawPx(28, 448)).toBe(40);
      expect(computePlushRigDrawPx(28, 448)).toBe(40);
    } finally {
      restore1();
    }
  });

  it('uses progressive 2x mipmap downsampling with high-quality smoothing and releases scratch canvases', () => {
    const mock = mockCanvas2D();
    try {
      const source = document.createElement('canvas');
      source.width = 448;
      source.height = 448;
      const target = document.createElement('canvas');
      target.width = 128;
      target.height = 128;
      const ctx = target.getContext('2d')!;

      // 448 -> 224 -> 128 (2 progressive passes, never >2x per step)
      const passes128 = drawCanvasMipmap(source, ctx, 128, 128);
      expect(passes128).toBe(2);
      expect(mock.drawCalls).toHaveLength(2);
      expect(mock.drawCalls[0]).toMatchObject({
        sw: 448,
        sh: 448,
        dw: 224,
        dh: 224,
        smoothingEnabled: true,
        smoothingQuality: 'high',
      });
      expect(mock.drawCalls[1]).toMatchObject({
        sw: 224,
        sh: 224,
        dw: 128,
        dh: 128,
        smoothingEnabled: true,
        smoothingQuality: 'high',
      });

      // Every intermediate scratch canvas must be zeroed out immediately
      const scratchCanvases = mock.createdCanvases.filter((c) => c !== source && c !== target);
      expect(scratchCanvases).toHaveLength(1);
      expect(scratchCanvases[0]!.width).toBe(0);
      expect(scratchCanvases[0]!.height).toBe(0);

      // 448 -> 40 requires 4 steps: 448 -> 224 -> 112 -> 56 -> 40
      mock.drawCalls.length = 0;
      const passes40 = drawCanvasMipmap(source, ctx, 40, 40);
      expect(passes40).toBe(4);
      expect(mock.drawCalls.map((c) => [c.sw, c.dw])).toEqual([
        [448, 224],
        [224, 112],
        [112, 56],
        [56, 40],
      ]);
      for (const call of mock.drawCalls) {
        expect(call.sw / call.dw).toBeLessThanOrEqual(2);
        expect(call.smoothingEnabled).toBe(true);
        expect(call.smoothingQuality).toBe('high');
      }

      // 448 -> 234 is within 2x, so 1 direct pass with no extra scratch canvas
      mock.drawCalls.length = 0;
      const beforeCount = mock.createdCanvases.length;
      const passes234 = drawCanvasMipmap(source, ctx, 234, 234);
      expect(passes234).toBe(1);
      expect(mock.createdCanvases.length).toBe(beforeCount);
    } finally {
      mock.restore();
    }
  });

  it('reuses mipmap downsampling in getPlushStaticDataUrl and drawPlushRigLayer at 3x DPR and enforces bounded LRU caps', () => {
    const restore3 = setWindowDpr(3);
    const mock = mockCanvas2D();
    try {
      // RC3 #40253: bounded rig cache (4) + static sprite cache (64) to prevent Linux DMA-BUF/SHM FD growth.
      expect(PLUSH_RIG_CACHE_LIMIT).toBe(4);
      expect(PLUSH_STRIP_CACHE_LIMIT).toBe(32);
      expect(STATIC_SPRITE_CACHE_LIMIT).toBe(64);

      const source = document.createElement('canvas');
      source.width = 448;
      source.height = 448;

      // BF-377: Static sprite export at 28px @3x -> exact 120px, 2-step mipmap (448 -> 224 -> 120)
      const url1 = getPlushStaticDataUrl('look-a', source, 28);
      expect(url1).toContain('MOCK_120x120_1');
      expect(mock.drawCalls.map((c) => [c.sw, c.dw])).toEqual([
        [448, 224],
        [224, 120],
      ]);

      // Repeat call hits static sprite cache (zero extra toDataURL)
      const url1Again = getPlushStaticDataUrl('look-a', source, 28);
      expect(url1Again).toBe(url1);
      expect(mock.getToDataUrlCount()).toBe(1);

      // Fill cache past STATIC_SPRITE_CACHE_LIMIT (32) and confirm oldest eviction
      for (let i = 0; i < STATIC_SPRITE_CACHE_LIMIT; i += 1) {
        getPlushStaticDataUrl(`look-fill-${i}`, source, 28);
      }
      const beforeEvictedRefetch = mock.getToDataUrlCount();
      // 'look-a' was evicted when 32 newer entries arrived
      const url1Refetched = getPlushStaticDataUrl('look-a', source, 28);
      expect(url1Refetched).not.toBe(url1);
      expect(mock.getToDataUrlCount()).toBe(beforeEvictedRefetch + 1);

      // Live rig layer at 3x DPR: size=28 -> 120x120 via 448 -> 224 -> 120
      mock.drawCalls.length = 0;
      const target = document.createElement('canvas');
      const ok = drawPlushRigLayer(source, target, 28);
      expect(ok).toBe(true);
      expect(target.width).toBe(120);
      expect(target.height).toBe(120);
      expect(mock.drawCalls.map((c) => [c.sw, c.dw])).toEqual([
        [448, 224],
        [224, 120],
      ]);

      // Empty rig layer releases canvas backing store
      const emptyOk = drawPlushRigLayer(null, target, 28);
      expect(emptyOk).toBe(false);
      expect(target.width).toBe(0);
      expect(target.height).toBe(0);
    } finally {
      mock.restore();
      restore3();
    }
  });

  it('aligns plush layer box to exact integer CSS pixels and keeps BF-P3-058 zero idle animations / zero will-change / zero blur', async () => {
    for (const size of [20, 24, 25, 27, 28, 32, 34, 44, 48, 56, 112]) {
      const layerPx = computePlushLayerPx(size);
      const offset = (Math.round(size) - layerPx) / 2;
      expect(Number.isInteger(layerPx)).toBe(true);
      expect(Number.isInteger(offset)).toBe(true);
    }

    const rIdle = render(BotAvatar, { name: '清晰小云朵', badge: 'idle', size: 28, animated: true });
    expect(rIdle.container.querySelectorAll('canvas')).toHaveLength(0);
    const stage = rIdle.container.querySelector('.bf-avatar-stage') as HTMLElement | null;
    expect(stage?.style.getPropertyValue('--bf-layer-px')).toBe('40px');
    expect(stage?.style.getPropertyValue('--bf-layer-offset')).toBe('-6px');
    rIdle.unmount();

    const fsMod = 'node:fs';
    const { readFileSync } = (await import(/* @vite-ignore */ fsMod)) as {
      readFileSync: (path: string, encoding: 'utf8') => string;
    };
    const botAvatarCss = readFileSync('src/view/common/bot-avatar.css', 'utf8');
    expect(botAvatarCss).toContain('object-fit: contain;');
    expect(botAvatarCss).toContain('left: var(--bf-layer-offset);');
    expect(botAvatarCss).toContain('transform: none;');
    expect(botAvatarCss).not.toMatch(/will-change\s*:/);
    expect(botAvatarCss).not.toMatch(/blur\(/);
    // BF-377: Hover lift must stay integer translateY without fractional scale resampling
    const hoverMatch = botAvatarCss.match(
      /\.bf-avatar:not\(\.bf-anim-still\)\.is-plush:hover\s+\.bf-avatar-hover\s*\{([^}]*)\}/,
    );
    expect(hoverMatch?.[1]).toContain('translateY(-2px)');
    expect(hoverMatch?.[1]).not.toMatch(/scale\(/);
    expect(botAvatarCss).not.toMatch(
      /\.bf-anim-(idle|waiting|error|paused|offline)[^{]*\{[^}]*animation\s*:/,
    );
  });

  it('defers evicted in-flight rig release across concurrent bakes, populates static cache, and zeros evicted canvases on macrotask flush (BF-612)', async () => {
    expect(PLUSH_RIG_CACHE_LIMIT).toBe(4);
    expect(STATIC_SPRITE_CACHE_LIMIT).toBe(64);

    const restoreDpr = setWindowDpr(2);
    let resolveDecode!: () => void;
    const decodeGate = new Promise<void>((resolve) => {
      resolveDecode = resolve;
    });

    const origImage = globalThis.Image;
    const origImageData = globalThis.ImageData;
    let toDataUrlSeq = 0;

    class MockImage {
      src = '';
      decode(): Promise<void> {
        return decodeGate;
      }
    }

    class MockImageData {
      data: Uint8ClampedArray;
      width: number;
      height: number;
      constructor(data: Uint8ClampedArray, width: number, height: number) {
        this.data = data;
        this.width = width;
        this.height = height;
      }
    }

    globalThis.Image = MockImage as unknown as typeof Image;
    if (typeof globalThis.ImageData === 'undefined') {
      globalThis.ImageData = MockImageData as unknown as typeof ImageData;
    }

    const getContextSpy = vi
      .spyOn(HTMLCanvasElement.prototype, 'getContext')
      .mockImplementation(function (this: HTMLCanvasElement, kind: string) {
        if (kind !== '2d') return null;
        return {
          imageSmoothingEnabled: false,
          imageSmoothingQuality: 'low' as ImageSmoothingQuality,
          fillStyle: '',
          strokeStyle: '',
          lineCap: 'butt',
          lineWidth: 1,
          clearRect: vi.fn(),
          drawImage: vi.fn(),
          getImageData: (_x: number, _y: number, w: number, h: number) => ({
            data: new Uint8ClampedArray(w * h * 4).fill(200),
          }),
          putImageData: vi.fn(),
          save: vi.fn(),
          restore: vi.fn(),
          beginPath: vi.fn(),
          arc: vi.fn(),
          ellipse: vi.fn(),
          fill: vi.fn(),
          stroke: vi.fn(),
        } as unknown as CanvasRenderingContext2D;
      });

    const toDataUrlSpy = vi
      .spyOn(HTMLCanvasElement.prototype, 'toDataURL')
      .mockImplementation(function (this: HTMLCanvasElement) {
        toDataUrlSeq += 1;
        return `data:image/png;base64,BF612_${this.width}x${this.height}_${toDataUrlSeq}`;
      });

    try {
      const total = PLUSH_RIG_CACHE_LIMIT + 8;
      const looks: PlushLook[] = Array.from({ length: total }, (_, idx) => ({
        shape: 'round',
        color: `#20${idx.toString(16).padStart(2, '0')}A0`,
        eyes: idx % 2 === 0 ? 'sparkle' : 'smile',
        eyewear: null,
        accessories: [],
        accessoryColors: {},
      }));

      const jobs = looks.map((look) =>
        bakePlushLayers(look).then((rig) => {
          const widthAtMicrotask = rig?.combined.width ?? 0;
          const url = rig ? getPlushStaticDataUrl(plushLookKey(look), rig.combined, 28) : null;
          return { look, rig, widthAtMicrotask, url };
        }),
      );

      // Release shared strip decode after all 20 concurrent bakes are queued (> 12-slot LRU cap)
      resolveDecode();
      const results = await Promise.all(jobs);

      expect(results).toHaveLength(total);
      for (const item of results) {
        expect(item.rig).not.toBeNull();
        expect(item.widthAtMicrotask).toBeGreaterThan(0);
        expect(item.url).toMatch(/^data:image\/png;base64,/);
      }

      // Synchronous static PNG cache direct hit must succeed for all 20/20 looks
      for (const item of results) {
        expect(getCachedPlushStaticDataUrl(plushLookKey(item.look), 28)).toBe(item.url);
      }

      // Flush macrotask queue so scheduled deferred releases execute
      await new Promise<void>((resolve) => setTimeout(resolve, 0));

      const zeroedCount = results.filter((item) => item.rig!.combined.width === 0).length;
      const retainedCount = results.filter((item) => item.rig!.combined.width > 0).length;
      expect(zeroedCount).toBe(total - PLUSH_RIG_CACHE_LIMIT);
      expect(retainedCount).toBe(PLUSH_RIG_CACHE_LIMIT);

      const cachedRigCount = looks.filter((look) => getCachedPlushLayers(look) !== null).length;
      expect(cachedRigCount).toBeLessThanOrEqual(PLUSH_RIG_CACHE_LIMIT);
      expect(cachedRigCount).toBe(PLUSH_RIG_CACHE_LIMIT);

      // Static cache still hits 20/20 synchronously even after evicted rig canvases are zeroed
      for (const item of results) {
        expect(getCachedPlushStaticDataUrl(plushLookKey(item.look), 28)).toBe(item.url);
      }
    } finally {
      await new Promise<void>((resolve) => setTimeout(resolve, 0));
      getContextSpy.mockRestore();
      toDataUrlSpy.mockRestore();
      globalThis.Image = origImage;
      globalThis.ImageData = origImageData;
      clearPlushStaticSpriteCache();
      restoreDpr();
    }
  });

  it('Default bot avatar SOT: empty/{} avatar_json renders identical canonical plush look regardless of vendor (agy == codex == deepseek)', () => {
    const expectedJson =
      '{"kind":"plush","plush":{"shape":"cloud","color":"#4D8DFF","eyes":"sparkle","eyewear":null,"accessories":[],"accessoryColors":{}}}';
    expect(CANONICAL_DEFAULT_AVATAR_JSON).toBe(expectedJson);
    expect(parsePlushLookJson(CANONICAL_DEFAULT_AVATAR_JSON)).toEqual(CANONICAL_DEFAULT_PLUSH_LOOK);

    const expectedKey = plushLookKey(CANONICAL_DEFAULT_PLUSH_LOOK);
    expect(expectedKey).toBe('cloud|#4D8DFF|sparkle||');

    const vendors = ['agy', 'codex', 'deepseek'] as const;
    for (const vendor of vendors) {
      expect(defaultPlushLookFor('Manager', vendor)).toEqual(CANONICAL_DEFAULT_PLUSH_LOOK);

      for (const rawAvatar of ['', '   ', '{}']) {
        const res = render(BotAvatar, {
          name: 'Manager',
          vendor,
          avatarJson: rawAvatar,
          size: 28,
          animated: false,
        });
        const el = res.container.querySelector('[data-testid="bot-avatar"]');
        expect(el?.getAttribute('data-look-key')).toBe(expectedKey);
        expect(el?.getAttribute('data-role')).toBe('director');
        res.unmount();
      }
    }
  });
});

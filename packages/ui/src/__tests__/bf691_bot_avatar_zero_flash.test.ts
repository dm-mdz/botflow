import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { readPlushLookHintsRaw } from '../bindings/prefs.svelte';
import BotAvatar from '../components/common/BotAvatar.svelte';
import {
  clearPlushAvatarCache,
  flushPlushLookHintsNow,
  getPlushDataUrlSync,
  PLUSH_CACHE_MAX_ENTRIES,
  readPlushLookHint,
  resolvePlushCacheBucketPx,
  writePlushDataUrl,
  writePlushLookHint,
} from '../components/common/plush_avatar_cache';
import {
  plushLookKey,
  serializePlushLook,
  type PlushLook,
} from '../components/common/plush_presets';

const COMMON_DIR = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../components/common');

describe('Train-4B BF-691 & Item 7 P0: Zero flat SVG fallback & PlushLook cache', () => {
  beforeEach(() => {
    cleanup();
    clearPlushAvatarCache({ clearHints: true });
  });

  afterEach(() => {
    cleanup();
    clearPlushAvatarCache({ clearHints: true });
  });

  it('uproots BotAvatarSkeletonSvg.svelte, buildPlushSkeletonSvg & dead sprite CSS completely and keeps bucket sizing', () => {
    expect(fs.existsSync(path.join(COMMON_DIR, 'BotAvatarSkeletonSvg.svelte'))).toBe(false);
    const cacheSrc = fs.readFileSync(path.join(COMMON_DIR, 'plush_avatar_cache.ts'), 'utf8');
    const avatarSrc = fs.readFileSync(path.join(COMMON_DIR, 'BotAvatar.svelte'), 'utf8');
    const avatarCss = fs.readFileSync(path.join(COMMON_DIR, 'bot_avatar.css'), 'utf8');

    expect(cacheSrc).not.toContain('buildPlushSkeletonSvg');
    expect(cacheSrc).not.toContain('SHAPE_SVG_PATHS');
    expect(cacheSrc).not.toContain('PlushSkeletonSpec');
    expect(avatarSrc).not.toContain('BotAvatarSkeletonSvg');
    expect(avatarSrc).not.toContain('buildPlushSkeletonSvg');
    expect(avatarCss).not.toContain('.bf-avatar-svg');
    expect(avatarCss).not.toContain('.bf-sprite-body');
    expect(avatarCss).toContain('.bf-avatar-placeholder');

    expect(resolvePlushCacheBucketPx(28)).toBe(36);
    expect(resolvePlushCacheBucketPx(56)).toBe(56);
    expect(resolvePlushCacheBucketPx(88)).toBe(96);
  });

  it('persists look hints via prefs.svelte.ts and renders clean transparent placeholder (0 bot-avatar-skeleton / 0 face <svg>) on cache miss', () => {
    const customLook: PlushLook = {
      shape: 'diamond',
      color: '#C462E8',
      eyes: 'smile',
      eyewear: null,
      accessories: [],
      accessoryColors: {},
    };
    writePlushLookHint(88, customLook);
    flushPlushLookHintsNow();
    expect(readPlushLookHintsRaw()).toContain('#C462E8');
    expect(readPlushLookHint(88)?.shape).toBe('diamond');

    const view = render(BotAvatar, { botId: 88, size: 36, animated: false });
    const root = screen.getByTestId('bot-avatar');
    expect(root.getAttribute('data-look-key')).toBe(plushLookKey(customLook));
    expect(screen.queryByTestId('bot-avatar-skeleton')).toBeNull();
    expect(view.container.querySelector('.bf-avatar-stage svg')).toBeNull();
    expect(view.container.querySelector('.bf-avatar-placeholder')).toBeTruthy();
    expect(view.container.innerHTML).not.toContain('#16A34A');
    view.unmount();
  });

  it('hits synchronous memory mirror on Frame 0 and performs atomic swap without null-clearing previous frame', async () => {
    const lookA: PlushLook = {
      shape: 'hexagon',
      color: '#12B5A5',
      eyes: 'sparkle',
      eyewear: null,
      accessories: [],
      accessoryColors: {},
    };
    const lookB: PlushLook = {
      shape: 'flower6',
      color: '#FF8A3D',
      eyes: 'smile',
      eyewear: null,
      accessories: [],
      accessoryColors: {},
    };
    const fakeDataUrlA = 'data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==';
    await writePlushDataUrl(plushLookKey(lookA), 36, fakeDataUrlA);
    expect(getPlushDataUrlSync(plushLookKey(lookA), 32)).toBe(fakeDataUrlA);

    // Frame-0 cache hit -> static <img> is painted synchronously with 0 blank gap!
    const view = render(BotAvatar, {
      botId: 42,
      avatarJson: serializePlushLook(lookA),
      size: 32,
      animated: false,
    });
    const img0 = view.container.querySelector('img.bf-plush-static') as HTMLImageElement | null;
    expect(img0?.getAttribute('src')).toBe(fakeDataUrlA);

    // Switch same botId to uncached lookB -> previous staticUrl stays painted (no null-clear flash!)
    await view.rerender({
      botId: 42,
      avatarJson: serializePlushLook(lookB),
      size: 32,
      animated: false,
    });
    const imgDuringBake = view.container.querySelector('img.bf-plush-static') as HTMLImageElement | null;
    expect(imgDuringBake?.getAttribute('src')).toBe(fakeDataUrlA);
    view.unmount();
  });

  it('enforces <=64 LRU memory bound and preserves interactive={true} poke & keyboard Enter/Space (S1223-072211)', async () => {
    for (let i = 0; i < PLUSH_CACHE_MAX_ENTRIES + 8; i += 1) {
      await writePlushDataUrl(`look_${i}`, 36, `data:image/png;base64,AAA_${i}`);
    }
    // Oldest entry evicted, newest preserved
    expect(getPlushDataUrlSync('look_0', 36)).toBeNull();
    expect(getPlushDataUrlSync(`look_${PLUSH_CACHE_MAX_ENTRIES + 7}`, 36)).toBe(
      `data:image/png;base64,AAA_${PLUSH_CACHE_MAX_ENTRIES + 7}`,
    );

    const view = render(BotAvatar, {
      botId: 7,
      name: 'PokeBot',
      size: 48,
      interactive: true,
      animated: true,
    });
    const root = screen.getByTestId('bot-avatar');
    expect(root.getAttribute('role')).toBe('button');
    await fireEvent.click(root);
    await waitFor(() => expect(screen.getByTestId('bot-poke-bubble').textContent?.trim().length).toBeGreaterThan(0));
    await fireEvent.keyDown(root, { key: 'Enter' });
    expect(screen.getByTestId('bot-poke-bubble')).toBeTruthy();
    view.unmount();
  });
});

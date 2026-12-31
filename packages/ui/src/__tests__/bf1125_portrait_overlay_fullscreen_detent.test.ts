import { readFileSync } from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import CompactWorkbenchOverlay from '../shells/compact/CompactWorkbenchOverlay.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';

function makeTouchInit(x: number, y: number): { touches: Array<{ clientX: number; clientY: number }> } {
  return { touches: [{ clientX: x, clientY: y }] };
}

describe('BF-1125 Portrait CompactWorkbenchOverlay 2-Detent Sheet <-> Fullscreen', () => {
  const haptics: string[] = [];

  beforeEach(() => {
    haptics.length = 0;
    routerStore.workbenchTab = 'dynamic';
    (window as unknown as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      triggerHaptic: vi.fn(async (kind: string) => {
        haptics.push(kind);
        return { ok: true };
      }),
    };
    vi.spyOn(workspaceStore, 'getBot').mockReturnValue(undefined);
  });

  afterEach(() => {
    cleanup();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('starts in sheet detent (82dvh), expands to fullscreen on pull-down >= 56px, and snaps back to sheet on pull-up <= -56px', async () => {
    const onClose = vi.fn();
    render(CompactWorkbenchOverlay, {
      props: { open: true, botId: 0, projId: 1, onClose },
    });
    await tick();

    const overlay = screen.getByTestId('phone-bot-space-overlay');
    const grabber = screen.getByTestId('phone-bot-space-drag-handle');

    expect(overlay.getAttribute('data-mode')).toBe('drop_sheet');
    expect(overlay.getAttribute('data-detent')).toBe('sheet');
    expect(overlay.classList.contains('is-fullscreen')).toBe(false);

    // Short pull-down (< 56px) tracks finger then snaps back to sheet without expanding
    await fireEvent.touchStart(grabber, makeTouchInit(180, 500));
    await fireEvent.touchMove(grabber, makeTouchInit(180, 540));
    expect(overlay.getAttribute('data-drag-y')).toBe('40');
    await fireEvent.touchEnd(grabber);
    expect(overlay.getAttribute('data-detent')).toBe('sheet');
    expect(overlay.getAttribute('data-mode')).toBe('drop_sheet');
    expect(onClose).not.toHaveBeenCalled();

    // Pull-down >= 56px from grabber expands smoothly to fullscreen detent with light haptic
    await fireEvent.touchStart(grabber, makeTouchInit(180, 500));
    await fireEvent.touchMove(grabber, makeTouchInit(180, 580));
    expect(overlay.getAttribute('data-drag-y')).toBe('80');
    await fireEvent.touchEnd(grabber);
    await tick();
    expect(overlay.getAttribute('data-detent')).toBe('full');
    expect(overlay.getAttribute('data-mode')).toBe('fullscreen');
    expect(overlay.classList.contains('is-fullscreen')).toBe(true);
    expect(screen.getByTestId('phone-bot-space-drag-handle')).toBeTruthy();
    expect(haptics).toEqual(['light']);
    expect(onClose).not.toHaveBeenCalled();

    // Short pull-up (> -56px) in fullscreen stays fullscreen
    await fireEvent.touchStart(grabber, makeTouchInit(180, 760));
    await fireEvent.touchMove(grabber, makeTouchInit(180, 720));
    expect(overlay.getAttribute('data-drag-y')).toBe('-40');
    await fireEvent.touchEnd(grabber);
    expect(overlay.getAttribute('data-detent')).toBe('full');

    // Pull-up <= -56px from fullscreen snaps back to sheet detent (never closes directly, never stuck)
    await fireEvent.touchStart(grabber, makeTouchInit(180, 760));
    await fireEvent.touchMove(grabber, makeTouchInit(180, 690));
    expect(overlay.getAttribute('data-drag-y')).toBe('-70');
    await fireEvent.touchEnd(grabber);
    await tick();
    expect(overlay.getAttribute('data-detent')).toBe('sheet');
    expect(overlay.getAttribute('data-mode')).toBe('drop_sheet');
    expect(overlay.classList.contains('is-fullscreen')).toBe(false);
    expect(haptics).toEqual(['light', 'light']);
    expect(onClose).not.toHaveBeenCalled();

    // Pull-up < -72px from sheet dismisses overlay cleanly
    await fireEvent.touchStart(grabber, makeTouchInit(180, 520));
    await fireEvent.touchMove(grabber, makeTouchInit(180, 420));
    await fireEvent.touchEnd(grabber);
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(haptics).toEqual(['light', 'light', 'light']);
  });

  it('respects inner scroll boundaries for non-grabber pull-down & pull-up, and resets detent to sheet on reopen', async () => {
    const onClose = vi.fn();
    const { rerender } = render(CompactWorkbenchOverlay, {
      props: { open: true, botId: 0, projId: 1, onClose },
    });
    await tick();

    const overlay = screen.getByTestId('phone-bot-space-overlay');
    const scroller = document.createElement('div');
    Object.defineProperty(scroller, 'scrollHeight', { value: 900, configurable: true });
    Object.defineProperty(scroller, 'clientHeight', { value: 300, configurable: true });
    Object.defineProperty(scroller, 'scrollTop', { value: 40, configurable: true, writable: true });
    overlay.querySelector('.ph-bs-body')?.appendChild(scroller);

    // Scrolled down (scrollTop=40 > 2): pulling down inside body scrolls content instead of expanding
    await fireEvent.touchStart(scroller, makeTouchInit(160, 200));
    await fireEvent.touchMove(scroller, makeTouchInit(160, 320));
    await fireEvent.touchEnd(scroller);
    expect(overlay.getAttribute('data-detent')).toBe('sheet');

    // At top of scroller (scrollTop=0 <= 2): pulling down inside body expands to fullscreen
    scroller.scrollTop = 0;
    await fireEvent.touchStart(scroller, makeTouchInit(160, 200));
    await fireEvent.touchMove(scroller, makeTouchInit(160, 290));
    await fireEvent.touchEnd(scroller);
    await tick();
    expect(overlay.getAttribute('data-detent')).toBe('full');

    // In fullscreen with remaining downward scroll (scrollTop=0 < 600): pulling up scrolls content, stays full
    await fireEvent.touchStart(scroller, makeTouchInit(160, 400));
    await fireEvent.touchMove(scroller, makeTouchInit(160, 260));
    await fireEvent.touchEnd(scroller);
    expect(overlay.getAttribute('data-detent')).toBe('full');

    // At bottom of scroller (scrollTop=600): pulling up inside body returns to sheet
    scroller.scrollTop = 600;
    await fireEvent.touchStart(scroller, makeTouchInit(160, 400));
    await fireEvent.touchMove(scroller, makeTouchInit(160, 310));
    await fireEvent.touchEnd(scroller);
    await tick();
    expect(overlay.getAttribute('data-detent')).toBe('sheet');

    // Expand again, close via Escape, reopen -> detent resets to sheet
    await fireEvent.touchStart(screen.getByTestId('phone-bot-space-drag-handle'), makeTouchInit(160, 500));
    await fireEvent.touchMove(screen.getByTestId('phone-bot-space-drag-handle'), makeTouchInit(160, 580));
    await fireEvent.touchEnd(screen.getByTestId('phone-bot-space-drag-handle'));
    await tick();
    expect(overlay.getAttribute('data-detent')).toBe('full');

    await fireEvent.keyDown(overlay, { key: 'Escape' });
    expect(onClose).toHaveBeenCalledTimes(1);

    await rerender({ open: false, botId: 0, projId: 1, onClose });
    await tick();
    await rerender({ open: true, botId: 0, projId: 1, onClose });
    await tick();
    expect(screen.getByTestId('phone-bot-space-overlay').getAttribute('data-detent')).toBe('sheet');
    expect(screen.getByTestId('phone-bot-space-overlay').getAttribute('data-mode')).toBe('drop_sheet');
  });

  it('preserves preview_full precedence and backdrop tap close in sheet mode', async () => {
    const onClose = vi.fn();
    render(CompactWorkbenchOverlay, {
      props: { open: true, botId: 0, projId: 1, onClose },
    });
    await tick();

    routerStore.workbenchTab = 'preview';
    await tick();
    const overlay = screen.getByTestId('phone-bot-space-overlay');
    expect(overlay.getAttribute('data-mode')).toBe('preview_full');
    expect(screen.queryByTestId('phone-bot-space-drag-handle')).toBeNull();

    routerStore.workbenchTab = 'dynamic';
    await tick();
    await fireEvent.click(screen.getByTestId('phone-bot-space-backdrop'));
    expect(onClose).toHaveBeenCalledTimes(1);
  });

  it('QA R1 P1-3: keeps safe-top padding strictly on .is-preview-full and never double-pads .is-fullscreen', () => {
    const src = readFileSync(
      path.resolve(process.cwd(), 'src/shells/compact/CompactWorkbenchOverlay.svelte'),
      'utf8',
    );
    const fullMatch = src.match(/\.ph-wb-overlay\.is-fullscreen\s*\{([^}]*)\}/);
    const previewMatch = src.match(/\.ph-wb-overlay\.is-preview-full\s*\{([^}]*)\}/);
    expect(fullMatch).not.toBeNull();
    expect(previewMatch).not.toBeNull();
    expect(fullMatch![1]).not.toContain('padding-top');
    expect(fullMatch![1]).not.toContain('--bf-safe-top');
    expect(previewMatch![1]).toContain('padding-top: max(env(safe-area-inset-top, 0px), var(--bf-safe-top, 0px))');
    expect(src.split('\n').length).toBeLessThanOrEqual(140);
  });
});

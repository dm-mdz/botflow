import { readFileSync } from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import CompactBottomDock from '../shells/compact/CompactBottomDock.svelte';
import {
  DRAG_SNAP_DURATION_MS,
  PORTAL_BOX_SIZE_REGULAR,
  PORTAL_DURATION_MS,
  PORTAL_SWIPE_DISTANCE_PX,
  PORTAL_SWIPE_VELOCITY_PX_S,
  PRESS_SQUASH_DURATION_MS,
  TAP_BOUNCE_DURATION_MS,
  computeDragProgress,
  computePortalVisualFrame,
  easeOutBack,
  shouldCommitPortalSwipe,
  stepPortalTimelines,
  type PortalTimelineState,
} from '../shells/compact/compact_portal_physics';

const readUi = (rel: string): string => readFileSync(path.resolve(process.cwd(), rel), 'utf8');

describe('BF-839 (P0 BlackholePortal Dock) & BF-841 (Scoped Apple Liquid Glass Dock)', () => {
  const haptics: string[] = [];

  beforeEach(() => {
    haptics.length = 0;
    (window as unknown as { bfHost?: unknown }).bfHost = {
      triggerHaptic: vi.fn(async (kind: string) => {
        haptics.push(kind);
        return { ok: true };
      }),
    };
  });

  afterEach(() => {
    cleanup();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
    vi.useRealTimers();
  });

  it('BF-839 physics math matches exact f03e761b constants, press squash, tidal drag, slits, squeeze swap & jelly settle', () => {
    expect(PRESS_SQUASH_DURATION_MS).toBe(110);
    expect(DRAG_SNAP_DURATION_MS).toBe(190);
    expect(PORTAL_DURATION_MS).toBe(420);
    expect(TAP_BOUNCE_DURATION_MS).toBe(380);
    expect(PORTAL_SWIPE_DISTANCE_PX).toBe(24);
    expect(PORTAL_SWIPE_VELOCITY_PX_S).toBe(260);
    expect(easeOutBack(0.5)).toBeGreaterThan(1);

    // Press squash at t=1: sx=1.09, sy=0.87, dy=2.4
    const pressed = computePortalVisualFrame({
      portalT: null, portalDir: -1, dragProgress: 0, tapT: null, pressT: 1, boxSize: PORTAL_BOX_SIZE_REGULAR,
    });
    expect(pressed.pressSx).toBeCloseTo(1.09, 4);
    expect(pressed.pressSy).toBeCloseTo(0.87, 4);
    expect(pressed.pressDy).toBeCloseTo(2.4, 4);
    expect(pressed.clipHorizontal).toBe(false);

    // Multi-project drag vs single-project rubber-band resistance
    expect(computeDragProgress(-21, 3)).toBeCloseTo(-0.5, 4);
    expect(computeDragProgress(-21, 1)).toBeCloseTo(-21 / 72, 4);
    expect(shouldCommitPortalSwipe(23, 100, 3)).toBe(false);
    expect(shouldCommitPortalSwipe(24, 0, 3)).toBe(true);
    expect(shouldCommitPortalSwipe(10, 260, 3)).toBe(true);
    expect(shouldCommitPortalSwipe(60, 400, 1)).toBe(false);

    // Live drag tidal transform & left edge slit
    const dragged = computePortalVisualFrame({
      portalT: null, portalDir: -1, dragProgress: -0.5, tapT: null, pressT: 0, boxSize: PORTAL_BOX_SIZE_REGULAR,
    });
    expect(dragged.incoming.tx).toBeCloseTo(-6, 4);
    expect(dragged.incoming.sx).toBeCloseTo(0.91, 4);
    expect(dragged.incoming.sy).toBeCloseTo(1.06, 4);
    expect(dragged.incoming.rotRad).toBeCloseTo(-0.07, 4);
    expect(dragged.leftSlit.visible).toBe(true);
    expect(dragged.rightSlit.visible).toBe(false);
    expect(dragged.clipHorizontal).toBe(true);

    // 420ms squeeze-in / squeeze-out / jelly settle lifecycle
    const midOut = computePortalVisualFrame({
      portalT: 0.26, portalDir: -1, dragProgress: 0, tapT: null, pressT: 0, boxSize: PORTAL_BOX_SIZE_REGULAR,
    });
    expect(midOut.outgoing.visible).toBe(true);
    expect(midOut.outgoing.sx).toBeLessThan(0.7);
    expect(midOut.leftSlitOpen).toBeGreaterThan(0.8);

    const midIn = computePortalVisualFrame({
      portalT: 0.5, portalDir: -1, dragProgress: 0, tapT: null, pressT: 0, boxSize: PORTAL_BOX_SIZE_REGULAR,
    });
    expect(midIn.incoming.visible).toBe(true);
    expect(midIn.rightSlitOpen).toBeGreaterThan(0.8);

    const jelly = computePortalVisualFrame({
      portalT: 0.82, portalDir: -1, dragProgress: 0, tapT: null, pressT: 0, boxSize: PORTAL_BOX_SIZE_REGULAR,
    });
    expect(jelly.incoming.sx).toBeGreaterThan(1.0);
    expect(jelly.incoming.ty).toBeLessThan(0);

    // Tap damped jelly + amber ring pulse (0 green)
    const tapMid = computePortalVisualFrame({
      portalT: null, portalDir: -1, dragProgress: 0, tapT: 0.2, pressT: 0, boxSize: PORTAL_BOX_SIZE_REGULAR,
    });
    expect(tapMid.ring.visible).toBe(true);
    expect(tapMid.ring.radius).toBeGreaterThan(PORTAL_BOX_SIZE_REGULAR * 0.34);

    // Timeline settles to inactive=false cleanly at t=1.0 (0 idle frames)
    const tl: PortalTimelineState = {
      pressT: 0, pressFrom: 0, pressTo: 1, pressStartMs: 0,
      dragProgress: -0.5, snapStartVal: -0.5, snapStartMs: 0,
      portalT: 0, portalStartMs: 0, tapT: 0, tapStartMs: 0,
    };
    const done = stepPortalTimelines(tl, 500);
    expect(done.active).toBe(false);
    expect(done.portalDone).toBe(true);
    expect(tl.portalT).toBeNull();
    expect(tl.tapT).toBeNull();
    expect(tl.dragProgress).toBe(0);
  });

  it('BF-839 CompactBottomDock haptics (side=selection, tap=light, swipe/longPress=medium), live drag slits, threshold switch & external project sync', async () => {
    vi.useFakeTimers();
    let rafQueue: Array<FrameRequestCallback> = [];
    vi.spyOn(window, 'requestAnimationFrame').mockImplementation((cb) => {
      rafQueue.push(cb);
      return rafQueue.length;
    });
    vi.spyOn(window, 'cancelAnimationFrame').mockImplementation(() => undefined);

    const onSelectTab = vi.fn();
    const onSwipeProject = vi.fn();
    const onCenterLongPressStart = vi.fn();
    const onCenterLongPressEnd = vi.fn();

    const { rerender } = render(CompactBottomDock, {
      props: {
        activeTab: 'bots',
        projectCount: 3,
        activeProjectIndex: 0,
        mascotBotId: 101,
        mascotName: 'Alpha',
        onSelectTab,
        onSwipeProject,
        onCenterLongPressStart,
        onCenterLongPressEnd,
      },
    });

    // Side tab -> 'selection'
    await fireEvent.click(screen.getByTestId('phone-nav-approvals'));
    expect(haptics.at(-1)).toBe('selection');

    const center = screen.getByTestId('phone-nav-master');
    // Quick tap -> 'light' + tap bounce ring
    await fireEvent.pointerDown(center, { pointerId: 1, clientX: 200, clientY: 800 });
    await fireEvent.pointerUp(center, { pointerId: 1, clientX: 200, clientY: 800 });
    expect(haptics.at(-1)).toBe('light');
    expect(onSelectTab).toHaveBeenCalledWith('master');

    // Slow live drag < 24px (15px over 100ms -> 150px/s < 260px/s) -> shows left slit, snaps back without switching
    await fireEvent.pointerDown(center, { pointerId: 2, clientX: 200, clientY: 800 });
    vi.advanceTimersByTime(100);
    await fireEvent.pointerMove(center, { pointerId: 2, clientX: 185, clientY: 800 });
    expect(screen.getByTestId('phone-portal-slit-left')).toBeTruthy();
    expect(screen.getByTestId('phone-portal-stage').getAttribute('data-clip-horizontal')).toBe('1');
    await fireEvent.pointerUp(center, { pointerId: 2, clientX: 185, clientY: 800 });
    expect(onSwipeProject).not.toHaveBeenCalled();

    // Drag >= 24px -> 'medium' haptic + onSwipeProject(+1) + portal active
    await fireEvent.pointerDown(center, { pointerId: 3, clientX: 200, clientY: 800 });
    vi.advanceTimersByTime(100);
    await fireEvent.pointerMove(center, { pointerId: 3, clientX: 170, clientY: 800 });
    await fireEvent.pointerUp(center, { pointerId: 3, clientX: 170, clientY: 800 });
    expect(haptics.at(-1)).toBe('medium');
    expect(onSwipeProject).toHaveBeenCalledWith(1);
    expect(center.getAttribute('data-portal-active')).toBe('1');

    // Advance RAF past 420ms -> settles cleanly with 0 further RAFs
    vi.advanceTimersByTime(500);
    const pending = rafQueue.splice(0);
    for (const cb of pending) cb(performance.now());
    await tick();
    expect(center.getAttribute('data-portal-active')).toBe('0');
    expect(rafQueue).toHaveLength(0);

    // External TopBar project switch (activeProjectIndex 0 -> 2) triggers portal swap
    await rerender({
      activeTab: 'master',
      projectCount: 3,
      activeProjectIndex: 2,
      mascotBotId: 103,
      mascotName: 'Gamma',
      onSelectTab,
      onSwipeProject,
      onCenterLongPressStart,
      onCenterLongPressEnd,
    });
    expect(center.getAttribute('data-portal-active')).toBe('1');

    // Long press >= 320ms -> 'medium' haptic
    await fireEvent.pointerDown(center, { pointerId: 4, clientX: 200, clientY: 800 });
    vi.advanceTimersByTime(330);
    expect(onCenterLongPressStart).toHaveBeenCalledTimes(1);
    expect(haptics.at(-1)).toBe('medium');
    await fireEvent.pointerUp(center, { pointerId: 4, clientX: 200, clientY: 800 });
    expect(onCenterLongPressEnd).toHaveBeenCalledTimes(1);
  });

  it('BF-841 scoped Apple Liquid Glass ONLY on .ph-dock-bar::before + Android/OHOS tune + fallbacks + 0 green ring + 0 setInterval + LOC caps', () => {
    const chromeCss = readUi('src/shells/compact/compact_chrome.css');
    const shellCss = readUi('src/shells/compact/compact_shell.css');
    const drawerCss = readUi('src/shells/compact/compact_drawer.css');
    const tokensCss = readUi('src/styles/tokens.css');
    const portalSvelte = readUi('src/shells/compact/CompactBlackholePortal.svelte');
    const portalTs = readUi('src/shells/compact/compact_portal_physics.ts');
    const dockSvelte = readUi('src/shells/compact/CompactBottomDock.svelte');

    // Strict LOC budgets
    expect(dockSvelte.split('\n').length).toBeLessThanOrEqual(225);
    expect(portalSvelte.split('\n').length).toBeLessThanOrEqual(185);
    expect(portalTs.split('\n').length).toBeLessThanOrEqual(175);
    expect(chromeCss.split('\n').length).toBeLessThanOrEqual(400);

    // Zero green ring & zero setInterval
    expect(portalSvelte).not.toMatch(/#16a34a|#22c55e|0xFF16A34A|setInterval/i);
    expect(portalTs).not.toMatch(/setInterval/i);

    // Liquid Glass strictly scoped to .ph-dock-bar::before
    expect(chromeCss).toMatch(/\.ph-dock-bar\s*\{[^}]*overflow:\s*visible;[^}]*isolation:\s*isolate;/s);
    expect(chromeCss).toMatch(/\.ph-dock-bar::before\s*\{[^}]*backdrop-filter:\s*blur\(22px\)\s+saturate\(185%\)/s);
    expect(chromeCss).toMatch(/html\[data-host-platform='android'\]\s+\.ph-dock-bar::before[\s\S]*?backdrop-filter:\s*blur\(16px\)\s+saturate\(160%\)/);
    expect(chromeCss).toMatch(/@supports\s+not\s*\([^)]*backdrop-filter/i);
    expect(chromeCss).toMatch(
      /html\[data-host-platform\]\s+\.bf-phone-shell\[data-memory-pressure='critical'\]\s+\.ph-dock-bar::before[\s\S]*?html\[data-host-platform\]\[data-memory-pressure='critical'\]\s+\.ph-dock-bar::before[\s\S]*?\.bf-phone-shell\[data-memory-pressure='critical'\]\s+\.ph-dock-bar::before[\s\S]*?\[data-memory-pressure='critical'\]\s+\.ph-dock-bar::before\s*\{[^}]*backdrop-filter:\s*none/s,
    );
    expect(chromeCss.indexOf("html[data-host-platform] .bf-phone-shell[data-memory-pressure='critical']")).toBeGreaterThan(
      chromeCss.indexOf("html[data-host-platform='android'] .ph-dock-bar::before"),
    );
    // Zero hardcoded #hex in compact_chrome.css
    const chromeNoComments = chromeCss.replace(/\/\*[\s\S]*?\*\//g, '');
    expect(chromeNoComments).not.toMatch(/#[0-9a-f]{3,8}\b/i);
    // Zero backdrop-filter outside .ph-dock-bar::before
    const strippedNonDock = chromeNoComments
      .replace(/@supports\s+not\s*\([^{]*backdrop-filter[^{]*\)\s*\{\s*\.ph-dock-bar::before\s*\{[^}]*\}\s*\}/gi, '')
      .replace(/[^{}@;]*\.ph-dock-bar::before\s*\{[^}]*\}/g, '');
    expect(strippedNonDock).not.toMatch(/backdrop-filter\s*:/i);
    expect(shellCss.replace(/\/\*[\s\S]*?\*\//g, '')).not.toMatch(/backdrop-filter\s*:/i);
    expect(drawerCss.replace(/\/\*[\s\S]*?\*\//g, '')).not.toMatch(/backdrop-filter\s*:/i);

    // Light & Dark Liquid Glass + Portal tokens present in tokens.css
    for (const tok of [
      '--ph-dock-glass-bg',
      '--ph-dock-glass-sheen',
      '--ph-dock-glass-fallback-bg',
      '--ph-dock-glass-border',
      '--ph-dock-glass-outer-ring',
      '--ph-dock-glass-specular',
      '--ph-dock-glass-shadow',
      '--ph-dock-active-pill-bg',
      '--ph-portal-hole',
      '--ph-portal-rim',
    ]) {
      const matches = tokensCss.match(new RegExp(`${tok}:`, 'g')) ?? [];
      expect(matches.length).toBeGreaterThanOrEqual(2);
    }
  });
});

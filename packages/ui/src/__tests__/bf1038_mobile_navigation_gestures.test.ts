import { readFileSync } from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import CompactBottomDock from '../shells/compact/CompactBottomDock.svelte';
import CompactDeviceDetailSheet from '../shells/compact/CompactDeviceDetailSheet.svelte';
import CompactLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import CompactWorkbenchOverlay from '../shells/compact/CompactWorkbenchOverlay.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import type { ClusterNode } from '../bindings/cluster.svelte';

const REPO_ROOT = path.resolve(process.cwd(), '../..');

function readRepo(rel: string): string {
  return readFileSync(path.join(REPO_ROOT, rel), 'utf8');
}

function makeTouchInit(x: number, y: number): { touches: Array<{ clientX: number; clientY: number }> } {
  return { touches: [{ clientX: x, clientY: y }] };
}

function makeNode(): ClusterNode {
  return {
    deviceId: 'dev_mac_mini',
    name: 'mrzdeMac-Mini',
    role: 'primary',
    isPrimary: true,
    online: true,
    rttMs: 4,
    osLabel: 'macOS',
    canRunBot: true,
    remoteControlAllowed: true,
  } as unknown as ClusterNode;
}

describe('BF-1038 Mobile Navigation Gestures & BF-1041 iOS Preview Sheet Clip', () => {
  const haptics: string[] = [];

  beforeEach(() => {
    haptics.length = 0;
    routerStore.activePane = 'home';
    routerStore.convId = 0;
    routerStore.projId = 0;
    routerStore.selectedBotId = 0;
    routerStore.settingsOpen = false;
    routerStore.workbenchTab = 'dynamic';
    (window as unknown as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      triggerHaptic: vi.fn(async (kind: string) => {
        haptics.push(kind);
        return { ok: true };
      }),
    };
  });

  afterEach(() => {
    cleanup();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    delete (window as unknown as { __bfHandleSystemBack?: unknown }).__bfHandleSystemBack;
    vi.restoreAllMocks();
  });

  it('BF-1038(a): CompactDeviceDetailSheet drag-down > 72px shows feedback & closes; <= 72px snaps back; scrolled body cancels', async () => {
    const onClose = vi.fn();
    render(CompactDeviceDetailSheet, {
      props: {
        node: makeNode(),
        botCount: 4,
        onClose,
        onOpenRemoteDesk: vi.fn(),
        onRequestSetPrimary: vi.fn(),
      },
    });

    const sheet = screen.getByTestId('phone-device-detail-sheet').querySelector('.ph-dev-detail') as HTMLElement;
    const handle = screen.getByTestId('phone-device-detail-drag-handle');

    // Short drag (40px <= 72px) shows feedback then snaps back without closing
    await fireEvent.touchStart(handle, makeTouchInit(180, 200));
    await fireEvent.touchMove(handle, makeTouchInit(180, 240));
    expect(sheet.getAttribute('data-drag-y')).toBe('40');
    expect(sheet.style.transform).toBe('translateY(40px)');
    await fireEvent.touchEnd(handle);
    expect(sheet.getAttribute('data-drag-y')).toBeNull();
    expect(onClose).not.toHaveBeenCalled();

    // Scrolled inner sheet (> 0) cancels drag cleanly
    Object.defineProperty(sheet, 'scrollTop', { value: 24, configurable: true, writable: true });
    await fireEvent.touchStart(handle, makeTouchInit(180, 200));
    await fireEvent.touchMove(handle, makeTouchInit(180, 320));
    await fireEvent.touchEnd(handle);
    expect(onClose).not.toHaveBeenCalled();

    // Unscrolled drag > 72px dismisses sheet with haptic feedback
    sheet.scrollTop = 0;
    await fireEvent.touchStart(handle, makeTouchInit(180, 200));
    await fireEvent.touchMove(handle, makeTouchInit(180, 296));
    expect(sheet.getAttribute('data-drag-y')).toBe('96');
    await fireEvent.touchEnd(handle);
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(haptics).toContain('light');
  });

  it('BF-1038(b): CompactWorkbenchOverlay pull-up from grabber dismisses; respects inner scroll & fullscreen preview', async () => {
    const onClose = vi.fn();
    vi.spyOn(workspaceStore, 'getBot').mockReturnValue(undefined);
    const { rerender } = render(CompactWorkbenchOverlay, {
      props: { open: true, botId: 0, projId: 1, onClose },
    });
    await tick();

    const overlay = screen.getByTestId('phone-bot-space-overlay');
    const grabber = screen.getByTestId('phone-bot-space-drag-handle');

    // Drag up inside a scrollable child with remaining scroll does NOT dismiss
    const scroller = document.createElement('div');
    Object.defineProperty(scroller, 'scrollHeight', { value: 800, configurable: true });
    Object.defineProperty(scroller, 'clientHeight', { value: 300, configurable: true });
    Object.defineProperty(scroller, 'scrollTop', { value: 10, configurable: true, writable: true });
    overlay.querySelector('.ph-bs-body')?.appendChild(scroller);
    await fireEvent.touchStart(scroller, makeTouchInit(160, 420));
    await fireEvent.touchMove(scroller, makeTouchInit(160, 300));
    await fireEvent.touchEnd(scroller);
    expect(onClose).not.toHaveBeenCalled();

    // Fullscreen media preview mode suppresses pull-up dismiss
    routerStore.workbenchTab = 'preview';
    await tick();
    await fireEvent.touchStart(overlay, makeTouchInit(160, 420));
    await fireEvent.touchMove(overlay, makeTouchInit(160, 260));
    await fireEvent.touchEnd(overlay);
    expect(onClose).not.toHaveBeenCalled();

    // Back to drop_sheet mode: drag up > 72px on grabber shows negative translateY and dismisses
    routerStore.workbenchTab = 'dynamic';
    await rerender({ open: true, botId: 0, projId: 1, onClose });
    await tick();
    const grabber2 = screen.getByTestId('phone-bot-space-drag-handle');
    await fireEvent.touchStart(grabber2, makeTouchInit(160, 500));
    await fireEvent.touchMove(grabber2, makeTouchInit(160, 400));
    expect(overlay.getAttribute('data-drag-y')).toBe('-100');
    expect(overlay.style.transform).toBe('translateY(-100px)');
    await fireEvent.touchEnd(grabber2);
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(haptics).toContain('light');
  });

  it('BF-1038(c): CompactLeftDrawer swipe-left < -64px closes with drag feedback; vertical scroll & short drag do not close', async () => {
    const onClose = vi.fn();
    render(CompactLeftDrawer, {
      props: { open: true, onClose, onOpenSubpage: vi.fn(), onOpenPair: vi.fn() },
    });
    await tick();

    const drawer = screen.getByTestId('phone-left-drawer');

    // Vertical-dominant gesture preserves drawer scroll
    await fireEvent.touchStart(drawer, makeTouchInit(200, 300));
    await fireEvent.touchMove(drawer, makeTouchInit(170, 180));
    await fireEvent.touchEnd(drawer);
    expect(onClose).not.toHaveBeenCalled();

    // Short horizontal drag (-40px) snaps back
    await fireEvent.touchStart(drawer, makeTouchInit(200, 300));
    await fireEvent.touchMove(drawer, makeTouchInit(160, 304));
    expect(drawer.getAttribute('data-drag-x')).toBe('-40');
    await fireEvent.touchEnd(drawer);
    expect(drawer.getAttribute('data-drag-x')).toBeNull();
    expect(onClose).not.toHaveBeenCalled();

    // Swipe left (-90px, |dx| > |dy| * 1.2) closes drawer
    await fireEvent.touchStart(drawer, makeTouchInit(240, 300));
    await fireEvent.touchMove(drawer, makeTouchInit(150, 310));
    expect(drawer.getAttribute('data-drag-x')).toBe('-90');
    expect(drawer.style.transform).toBe('translateX(-90px)');
    await fireEvent.touchEnd(drawer);
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(haptics).toContain('light');
  });

  it('BF-1038(d): CompactBottomDock & CompactShell active-tab retap scrolls active .ph-scroll to top + selection haptic', async () => {
    const onSelectTab = vi.fn();
    const onRetapTab = vi.fn();
    const { unmount } = render(CompactBottomDock, {
      props: {
        activeTab: 'library',
        onSelectTab,
        onRetapTab,
        onSwipeProject: vi.fn(),
      },
    });

    // Tapping inactive tab selects it
    await fireEvent.click(screen.getByTestId('phone-nav-devices'));
    expect(onSelectTab).toHaveBeenCalledWith('devices');
    expect(onRetapTab).not.toHaveBeenCalled();

    // Re-tapping already-active tab emits onRetapTab + selection haptic
    haptics.length = 0;
    await fireEvent.click(screen.getByTestId('phone-nav-library'));
    expect(onRetapTab).toHaveBeenCalledWith('library');
    expect(haptics).toContain('selection');
    unmount();

    // End-to-end in CompactShell: active tab scroll container scrolls smoothly back to top
    render(CompactShell, { props: { initialTab: 'devices' } });
    await tick();
    const scrollEl = screen.getByTestId('phone-devices-tab');
    const scrollToSpy = vi.fn();
    scrollEl.scrollTo = scrollToSpy;
    scrollEl.scrollTop = 340;
    haptics.length = 0;

    await fireEvent.click(screen.getByTestId('phone-nav-devices'));
    expect(scrollToSpy).toHaveBeenCalledWith({ top: 0, behavior: 'smooth' });
    expect(haptics).toContain('selection');
  });

  it('BF-1038(e): iOS TabletWebViewKeyboardThemeExt left-edge back yields to Lightbox & horizontal scrollers', () => {
    const swift = readRepo('clients/mobile_shells/ios/TabletWebViewKeyboardThemeExt.swift');
    expect(swift).toContain('buildLeftEdgeConflictProbeScript');
    expect(swift).toContain('local-media-gallery');
    expect(swift).toContain('.bf-lb');
    expect(swift).toContain('overflowX');
    expect(swift).toContain('scrollWidth>el.clientWidth+4');

    const fnStart = swift.indexOf('internal static func buildLeftEdgeConflictProbeScript');
    const fnEnd = swift.indexOf('\n  }', fnStart);
    expect(fnStart).toBeGreaterThan(-1);
    expect(fnEnd).toBeGreaterThan(fnStart);
    const fnBody = swift.slice(fnStart, fnEnd);
    const probeJs = fnBody
      .split('\n')
      .filter((l) => l.trim().startsWith('return "') || l.trim().startsWith('"'))
      .map((l) => l.trim().replace(/^return\s+/, '').replace(/\s*\+\s*$/, '').replace(/^"|"$/g, ''))
      .join('')
      .replace(/\\"/g, '"')
      .replace(/\\\(sx\)/g, '8')
      .replace(/\\\(sy\)/g, '200');

    const origElemFromPoint = document.elementFromPoint;
    try {
      // 1) Normal page: conflict probe returns false -> allows edge-back
      const normalDiv = document.createElement('div');
      document.body.appendChild(normalDiv);
      document.elementFromPoint = vi.fn(() => normalDiv);
      expect(window.eval(probeJs)).toBe(false);

      // 2) Lightbox open: conflict probe returns true -> yields cleanly
      const lb = document.createElement('div');
      lb.setAttribute('data-testid', 'local-media-gallery');
      lb.getBoundingClientRect = () => ({ width: 390, height: 844, top: 0, left: 0, right: 390, bottom: 844, x: 0, y: 0, toJSON: () => ({}) });
      document.body.appendChild(lb);
      expect(window.eval(probeJs)).toBe(true);
      lb.remove();

      // 3) Touch starts inside overflow-x horizontal carousel/scroller: conflict probe returns true -> yields cleanly
      const carousel = document.createElement('div');
      carousel.style.overflowX = 'auto';
      Object.defineProperty(carousel, 'scrollWidth', { value: 900, configurable: true });
      Object.defineProperty(carousel, 'clientWidth', { value: 360, configurable: true });
      const slide = document.createElement('div');
      carousel.appendChild(slide);
      document.body.appendChild(carousel);
      document.elementFromPoint = vi.fn(() => slide);
      expect(window.eval(probeJs)).toBe(true);
      carousel.remove();
      normalDiv.remove();
    } finally {
      document.elementFromPoint = origElemFromPoint;
    }
  });

  it('BF-1041: MobilePreviewWebViewController adds top breathing inset on sheet/split while preserving Z2 nonPersistent isolation', () => {
    const swift = readRepo('clients/mobile_shells/ios/Bridges/MobilePreviewWebViewController.swift');
    expect(swift).toContain('let sheetTopInset: CGFloat = (presentationMode == .modal) ? 0 : 12');
    expect(swift).toContain('navBar.topAnchor.constraint(equalTo: view.safeAreaLayoutGuide.topAnchor, constant: sheetTopInset)');
    expect(swift).toContain('headerContainer.backgroundColor = .systemBackground');
    expect(swift).toContain('navAppearance.configureWithOpaqueBackground()');
    // Z2 isolation preserved 100%
    expect(swift).toContain('config.websiteDataStore = .nonPersistent()');
    expect(swift).toContain('config.userContentController = WKUserContentController()');
    expect(swift).toContain('guard scheme == "http" || scheme == "https"');
  });
});

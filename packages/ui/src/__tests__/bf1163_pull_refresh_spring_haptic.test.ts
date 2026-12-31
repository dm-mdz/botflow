// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import PullRefreshIndicator from '../components/common/PullRefreshIndicator.svelte';
import {
  attachTouchPullRefresh,
  computeTouchPullMetrics,
  PULL_THRESHOLD_PX,
  type PullRefreshPhase,
} from '../components/common/touch_pull_refresh';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

function makeTouchEvent(
  type: 'touchstart' | 'touchmove' | 'touchend' | 'touchcancel',
  clientX: number,
  clientY: number,
): Event {
  const ev = new Event(type, { bubbles: true, cancelable: true });
  const list = type === 'touchend' || type === 'touchcancel' ? [] : [{ identifier: 0, clientX, clientY }];
  Object.defineProperty(ev, 'touches', { value: list, configurable: true });
  Object.defineProperty(ev, 'changedTouches', { value: [{ identifier: 0, clientX, clientY }], configurable: true });
  return ev;
}

describe('P1 BF-1163: Single-Haptic iOS UIScrollView Rubber-Band Spring Pull-to-Refresh', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
  });

  afterEach(() => {
    cleanup();
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('(a) fires STRICTLY ONE crisp light haptic across full pull->arm->release->complete lifecycle (0 release/complete/onRefresh duplicates in CompactMasterStage)', async () => {
    const haptics: string[] = [];
    mockHostBridge({
      apiBaseUrl: 'http://127.0.0.1:41688',
      hostPlatform: 'ios',
      isControlOnly: true,
      triggerHaptic: vi.fn(async (style: string) => {
        haptics.push(style);
        return { ok: true };
      }),
    });
    mockRpcTransport(async () => ({
      ok: true,
      result: { projects: [], groups: [], roles: [], bots: [], presences: [] },
    }));

    // 1) Direct touch_pull_refresh lifecycle
    const el = document.createElement('div');
    document.body.appendChild(el);
    let resolveRefresh!: () => void;
    const phases: PullRefreshPhase[] = [];
    const detach = attachTouchPullRefresh(el, {
      enabled: () => true,
      onRefresh: () => new Promise<void>((r) => { resolveRefresh = r; }),
      onStateChange: (phase) => phases.push(phase),
    });

    el.dispatchEvent(makeTouchEvent('touchstart', 100, 80));
    el.dispatchEvent(makeTouchEvent('touchmove', 100, 140)); // dy=60 -> pulling (0 haptics)
    expect(haptics).toEqual([]);
    el.dispatchEvent(makeTouchEvent('touchmove', 100, 240)); // dy=160 -> armed (1 crisp 'light' haptic)
    el.dispatchEvent(makeTouchEvent('touchmove', 100, 320)); // deeper pull (still 1)
    expect(haptics).toEqual(['light']);
    el.dispatchEvent(makeTouchEvent('touchend', 100, 320)); // release -> refreshing (0 extra haptic)
    expect(haptics).toEqual(['light']);
    await tick();
    resolveRefresh();
    await waitFor(() => expect(phases[phases.length - 1]).toBe('idle'));
    expect(haptics).toEqual(['light']);
    detach();
    el.remove();

    // 2) End-to-end wired inside CompactMasterStage (0 duplicate medium haptic in refreshMaster!)
    haptics.length = 0;
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'BotFlow', work_dir: '/repo', manager_bot_id: 10 })];
    workspaceStore.bots = [normalizeBot({ id: 10, proj_id: 1, name: 'Director', vendor: 'agy', is_manager: true })];

    const view = render(CompactMasterStage, {
      activeProjId: 1,
      onSelectProject: vi.fn(),
      onOpenChat: vi.fn(),
      onOpenBotSpace: vi.fn(),
    });
    const scrollEl = screen.getByTestId('phone-master-stage');
    const indicator = screen.getByTestId('phone-master-ptr');

    scrollEl.dispatchEvent(makeTouchEvent('touchstart', 120, 100));
    scrollEl.dispatchEvent(makeTouchEvent('touchmove', 120, 280)); // dy=180 -> armed
    await tick();
    expect(indicator.getAttribute('data-phase')).toBe('armed');
    expect(haptics).toEqual(['light']);

    scrollEl.dispatchEvent(makeTouchEvent('touchend', 120, 280));
    await waitFor(() => expect(indicator.getAttribute('data-phase')).toBe('idle'));
    expect(haptics).toEqual(['light']);
    view.unmount();
  });

  it('(b) computes authentic iOS nonlinear rubber-band damping (pulling at dy=60, armed at dy=160, strictly decreasing marginal slope, 0 hard-wall clip at 88px)', () => {
    expect(computeTouchPullMetrics(0)).toEqual({ pullPx: 0, phase: 'idle' });
    expect(computeTouchPullMetrics(8)).toEqual({ pullPx: 0, phase: 'idle' });

    const at60 = computeTouchPullMetrics(60);
    expect(at60.phase).toBe('pulling');
    expect(at60.pullPx).toBeGreaterThanOrEqual(25);
    expect(at60.pullPx).toBeLessThan(PULL_THRESHOLD_PX);

    const at160 = computeTouchPullMetrics(160);
    expect(at160.phase).toBe('armed');
    expect(at160.pullPx).toBeGreaterThanOrEqual(PULL_THRESHOLD_PX);

    const f100 = computeTouchPullMetrics(100).pullPx;
    const f200 = computeTouchPullMetrics(200).pullPx;
    const f300 = computeTouchPullMetrics(300).pullPx;
    const f500 = computeTouchPullMetrics(500).pullPx;

    // Strictly monotonic yet strictly decreasing marginal slope (true asymptotic rubber-band)
    expect(f200).toBeGreaterThan(f100);
    expect(f300).toBeGreaterThan(f200);
    expect(f500).toBeGreaterThan(f300);
    expect(f300 - f200).toBeLessThan(f200 - f100);
    // Smoothly exceeds legacy 88px hard-wall clip on deep drags while asymptoting < 145px
    expect(f500).toBeGreaterThan(88);
    expect(f500).toBeLessThan(145);
  });

  it('(c) PullRefreshIndicator uses GPU translate3d/scale magnetic spring curves with zero drag lag & clean 0px idle collapse (0 idle animations)', async () => {
    const view = render(PullRefreshIndicator, {
      props: { phase: 'pulling', pullPx: 28, testId: 'bf1163-ptr' },
    });
    const wrap = screen.getByTestId('bf1163-ptr');
    const pill = wrap.querySelector('.bf-ptr-pill') as HTMLElement;
    expect(pill).toBeTruthy();
    expect(pill.style.transform).toMatch(/translate3d\(0(px)?,\s*-?\d+(\.\d+)?px,\s*0(px)?\)/);
    expect(pill.style.transform).toContain('scale(');
    expect(Number(pill.style.opacity)).toBeGreaterThan(0);

    // Armed triggers magnetic scale(1.04) pop
    await view.rerender({ phase: 'armed', pullPx: 60, testId: 'bf1163-ptr' });
    await tick();
    expect(wrap.classList.contains('is-armed')).toBe(true);
    expect(pill.style.transform).toMatch(/translate3d\(0(px)?,\s*0(px)?,\s*0(px)?\)\s*scale\(1\.04\)/);
    expect(pill.style.opacity).toBe('1');

    // Refreshing settles cleanly to scale(1) with spinner active
    await view.rerender({ phase: 'refreshing', pullPx: 36, testId: 'bf1163-ptr' });
    await tick();
    expect(wrap.classList.contains('is-refreshing')).toBe(true);
    expect(pill.style.transform).toMatch(/translate3d\(0(px)?,\s*0(px)?,\s*0(px)?\)\s*scale\(1\)/);
    expect(wrap.querySelector('.bf-ptr-ico.is-spin')).toBeTruthy();

    // Idle collapses smoothly to height:0px with 0 spinner / 0 idle animations
    await view.rerender({ phase: 'idle', pullPx: 0, testId: 'bf1163-ptr' });
    await tick();
    expect(wrap.style.height).toBe('0px');
    expect(wrap.querySelector('.bf-ptr-pill')).toBeNull();
    expect(wrap.querySelector('.is-spin')).toBeNull();
    view.unmount();

    // Verify magnetic spring cubic-bezier & 0-lag active drag CSS
    const src = fs.readFileSync(
      path.resolve(__dirname, '../components/common/PullRefreshIndicator.svelte'),
      'utf-8',
    );
    expect(src).toContain('cubic-bezier(0.34, 1.32, 0.64, 1)');
    expect(src).toContain('cubic-bezier(0.22, 1, 0.36, 1)');
    expect(src).toContain('.bf-ptr-wrap.is-active:not(.is-refreshing)');
  });
});

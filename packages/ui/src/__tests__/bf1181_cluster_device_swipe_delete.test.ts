// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import ClusterPrimaryDevicesCard from '../components/settings/settings/ClusterPrimaryDevicesCard.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function makeNode(over: Partial<ClusterNode> & { deviceId: string; name: string }): ClusterNode {
  return {
    online: false,
    isPrimary: false,
    isLocal: false,
    platform: 'macOS',
    osLabel: 'macOS',
    deviceFormFactor: 'desktop',
    roleTier: ROLE_TIER.WORKSTATION,
    rttMs: 0,
    remoteControlAllowed: true,
    botCap: 'harness_ready',
    harnessCaps: {},
    addrLan: '192.168.50.10',
    ...over,
  };
}

function dispatchTouch(el: HTMLElement, type: 'touchstart' | 'touchmove' | 'touchend' | 'touchcancel', clientX?: number, clientY?: number): void {
  const ev = new Event(type, { bubbles: true, cancelable: true }) as TouchEvent;
  Object.defineProperty(ev, 'touches', {
    configurable: true,
    value: clientX !== undefined && clientY !== undefined ? [{ clientX, clientY }] : [],
  });
  el.dispatchEvent(ev);
}

describe('P1 BF-1181 (#1516): ClusterPrimaryDevicesCard click-slide & touch swipe-left delete', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    clusterStore.status = {
      ...clusterStore.status,
      primaryDeviceId: 'dev_pri',
      localDeviceId: 'dev_local',
    };
    clusterStore.lastSwitchError = null;
    clusterStore.lastSwitchNotice = null;
    clusterStore.switchingDeviceId = null;
    clusterStore.pendingHandoverTargetId = null;
    clusterStore.nodes = [
      makeNode({ deviceId: 'dev_pri', name: 'MacMini-Primary', online: true, isPrimary: true }),
      makeNode({ deviceId: 'dev_local', name: 'Local-Offline', online: false, isLocal: true }),
      makeNode({ deviceId: 'dev_online_peer', name: 'Win11-Online', online: true }),
      makeNode({ deviceId: 'dev_ghost_1', name: 'Old-MacBook-1', online: false, addrLan: '192.168.50.81' }),
      makeNode({ deviceId: 'dev_ghost_2', name: 'Old-MacBook-2', online: false, addrLan: '192.168.50.82' }),
    ];
    vi.spyOn(clusterStore, 'refreshCluster').mockResolvedValue(undefined);
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('renders delete slot ONLY on removable rows (offline && !primary && !local); online/primary/local rows are NOT swipeable/deletable', async () => {
    render(ClusterPrimaryDevicesCard);
    await tick();

    // Non-removable rows: primary, local (even if offline!), and online peer
    for (const protectedId of ['dev_pri', 'dev_local', 'dev_online_peer']) {
      expect(screen.getByTestId(`settings-cluster-node-${protectedId}`).getAttribute('data-removable')).toBe('false');
      expect(screen.queryByTestId(`settings-cluster-delete-btn-${protectedId}`)).toBeNull();
      expect(screen.queryByTestId(`settings-cluster-swipe-${protectedId}`)).toBeNull();
    }

    // Removable rows: offline non-primary non-local ghosts
    for (const ghostId of ['dev_ghost_1', 'dev_ghost_2']) {
      const row = screen.getByTestId(`settings-cluster-node-${ghostId}`);
      expect(row.getAttribute('data-removable')).toBe('true');
      expect(row.getAttribute('data-swipe-open')).toBe('false');
      expect(screen.getByTestId(`settings-cluster-delete-btn-${ghostId}`)).toBeTruthy();
    }
  });

  it('supports click-slide toggle, max-1-row open exclusivity, outside-click & Escape dismiss, and keyboard Enter/Space toggle', async () => {
    render(ClusterPrimaryDevicesCard);
    await tick();

    const row1 = screen.getByTestId('settings-cluster-node-dev_ghost_1');
    const row2 = screen.getByTestId('settings-cluster-node-dev_ghost_2');

    // Click row 1 -> slides open (-76px)
    await fireEvent.click(row1);
    await tick();
    expect(row1.getAttribute('data-swipe-open')).toBe('true');
    expect(row1.getAttribute('style')).toMatch(/translate3d\(-76px,\s*0(?:px)?,\s*0(?:px)?\)/);
    expect(row2.getAttribute('data-swipe-open')).toBe('false');

    // Click row 2 -> opens row 2 AND closes row 1 (max 1 open!)
    await fireEvent.click(row2);
    await tick();
    expect(row1.getAttribute('data-swipe-open')).toBe('false');
    expect(row2.getAttribute('data-swipe-open')).toBe('true');

    // Escape closes open row
    await fireEvent.keyDown(window, { key: 'Escape' });
    await tick();
    expect(row2.getAttribute('data-swipe-open')).toBe('false');

    // Keyboard Enter opens row 1, outside pointerdown closes it
    await fireEvent.keyDown(row1, { key: 'Enter' });
    await tick();
    expect(row1.getAttribute('data-swipe-open')).toBe('true');
    window.dispatchEvent(new Event('pointerdown', { bubbles: true }));
    await tick();
    expect(row1.getAttribute('data-swipe-open')).toBe('false');
  });

  it('supports touch swipe-left to reveal & swipe-right to close while NEVER locking on vertical scroll', async () => {
    render(ClusterPrimaryDevicesCard);
    await tick();

    const row1 = screen.getByTestId('settings-cluster-node-dev_ghost_1');

    // Vertical scroll (|dy| > |dx|) must NOT open delete drawer
    dispatchTouch(row1, 'touchstart', 200, 300);
    dispatchTouch(row1, 'touchmove', 194, 340);
    dispatchTouch(row1, 'touchend');
    await tick();
    expect(row1.getAttribute('data-swipe-open')).toBe('false');

    // Horizontal swipe-left (dx = -60, |dx| > |dy| && > 8) opens delete slot
    dispatchTouch(row1, 'touchstart', 260, 300);
    dispatchTouch(row1, 'touchmove', 200, 304);
    await tick();
    expect(row1.classList.contains('is-dragging')).toBe(true);
    dispatchTouch(row1, 'touchend');
    await tick();
    expect(row1.getAttribute('data-swipe-open')).toBe('true');
    expect(row1.getAttribute('style')).toMatch(/translate3d\(-76px,\s*0(?:px)?,\s*0(?:px)?\)/);

    // Trailing synthetic click right after swipe-left must NOT immediately toggle it shut
    await fireEvent.click(row1);
    await tick();
    expect(row1.getAttribute('data-swipe-open')).toBe('true');

    // Horizontal swipe-right (dx = +48) closes delete slot cleanly
    dispatchTouch(row1, 'touchstart', 180, 300);
    dispatchTouch(row1, 'touchmove', 228, 302);
    dispatchTouch(row1, 'touchend');
    await tick();
    expect(row1.getAttribute('data-swipe-open')).toBe('false');
  });

  it('invokes dev.node.update(action=remove) + clusterStore.refreshCluster() on delete and surfaces localized error on failure', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    const removedIds = new Set<string>();
    let shouldFail = false;
    mockRpcTransport(async (req) => {
      const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
      rpcCalls.push({ method: req.method, params: parsed.params ?? {} });
      if (req.method === 'dev.node.update') {
        if (shouldFail) {
          return { ok: false, error: { code: -100001, name: 'DM_ERR', message: '节点仍被绑定，无法移除' } };
        }
        if (typeof parsed.params?.device_id === 'string') removedIds.add(parsed.params.device_id);
        return { ok: true, result: { ok: true, removed: true, device_id: parsed.params?.device_id } };
      }
      return { ok: true, result: {} };
    });

    const refreshSpy = vi.spyOn(clusterStore, 'refreshCluster').mockImplementation(async () => {
      clusterStore.nodes = clusterStore.nodes.filter((n) => !removedIds.has(n.deviceId));
    });

    render(ClusterPrimaryDevicesCard);
    await tick();
    refreshSpy.mockClear();

    // 1) Happy path: click-slide row 1 -> click Delete -> RPC + refreshCluster + success notice
    await fireEvent.click(screen.getByTestId('settings-cluster-node-dev_ghost_1'));
    await tick();
    await fireEvent.click(screen.getByTestId('settings-cluster-delete-btn-dev_ghost_1'));

    await waitFor(() => {
      expect(rpcCalls.some((c) => c.method === 'dev.node.update' && c.params.device_id === 'dev_ghost_1' && c.params.action === 'remove')).toBe(true);
      expect(refreshSpy).toHaveBeenCalledTimes(1);
    });
    const noticeEl = await screen.findByTestId('settings-cluster-remove-notice');
    expect(noticeEl.textContent).toContain('Old-MacBook-1');
    expect(screen.queryByTestId('settings-cluster-node-dev_ghost_1')).toBeNull();

    // 2) Failure path: RPC error surfaces role="alert" data-testid="settings-cluster-remove-err" (never silently swallowed)
    shouldFail = true;
    await fireEvent.click(screen.getByTestId('settings-cluster-node-dev_ghost_2'));
    await tick();
    await fireEvent.click(screen.getByTestId('settings-cluster-delete-btn-dev_ghost_2'));

    const errEl = await screen.findByTestId('settings-cluster-remove-err');
    expect(errEl.getAttribute('role')).toBe('alert');
    expect(errEl.textContent).toContain('节点仍被绑定，无法移除');
  });

  it('CSS hygiene guard: zero hardcoded hex/rgba colors and zero backdrop-filter: blur in ClusterPrimaryDevicesCard.svelte', () => {
    const src = fs.readFileSync(
      path.resolve(__dirname, '../components/settings/settings/ClusterPrimaryDevicesCard.svelte'),
      'utf8',
    );
    const styleMatch = src.match(/<style[^>]*>([\s\S]*?)<\/style>/);
    expect(styleMatch).toBeTruthy();
    const css = styleMatch![1]!;
    expect(css).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);
    expect(css).not.toMatch(/rgba?\(/i);
    expect(css).not.toMatch(/backdrop-filter\s*:\s*blur/i);
    expect(css).toContain('touch-action: pan-y');
    expect(css).toContain('var(--color-danger)');
    expect(css).toContain('var(--color-text-inverse)');
  });
});

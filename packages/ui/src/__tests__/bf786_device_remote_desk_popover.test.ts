import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import type { ClusterNode } from '../bindings/cluster.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { DeviceRemoteDeskPopover, DeviceSquareCard } from '../components/workbench';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

function makeNode(overrides: Partial<ClusterNode> = {}): ClusterNode {
  return {
    deviceId: 'dev-workpc',
    name: 'workpc-win11',
    osLabel: 'windows',
    deviceFormFactor: 'desktop',
    roleTier: ROLE_TIER.WORKSTATION,
    online: true,
    rttMs: 4,
    isLocal: false,
    isPrimary: false,
    remoteControlAllowed: true,
    canRunBot: true,
    addrLan: '192.168.50.9',
    harnessCaps: {},
    ...overrides,
  };
}

function decodeParams(bodyBytes: Uint8Array): Record<string, unknown> {
  if (!bodyBytes.byteLength) return {};
  const parsed = JSON.parse(new TextDecoder().decode(bodyBytes)) as {
    params?: Record<string, unknown>;
  };
  return parsed.params ?? {};
}

async function readText(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

describe('BF-786: Per-device "..." minimal Afar/Remote-Desk popover (6412/6438/6439/6437)', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    remoteDeskStore.reset();
    mockHostBridge(null);
  });

  afterEach(() => {
    cleanup();
    remoteDeskStore.reset();
    mockHostBridge(null);
    vi.restoreAllMocks();
  });

  it('Desktop DeviceSquareCard opens popover via linear-SVG "..." btn and wires 6412/6438/6439/6437 payloads 1:1', async () => {
    const calls: Array<{ method: string; linkId: number; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      calls.push({ method: req.method, linkId: req.linkId, params });
      if (req.method === 'dev.remote.status') {
        return {
          ok: true,
          result: {
            ok: true,
            host_device_id: 'dev-workpc',
            allow_desktop_takeover: true,
            sidecar_available: true,
            sidecar_state: 'running',
            displays: [
              { display_id: 1, name: 'Primary 4K', width: 3840, height: 2160, is_primary: true },
              { display_id: 2, name: 'Side Monitor', width: 1920, height: 1080, is_primary: false },
            ],
            active_session: {
              session_id: 'sess-hex-786',
              state: 'streaming',
              viewer_device_id: 'dev-mac-viewer',
              viewer_name: 'Mac Mini',
              input_mode: 'shared_yield',
              display_id: 1,
              width: 1920,
              height: 1080,
              fps: 30,
              audio_down: true,
              audio_up: false,
            },
          },
        };
      }
      if (req.method === 'dev.remote_control.policy') {
        const action = String(params.action ?? 'get');
        if (action === 'set') {
          return {
            ok: true,
            result: {
              allow_desktop_takeover: Boolean(params.allow_desktop_takeover),
              active_sessions: 1,
              disconnected: 0,
            },
          };
        }
        return {
          ok: true,
          result: { allow_desktop_takeover: true, active_sessions: 1, disconnected: 0 },
        };
      }
      if (req.method === 'dev.remote.display.set') {
        return {
          ok: true,
          result: {
            ok: true,
            session_id: params.session_id,
            display_id: params.display_id,
            width: params.max_width,
            height: params.max_height,
            fps: params.fps,
            chroma444: false,
            no_cursor: Boolean(params.no_cursor),
            revision: 2,
          },
        };
      }
      if (req.method === 'dev.remote.input.policy') {
        return {
          ok: true,
          result: {
            ok: true,
            session_id: params.session_id,
            input_mode: params.input_mode,
            audio_down: Boolean(params.audio_down),
            audio_up: Boolean(params.audio_up),
          },
        };
      }
      if (req.method === 'dev.remote.session.close') {
        return {
          ok: true,
          result: { ok: true, closed: true, session_id: 'sess-hex-786', duration_ms: 4200 },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const node = makeNode();
    render(DeviceSquareCard, {
      props: {
        node,
        managed: true,
        isCurrent: false,
        onToggleManaged: vi.fn(),
        onConnect: vi.fn(),
      },
    });

    const moreBtn = screen.getByTestId('desktop-device-more-dev-workpc');
    expect(moreBtn.querySelector('svg[data-icon="more-horizontal"]')).toBeTruthy();

    await fireEvent.click(moreBtn);
    await waitFor(() => {
      expect(screen.getByTestId('device-remote-desk-popover')).toBeTruthy();
      expect((screen.getByTestId('afar-popover-display-apply') as HTMLButtonElement).disabled).toBe(false);
    });

    await fireEvent.change(screen.getByTestId('afar-popover-display-select'), { target: { value: '2' } });
    await fireEvent.change(screen.getByTestId('afar-popover-resolution-select'), { target: { value: '2560x1440' } });
    await fireEvent.change(screen.getByTestId('afar-popover-fps-select'), { target: { value: '60' } });
    await fireEvent.click(screen.getByTestId('afar-popover-nocursor-chk'));
    await fireEvent.click(screen.getByTestId('afar-popover-display-apply'));

    await waitFor(() => {
      const dispCall = calls.find((c) => c.method === 'dev.remote.display.set');
      expect(dispCall?.linkId).toBe(6438);
      expect(dispCall?.params).toMatchObject({
        target_device_id: 'dev-workpc',
        session_id: 'sess-hex-786',
        display_id: 2,
        max_width: 2560,
        max_height: 1440,
        fps: 60,
        chroma444: false,
        no_cursor: true,
        force_idr: false,
      });
      expect((screen.getByTestId('afar-popover-mode-view_only') as HTMLButtonElement).disabled).toBe(false);
    });

    await fireEvent.click(screen.getByTestId('afar-popover-mode-view_only'));
    await waitFor(() => {
      const inpCall = calls.find((c) => c.method === 'dev.remote.input.policy');
      expect(inpCall?.linkId).toBe(6439);
      expect(inpCall?.params).toMatchObject({
        target_device_id: 'dev-workpc',
        session_id: 'sess-hex-786',
        input_mode: 'view_only',
        audio_down: true,
        audio_up: false,
        release_modifiers: true,
      });
      expect((screen.getByTestId('afar-popover-disconnect-btn') as HTMLButtonElement).disabled).toBe(false);
    });

    await fireEvent.click(screen.getByTestId('afar-popover-disconnect-btn'));
    await waitFor(() => {
      const closeCall = calls.find((c) => c.method === 'dev.remote.session.close');
      expect(closeCall?.linkId).toBe(6437);
      expect(closeCall?.params).toMatchObject({
        target_device_id: 'dev-workpc',
        session_id: 'sess-hex-786',
        viewer_device_id: 'dev-mac-viewer',
        reason: 'user_close',
      });
      expect((screen.getByTestId('afar-popover-policy-switch') as HTMLButtonElement).disabled).toBe(false);
    });

    const policySwitch = screen.getByTestId('afar-popover-policy-switch');
    expect(policySwitch.getAttribute('aria-checked')).toBe('true');
    await fireEvent.click(policySwitch);
    await waitFor(() => {
      const setCall = calls.find(
        (c) => c.method === 'dev.remote_control.policy' && c.params.action === 'set',
      );
      expect(setCall?.linkId).toBe(6412);
      expect(setCall?.params).toMatchObject({
        action: 'set',
        allow_desktop_takeover: false,
        target_device_id: 'dev-workpc',
      });
    });
  });

  it('Control-only host renders read-only 6412 pill, blocks 6412 set pre-flight, and disables 6438/6439 when idle', async () => {
    mockHostBridge({ isControlOnly: true, formFactor: 'phone' });
    const calls: Array<{ method: string; linkId: number; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      calls.push({ method: req.method, linkId: req.linkId, params });
      if (req.method === 'dev.remote.status') {
        return {
          ok: true,
          result: {
            ok: true,
            host_device_id: 'dev-mac',
            allow_desktop_takeover: true,
            sidecar_available: true,
            sidecar_state: 'stopped',
            displays: [{ display_id: 0, name: 'Built-in', width: 1920, height: 1080, is_primary: true }],
            active_session: null,
          },
        };
      }
      if (req.method === 'dev.remote_control.policy') {
        return { ok: true, result: { allow_desktop_takeover: true, active_sessions: 0, disconnected: 0 } };
      }
      return { ok: true, result: { ok: true } };
    });

    render(DeviceRemoteDeskPopover, {
      props: {
        node: makeNode({ deviceId: 'dev-mac', name: 'mrzdeMac-Mini', isPrimary: true }),
        open: true,
        onClose: vi.fn(),
      },
    });

    await waitFor(() => {
      expect(screen.getByTestId('device-remote-desk-popover')).toBeTruthy();
      expect(screen.getByTestId('afar-popover-policy-readonly')).toBeTruthy();
    });

    expect(screen.queryByTestId('afar-popover-policy-switch')).toBeNull();
    expect(screen.getByTestId('afar-popover-session-hint')).toBeTruthy();
    expect((screen.getByTestId('afar-popover-display-apply') as HTMLButtonElement).disabled).toBe(true);
    expect((screen.getByTestId('afar-popover-mode-human_exclusive') as HTMLButtonElement).disabled).toBe(true);
    expect((screen.getByTestId('afar-popover-disconnect-btn') as HTMLButtonElement).disabled).toBe(true);

    const blocked = await remoteDeskStore.setRemoteControlPolicy(false, 'dev-mac');
    expect(blocked.ok).toBe(false);
    expect(blocked.error).toBe('MOBILE_POLICY_SET_FORBIDDEN');
    expect(calls.some((c) => c.method === 'dev.remote_control.policy' && c.params.action === 'set')).toBe(false);
  });

  it('Desktop fallback disconnect calls 6412 action=disconnect_all when active_sessions > 0 without active_session metadata', async () => {
    const calls: Array<{ method: string; linkId: number; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      calls.push({ method: req.method, linkId: req.linkId, params });
      if (req.method === 'dev.remote.status') {
        return {
          ok: true,
          result: { ok: true, host_device_id: 'dev-mac', allow_desktop_takeover: true, displays: [], active_session: null },
        };
      }
      if (req.method === 'dev.remote_control.policy') {
        if (String(params.action ?? 'get') === 'disconnect_all') {
          return { ok: true, result: { allow_desktop_takeover: true, active_sessions: 0, disconnected: 2 } };
        }
        return { ok: true, result: { allow_desktop_takeover: true, active_sessions: 2, disconnected: 0 } };
      }
      return { ok: true, result: { ok: true } };
    });

    render(DeviceSquareCard, {
      props: {
        node: makeNode({ deviceId: 'dev-mac', name: 'mrzdeMac-Mini', isLocal: true }),
        managed: true,
        isCurrent: true,
        onToggleManaged: vi.fn(),
        onConnect: vi.fn(),
      },
    });

    await fireEvent.click(screen.getByTestId('desktop-device-more-dev-mac'));
    await waitFor(() => {
      expect((screen.getByTestId('afar-popover-disconnect-btn') as HTMLButtonElement).disabled).toBe(false);
    });
    await fireEvent.click(screen.getByTestId('afar-popover-disconnect-btn'));
    await waitFor(() => {
      const discCall = calls.find(
        (c) => c.method === 'dev.remote_control.policy' && c.params.action === 'disconnect_all',
      );
      expect(discCall?.linkId).toBe(6412);
      expect(discCall?.params).toMatchObject({ action: 'disconnect_all', target_device_id: 'dev-mac' });
    });
  });

  it('BF-786 R2 Case A: 6440 active_session=null clears stale local afarSessionId/displays, never fabricates activeSession', async () => {
    remoteDeskStore.state = {
      ...remoteDeskStore.state,
      transport: 'afar_hevc',
      targetDeviceId: 'dev-1',
      afarSessionId: 'stale-local-sid-999',
      inputMode: 'human_exclusive',
    };
    remoteDeskStore.displays = [
      { display_id: 9, name: 'Stale Monitor', width: 2560, height: 1440, is_primary: true },
    ];

    mockRpcTransport(async (req) => {
      if (req.method === 'dev.remote.status') {
        return {
          ok: true,
          result: {
            ok: true,
            host_device_id: 'dev-1',
            allow_desktop_takeover: true,
            sidecar_available: true,
            sidecar_state: 'stopped',
            displays: [],
            active_session: null,
          },
        };
      }
      if (req.method === 'dev.remote_control.policy') {
        return { ok: true, result: { allow_desktop_takeover: true, active_sessions: 0, disconnected: 0 } };
      }
      return { ok: true, result: { ok: true } };
    });

    const snap = await remoteDeskStore.inspectDeviceRemoteDesk('dev-1');
    expect(snap.ok).toBe(true);
    expect(snap.activeSession).toBeNull();
    expect(snap.displays).toEqual([]);
    expect(remoteDeskStore.state.afarSessionId).toBeNull();
    expect(remoteDeskStore.state.transport).toBe('idle');
    expect(remoteDeskStore.displays).toEqual([]);

    remoteDeskStore.state = {
      ...remoteDeskStore.state,
      transport: 'afar_hevc',
      targetDeviceId: 'dev-1',
      afarSessionId: 'stale-local-sid-999',
    };
    render(DeviceSquareCard, {
      props: {
        node: makeNode({ deviceId: 'dev-1', name: 'dev-1-host' }),
        managed: true,
        isCurrent: false,
        onToggleManaged: vi.fn(),
        onConnect: vi.fn(),
      },
    });
    await fireEvent.click(screen.getByTestId('desktop-device-more-dev-1'));
    await waitFor(() => {
      expect(screen.getByTestId('afar-popover-session-hint')).toBeTruthy();
      expect((screen.getByTestId('afar-popover-display-apply') as HTMLButtonElement).disabled).toBe(true);
      expect((screen.getByTestId('afar-popover-display-select') as HTMLSelectElement).disabled).toBe(true);
      expect((screen.getByTestId('afar-popover-mode-view_only') as HTMLButtonElement).disabled).toBe(true);
      expect((screen.getByTestId('afar-popover-disconnect-btn') as HTMLButtonElement).disabled).toBe(true);
      expect(remoteDeskStore.state.afarSessionId).toBeNull();
    });
  });

  it('BF-786 R2 Case B: 6440 rejection while 6412 succeeds returns activeSession=null, surfaces statusError, and disables controls', async () => {
    remoteDeskStore.state = {
      ...remoteDeskStore.state,
      transport: 'afar_hevc',
      targetDeviceId: 'dev-err',
      afarSessionId: 'stale-err-sid',
    };
    remoteDeskStore.displays = [
      { display_id: 3, name: 'Cached Monitor', width: 1920, height: 1080, is_primary: true },
    ];

    mockRpcTransport(async (req) => {
      if (req.method === 'dev.remote.status') {
        return { ok: false, error: { code: -104, name: 'DM_TIMEOUT', message: 'target status timed out' } };
      }
      if (req.method === 'dev.remote_control.policy') {
        return { ok: true, result: { allow_desktop_takeover: true, active_sessions: 0, disconnected: 0 } };
      }
      return { ok: true, result: { ok: true } };
    });

    const snap = await remoteDeskStore.inspectDeviceRemoteDesk('dev-err');
    expect(snap.ok).toBe(true);
    expect(snap.activeSession).toBeNull();
    expect(snap.displays).toEqual([]);
    expect(snap.statusError).toBe('DM_TIMEOUT');
    expect(remoteDeskStore.state.afarSessionId).toBeNull();

    render(DeviceSquareCard, {
      props: {
        node: makeNode({ deviceId: 'dev-err', name: 'dev-err-host' }),
        managed: true,
        isCurrent: false,
        onToggleManaged: vi.fn(),
        onConnect: vi.fn(),
      },
    });
    await fireEvent.click(screen.getByTestId('desktop-device-more-dev-err'));
    await waitFor(() => {
      expect(screen.getByTestId('afar-popover-error')).toBeTruthy();
      expect(screen.getByTestId('afar-popover-error').textContent).toContain('响应超时');
      expect((screen.getByTestId('afar-popover-display-apply') as HTMLButtonElement).disabled).toBe(true);
      expect((screen.getByTestId('afar-popover-mode-human_exclusive') as HTMLButtonElement).disabled).toBe(true);
      expect((screen.getByTestId('afar-popover-disconnect-btn') as HTMLButtonElement).disabled).toBe(true);
    });
  });

  it('BF-786 R2 Case C: targetDeviceId change invalidates stale controls and monotonic inspectSeq ignores late 6440 replies', async () => {
    let resolveDevAStatus: ((val: { ok: true; result: Record<string, unknown> }) => void) | null = null;
    let devBStatusCalls = 0;
    let resolveDevBFirstRefresh: ((val: { ok: true; result: Record<string, unknown> }) => void) | null = null;

    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      const target = String(params.target_device_id ?? '');
      if (req.method === 'dev.remote.status') {
        if (target === 'dev-a') {
          return await new Promise((resolve) => {
            resolveDevAStatus = resolve;
          });
        }
        if (target === 'dev-b') {
          devBStatusCalls += 1;
          if (devBStatusCalls === 1) {
            return { ok: true, result: { ok: true, host_device_id: 'dev-b', allow_desktop_takeover: true, displays: [], active_session: null } };
          }
          if (devBStatusCalls === 2) {
            return await new Promise((resolve) => {
              resolveDevBFirstRefresh = resolve;
            });
          }
          return {
            ok: true,
            result: {
              ok: true,
              host_device_id: 'dev-b',
              allow_desktop_takeover: true,
              displays: [{ display_id: 4, name: 'Dev-B Live', width: 2560, height: 1440, is_primary: true }],
              active_session: {
                session_id: 'sess-dev-b-live',
                state: 'streaming',
                viewer_device_id: 'dev-mac',
                viewer_name: 'Mac Mini',
                input_mode: 'human_exclusive',
                display_id: 4,
                width: 2560,
                height: 1440,
                fps: 60,
                audio_down: true,
                audio_up: false,
              },
            },
          };
        }
      }
      if (req.method === 'dev.remote_control.policy') {
        return { ok: true, result: { allow_desktop_takeover: true, active_sessions: 0, disconnected: 0 } };
      }
      return { ok: true, result: { ok: true } };
    });

    const nodeA = makeNode({ deviceId: 'dev-a', name: 'Host-A' });
    const nodeB = makeNode({ deviceId: 'dev-b', name: 'Host-B' });
    const view = render(DeviceRemoteDeskPopover, {
      props: { node: nodeA, open: true, onClose: vi.fn() },
    });

    await waitFor(() => {
      expect(resolveDevAStatus).not.toBeNull();
    });

    await view.rerender({ node: nodeB, open: true, onClose: vi.fn() });
    await waitFor(() => {
      expect(screen.getByTestId('device-remote-desk-popover').getAttribute('data-device-id')).toBe('dev-b');
      expect((screen.getByTestId('afar-popover-display-apply') as HTMLButtonElement).disabled).toBe(true);
    });

    resolveDevAStatus!({
      ok: true,
      result: {
        ok: true,
        host_device_id: 'dev-a',
        allow_desktop_takeover: true,
        displays: [{ display_id: 1, name: 'Host-A Display', width: 1920, height: 1080, is_primary: true }],
        active_session: {
          session_id: 'sess-dev-a-late',
          state: 'streaming',
          viewer_device_id: 'dev-mac',
          viewer_name: 'Mac Mini',
          input_mode: 'shared_yield',
          display_id: 1,
          width: 1920,
          height: 1080,
          fps: 30,
          audio_down: true,
          audio_up: false,
        },
      },
    });
    await new Promise((r) => setTimeout(r, 20));
    expect((screen.getByTestId('afar-popover-display-apply') as HTMLButtonElement).disabled).toBe(true);
    expect((screen.getByTestId('afar-popover-disconnect-btn') as HTMLButtonElement).disabled).toBe(true);

    await fireEvent.click(screen.getByTestId('afar-popover-refresh'));
    await waitFor(() => {
      expect(resolveDevBFirstRefresh).not.toBeNull();
    });
    await view.rerender({ node: nodeB, open: false, onClose: vi.fn() });
    await view.rerender({ node: nodeB, open: true, onClose: vi.fn() });
    await waitFor(() => {
      expect((screen.getByTestId('afar-popover-display-apply') as HTMLButtonElement).disabled).toBe(false);
      expect(screen.getByTestId('afar-popover-mode-human_exclusive').getAttribute('aria-checked')).toBe('true');
    });

    resolveDevBFirstRefresh!({
      ok: true,
      result: { ok: true, host_device_id: 'dev-b', allow_desktop_takeover: true, displays: [], active_session: null },
    });
    await new Promise((r) => setTimeout(r, 20));
    expect((screen.getByTestId('afar-popover-display-apply') as HTMLButtonElement).disabled).toBe(false);
    expect((screen.getByTestId('afar-popover-disconnect-btn') as HTMLButtonElement).disabled).toBe(false);
  });

  it('Enforces BF-786 redlines: <=400L, 0 rpcClient, 0 setInterval, 0 backdrop-filter, 0 Emoji', async () => {
    const targets = [
      'src/components/workbench/workbench/DeviceRemoteDeskPopover.svelte',
      'src/components/workbench/workbench/device_remote_desk_popover.css',
      'src/components/workbench/workbench/device_remote_desk_helpers.ts',
      'src/components/workbench/workbench/DeviceSquareCard.svelte',
    ];
    for (const rel of targets) {
      const txt = await readText(rel);
      const lines = txt.trimEnd().split(/\r?\n/).length;
      expect(lines, `${rel} exceeded 400L (${lines}L)`).toBeLessThanOrEqual(400);
      expect(txt, `${rel} must not use rpcClient`).not.toMatch(/\brpcClient\b/);
      expect(txt, `${rel} must not use setInterval`).not.toMatch(/\bsetInterval\s*\(/);
      expect(txt, `${rel} must not use backdrop-filter`).not.toContain('backdrop-filter');
      expect(txt, `${rel} must not contain Emoji`).not.toMatch(/\p{Extended_Pictographic}/u);
    }
  });
});

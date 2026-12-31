import { fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import TakeoverSurface from '../components/workbench/workbench/TakeoverSurface.svelte';
import TerminalTab from '../components/workbench/workbench/TerminalTab.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-523: TakeoverSurface human_takeover input, cross-frame drag, stop statuses & remote terminal device_id', () => {
  afterEach(() => {
    mockRpcTransport(null);
    clusterStore.nodes = [];
    connStore.status = 'offline';
    vi.restoreAllMocks();
  });

  it('TC-W3-523-L1-05a: TakeoverSurface sends human_takeover norm01 drag across frameSeq updates, rclick, dblclick, scroll & target_device_id on policy/stop', async () => {
    const calls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        method: string;
        params: Record<string, unknown>;
      };
      calls.push({ method: body.method, params: body.params });
      if (body.method === 'dev.remote_control.policy') {
        return { ok: true, result: { allow_desktop_takeover: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    clusterStore.nodes = [
      {
        deviceId: 'dev-win-02',
        name: 'Win-Workstation',
        roleTier: ROLE_TIER.WORKSTATION,
        deviceFormFactor: 'desktop',
        botCap: 'harness_ready',
        online: true,
        isLocal: false,
        isPrimary: false,
        isManaged: true,
        rttMs: 12,
        osLabel: 'Windows',
        remoteControlAllowed: true,
        harnessCaps: {},
      },
    ];

    render(TakeoverSurface, { projId: 5, targetDeviceId: 'dev-win-02' });
    await new Promise((r) => setTimeout(r, 15));
    await tick();

    // Policy check must carry target_device_id
    const policyGet = calls.find((c) => c.method === 'dev.remote_control.policy' && c.params.action === 'get');
    expect(policyGet?.params.target_device_id).toBe('dev-win-02');

    // Push frame 1 so surface enters streaming
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: {
        target_device_id: 'dev-win-02',
        frame_data_url: 'data:image/jpeg;base64,AA==',
        width: 1000,
        height: 500,
        frame_seq: 1,
      },
    });
    await tick();

    const canvas = screen.getByTestId('takeover-canvas') as HTMLCanvasElement;
    vi.spyOn(canvas, 'getBoundingClientRect').mockReturnValue({
      left: 0,
      top: 0,
      width: 1000,
      height: 500,
      right: 1000,
      bottom: 500,
      x: 0,
      y: 0,
      toJSON: () => {},
    });

    // Cross-frame drag: pointerdown at seq 1 -> push seq 2, 3, 4 -> pointerup
    await fireEvent.pointerDown(canvas, { clientX: 100, clientY: 100, button: 0 });
    for (const seq of [2, 3, 4]) {
      await pushRouter.handleMessage({
        topic: TOPICS.TOPIC_TOOL_STATE,
        payload: {
          target_device_id: 'dev-win-02',
          frame_data_url: 'data:image/jpeg;base64,BB==',
          width: 1000,
          height: 500,
          frame_seq: seq,
        },
      });
    }
    await fireEvent.pointerUp(canvas, { clientX: 600, clientY: 300, button: 0 });

    // Right click
    await fireEvent.pointerDown(canvas, { clientX: 200, clientY: 200, button: 2 });
    await fireEvent.pointerUp(canvas, { clientX: 200, clientY: 200, button: 2 });

    // Double click
    await fireEvent.dblClick(canvas, { clientX: 300, clientY: 250 });

    // Wheel -> action: 'scroll'
    await fireEvent.wheel(canvas, { clientX: 500, clientY: 250, deltaX: 0, deltaY: -120 });

    const cuCalls = calls.filter((c) => c.method === 'tool.cu.action');
    const dragCall = cuCalls.find((c) => c.params.action === 'drag');
    expect(dragCall?.params.channel_kind).toBe('human_takeover');
    expect(dragCall?.params.target_device_id).toBe('dev-win-02');
    expect(dragCall?.params.norm_x).toBeCloseTo(0.1, 2);
    expect(dragCall?.params.norm_to_x).toBeCloseTo(0.6, 2);

    const rclickCall = cuCalls.find((c) => c.params.action === 'rclick');
    expect(rclickCall?.params.channel_kind).toBe('human_takeover');

    const dblCall = cuCalls.find((c) => c.params.action === 'dblclick');
    expect(dblCall?.params.channel_kind).toBe('human_takeover');

    const scrollCall = cuCalls.find((c) => c.params.action === 'scroll');
    expect(scrollCall?.params.channel_kind).toBe('human_takeover');
    expect(scrollCall?.params.delta_y).toBe(-120);

    // Push status='stopped' -> immediately exits streaming into disconnected
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: { target_device_id: 'dev-win-02', status: 'stopped' },
    });
    await tick();
    expect(screen.getByTestId('takeover-disconnected-banner')).toBeTruthy();

    // Emergency stop forwards target_device_id to both policy and lease release
    await fireEvent.click(screen.getByTestId('takeover-emergency-stop-btn'));
    await new Promise((r) => setTimeout(r, 15));
    const stopPolicy = calls.find(
      (c) => c.method === 'dev.remote_control.policy' && c.params.action === 'disconnect_all',
    );
    expect(stopPolicy?.params.target_device_id).toBe('dev-win-02');
    const leaseRel = calls.find((c) => c.method === 'tool.cu.lease.release');
    expect(leaseRel?.params.target_device_id).toBe('dev-win-02');
  });

  it('TC-W3-523-L1-05b: TerminalTab forwards targetDeviceId as device_id & displays host badge', async () => {
    const openCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        method: string;
        params: Record<string, unknown>;
      };
      if (body.method === 'tool.term.open') {
        openCalls.push(body.params);
        return { ok: true, result: { term_id: 65537 } };
      }
      return { ok: true, result: {} };
    });

    clusterStore.nodes = [
      {
        deviceId: 'dev-linux-headless',
        name: 'Build-Server-01',
        roleTier: ROLE_TIER.ALWAYS_ON_SERVER,
        deviceFormFactor: 'desktop',
        botCap: 'harness_ready',
        online: true,
        isLocal: false,
        isPrimary: false,
        isManaged: true,
        headless: true,
        rttMs: 8,
        osLabel: 'Linux',
        remoteControlAllowed: true,
        harnessCaps: {},
      },
    ];
    connStore.status = 'connected';

    render(TerminalTab, { projId: 3, targetDeviceId: 'dev-linux-headless' });
    await new Promise((r) => setTimeout(r, 20));
    await tick();

    expect(openCalls.length).toBeGreaterThanOrEqual(1);
    expect(openCalls[0]?.device_id).toBe('dev-linux-headless');
    expect(screen.getByTestId('term-host-badge').textContent).toContain('Build-Server-01');
  });
});

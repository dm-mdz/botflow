import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { tick } from 'svelte';
import { ROLE_TIER } from '@botflow/core/protocol';
import type { RpcTransportRequest } from '../rpc/client';
import { clusterStore } from '../bindings/cluster.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import TakeOverCard from '../components/chat/cards/TakeOverCard.svelte';
import AfarRemoteHost from '../components/workbench/workbench/AfarRemoteHost.svelte';
import WorkbenchPane from '../components/workbench/workbench/WorkbenchPane.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const decoder = new TextDecoder();
function decodeParams(req: RpcTransportRequest): Record<string, unknown> {
  try {
    return (JSON.parse(decoder.decode(req.bodyBytes)) as { params?: Record<string, unknown> }).params ?? {};
  } catch {
    return {};
  }
}

const DISPLAYS = [
  { display_id: 1, name: 'Main 4K', width: 2560, height: 1440, is_primary: true, origin_x: 0, origin_y: 0, dpi: 144, refresh_hz: 60, rotation: 0 as const },
  { display_id: 2, name: 'Side FHD', width: 1920, height: 1080, is_primary: false, origin_x: 2560, origin_y: 0, dpi: 96, refresh_hz: 60, rotation: 0 as const },
];

describe('Train 3 BF-823 W2-UI: Unified <AfarRemoteHost />, CompactShell Migration & 6412/5657 Preservation', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    remoteDeskStore.reset();
    mockHostBridge(null);
    clusterStore.nodes = [
      {
        deviceId: 'dev-mac-host', name: 'Mac Mini Host', osLabel: 'macOS', online: true, isPrimary: true,
        isLocal: false, rttMs: 6, deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION,
        harnessCaps: {}, remoteControlAllowed: true,
      },
    ];
    clusterStore.status = { ...clusterStore.status, localDeviceId: 'dev-win-viewer', primaryDeviceId: 'dev-mac-host' };
  });

  afterEach(() => {
    cleanup();
    remoteDeskStore.reset();
    routerStore.secureStoreTodoId = null;
    routerStore.settingsOpen = false;
    mockHostBridge(null);
    vi.restoreAllMocks();
  });

  it('drives mini_centered -> fullscreen with identical session_id + force_idr, displays[], M4 vault clipboard guard, releaseAll & 6437 disconnect (0 canvas)', async () => {
    const rpcCalls: Array<{ method: string; linkId: number; params: Record<string, unknown> }> = [];
    const metricsSink: {
      cb: ((m: { connectedAddr: string; decodeFps: number; rttMs: number; packetLossPct: number; audioActive: boolean }) => void) | null;
    } = { cb: null };
    const nativeMock = {
      openSession: vi.fn().mockResolvedValue({ ok: true }),
      updateBounds: vi.fn().mockResolvedValue(undefined),
      setPresentationMode: vi.fn().mockResolvedValue({ ok: true }),
      setInputMode: vi.fn().mockResolvedValue({ ok: true }),
      setAudio: vi.fn().mockResolvedValue({ ok: true }),
      sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
      closeSession: vi.fn().mockResolvedValue({ ok: true }),
      onMetrics: vi.fn((cb: NonNullable<typeof metricsSink.cb>) => { metricsSink.cb = cb; return () => { metricsSink.cb = null; }; }),
    };
    mockHostBridge({ nativeRemoteDesk: nativeMock });
    mockRpcTransport(async (req) => {
      const params = decodeParams(req);
      rpcCalls.push({ method: req.method, linkId: req.linkId, params });
      if (req.method === 'dev.remote.status') return { ok: true, result: { ok: true, host_device_id: 'dev-mac-host', allow_desktop_takeover: true, displays: DISPLAYS } };
      if (req.method === 'dev.remote_control.policy') return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
      if (req.method === 'dev.remote.session.open') {
        return {
          ok: true,
          result: {
            ok: true, session_id: 'sess_afar_823', host_device_id: 'dev-mac-host', host_os: 'darwin',
            protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
            master_key_b64: 'KEY_DO_NOT_LEAK', ticket_expires_at_ms: Date.now() + 60_000,
            host_addrs: ['192.168.50.7'], video_port: 51200, input_port: 51201, audio_port: 51202,
            audio_down: true, audio_up_available: false, display_id: 1, width: 1280, height: 720, fps: 30,
            chroma444: false, no_cursor: false, input_mode: 'human_exclusive', displays: DISPLAYS,
            view_profile: 'mini', clipboard_sync: true, transport_mode: 'direct_udp',
          },
        };
      }
      if (req.method === 'dev.remote.display.set') {
        return { ok: true, result: { ok: true, session_id: params.session_id, display_id: params.display_id, width: params.max_width, height: params.max_height, fps: params.fps, chroma444: false, no_cursor: false, revision: 2, view_profile: params.view_profile } };
      }
      if (req.method === 'dev.remote.input.policy') {
        return { ok: true, result: { ok: true, session_id: params.session_id, input_mode: params.input_mode, audio_down: params.audio_down, audio_up: params.audio_up, clipboard_sync: params.clipboard_sync } };
      }
      return { ok: true, result: { ok: true, closed: true, session_id: 'sess_afar_823' } };
    });

    const view = render(AfarRemoteHost);
    const openRes = await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac-host', hostDeviceName: 'Mac Mini Host', viewerDeviceId: 'dev-win-viewer',
      viewerName: 'Win Viewer', presentation: 'mini_centered', clipboardSync: true,
    });
    expect(openRes).toEqual({ ok: true, sessionId: 'sess_afar_823' });
    await tick();

    const hostEl = screen.getByTestId('afar-remote-host');
    expect(hostEl.getAttribute('data-presentation')).toBe('mini_centered');
    expect(hostEl.getAttribute('data-session-id')).toBe('sess_afar_823');
    expect(view.container.querySelectorAll('canvas')).toHaveLength(0);

    metricsSink.cb?.({ connectedAddr: '192.168.50.7', decodeFps: 59, rttMs: 11, packetLossPct: 0, audioActive: true });
    await tick();
    expect(screen.getByTestId('afar-hud-metrics-pill').textContent).toContain('59 fps · 11 ms');

    // mini_centered -> fullscreen keeps IDENTICAL session_id + fires 6438(force_idr=true, view_profile='full') + 6439
    await fireEvent.click(screen.getByTestId('afar-hud-presentation-toggle'));
    await waitFor(() => expect(hostEl.getAttribute('data-presentation')).toBe('fullscreen'));
    await waitFor(() => expect((screen.getByTestId('afar-hud-display-select') as HTMLSelectElement).disabled).toBe(false));
    expect(hostEl.getAttribute('data-session-id')).toBe('sess_afar_823');
    expect(nativeMock.setPresentationMode).toHaveBeenCalledWith('fullscreen');
    const dispSwitch = rpcCalls.find((c) => c.method === 'dev.remote.display.set');
    expect(dispSwitch?.params).toMatchObject({ session_id: 'sess_afar_823', force_idr: true, view_profile: 'full', fps: 60 });

    // Switch display via displays[] selector
    await fireEvent.change(screen.getByTestId('afar-hud-display-select'), { target: { value: '2' } });
    await waitFor(() => expect(rpcCalls.some((c) => c.method === 'dev.remote.display.set' && c.params.display_id === 2)).toBe(true));
    await waitFor(() => expect((screen.getByTestId('afar-hud-release-keys') as HTMLButtonElement).disabled).toBe(false));

    // M4 Vault guard forces clipboard_sync=false & locks HUD toggle when sensitive vault UI is active
    routerStore.secureStoreTodoId = 'td_vault_1';
    await waitFor(() => expect(screen.getByTestId('afar-hud-vault-guard')).toBeTruthy());
    expect((screen.getByTestId('afar-hud-clipboard-toggle') as HTMLButtonElement).disabled).toBe(true);
    await waitFor(() => expect(rpcCalls.some((c) => c.method === 'dev.remote.input.policy' && c.params.clipboard_sync === false)).toBe(true));

    // sendReleaseAll + emergency disconnect (6437)
    await fireEvent.click(screen.getByTestId('afar-hud-release-keys'));
    expect(nativeMock.sendReleaseAll).toHaveBeenCalled();
    await fireEvent.click(screen.getByTestId('afar-hud-disconnect-btn'));
    await waitFor(() => expect(screen.queryByTestId('afar-remote-host')).toBeNull());
    expect(rpcCalls.some((c) => c.method === 'dev.remote.session.close' && c.params.session_id === 'sess_afar_823')).toBe(true);
  });

  it('fails closed with BF_AFAR_VIEWER_UNAVAILABLE when native viewer is missing (0 CUA canvas fallback)', async () => {
    const rpcCalls: string[] = [];
    mockHostBridge({});
    mockRpcTransport(async (req) => {
      rpcCalls.push(req.method);
      if (req.method === 'dev.remote.status') return { ok: true, result: { ok: true, host_device_id: 'dev-mac-host', allow_desktop_takeover: true, displays: DISPLAYS } };
      return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
    });

    const view = render(AfarRemoteHost);
    const res = await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac-host', hostDeviceName: 'Mac Mini Host', viewerDeviceId: 'dev-win-viewer',
      viewerName: 'Win Viewer', presentation: 'mini_centered',
    });
    expect(res).toEqual({ ok: false, error: 'BF_AFAR_VIEWER_UNAVAILABLE' });
    await tick();

    const overlay = screen.getByTestId('afar-viewer-unavailable-overlay');
    expect(overlay.getAttribute('data-error-code')).toBe('BF_AFAR_VIEWER_UNAVAILABLE');
    expect(view.container.querySelectorAll('canvas')).toHaveLength(0);
    expect(rpcCalls).not.toContain('tool.cu.action');
  });

  it('preserves BF-666 Track B 5657 browser CAPTCHA hand-back and routes computer TakeOverCard CTA to openAfarRemoteDesk', async () => {
    const openSpy = vi.spyOn(remoteDeskStore, 'openAfarRemoteDesk').mockResolvedValue({ ok: true, sessionId: 'sess_card_1' });
    const browserTabSpy = vi.fn();

    const compView = render(TakeOverCard, { props: { target: 'computer' } });
    await fireEvent.click(screen.getByTestId('takeover-open'));
    expect(openSpy).toHaveBeenCalledWith(expect.objectContaining({ targetDeviceId: 'dev-mac-host', presentation: 'mini_centered' }));
    compView.unmount();

    const brView = render(TakeOverCard, { props: { target: 'browser', onOpenWorkbenchTab: browserTabSpy } });
    await fireEvent.click(screen.getByTestId('takeover-open'));
    expect(browserTabSpy).toHaveBeenCalledWith('browser');
    brView.unmount();

    const resolveCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.browser.takeover.resolve') resolveCalls.push(decodeParams(req));
      return { ok: true, result: { ok: true } };
    });
    remoteDeskStore.beginCdpTakeover({ projId: 7, tabId: 'tab_captcha', todoId: 'td_5657', peerId: 'dev-mac-host', hostDeviceName: 'Mac Mini Host', reason: 'CAPTCHA' });
    render(AfarRemoteHost);
    await tick();
    await fireEvent.click(screen.getByTestId('afar-hud-handback-btn'));
    await waitFor(() => expect(resolveCalls.length).toBe(1));
    expect(resolveCalls[0]).toMatchObject({ proj_id: 7, tab_id: 'tab_captcha', todo_id: 'td_5657', action: 'hand_back', is_human: true });
  });

  it('verifies WorkbenchPane/CompactShell migration, Wave 3 deletion hold & RemoteDeskPolicyCard 6412 retention', () => {
    const srcRoot = path.resolve(__dirname, '..');
    const wbSrc = fs.readFileSync(path.join(srcRoot, 'components/workbench/workbench/WorkbenchPane.svelte'), 'utf8');
    const compactSrc = fs.readFileSync(path.join(srcRoot, 'shells/compact/CompactShell.svelte'), 'utf8');
    const appSrc = fs.readFileSync(path.join(srcRoot, 'app/App.svelte'), 'utf8');
    const afarCss = fs.readFileSync(path.join(srcRoot, 'components/workbench/workbench/afar_stage.css'), 'utf8');
    expect(wbSrc).not.toContain('TakeoverSurface');
    expect(compactSrc).not.toContain('CompactTakeoverStage');
    expect(appSrc).toContain('<AfarRemoteHost />');
    expect(afarCss).not.toMatch(/backdrop-filter/i);
    // Wave 3 CUA TakeoverSurface held (OD-3); retired CompactTakeoverStage (S1B) & RemoteDeskPolicyCard (S1A) deleted
    expect(fs.existsSync(path.join(srcRoot, 'components/workbench/workbench/TakeoverSurface.svelte'))).toBe(true);
    expect(fs.existsSync(path.join(srcRoot, 'shells/compact/CompactTakeoverStage.svelte'))).toBe(false);
    expect(fs.existsSync(path.join(srcRoot, 'components/workbench/workbench/RemoteDeskPolicyCard.svelte'))).toBe(false);
    const wb = render(WorkbenchPane, { props: { activeTab: 'remote', projId: 1 } });
    expect(wb.container.querySelector('[data-testid="workbench-afar-launch-card"]')).toBeTruthy();
  });
});

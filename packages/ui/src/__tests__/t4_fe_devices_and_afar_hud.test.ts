import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { clusterStore } from '../bindings/cluster.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import AfarRemoteHost from '../components/workbench/workbench/AfarRemoteHost.svelte';
import { AFAR_HUD_AUTO_COLLAPSE_MS, AFAR_PILL_IDLE_DIM_MS, resolveAfarPillDock } from '../components/workbench/workbench/afar_stage_helpers';
import CompactDevicesTab from '../shells/compact/CompactDevicesTab.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const DISPLAYS = [
  { display_id: 1, name: 'Main 4K', width: 2560, height: 1440, is_primary: true, origin_x: 0, origin_y: 0, dpi: 144, refresh_hz: 60, rotation: 0 as const },
  { display_id: 2, name: 'Side FHD', width: 1920, height: 1080, is_primary: false, origin_x: 2560, origin_y: 0, dpi: 96, refresh_hz: 60, rotation: 0 as const },
];

function seedNodes(): void {
  clusterStore.status = { ...clusterStore.status, role: 'PRIMARY', localDeviceId: 'dev-mac', primaryDeviceId: 'dev-mac' };
  clusterStore.nodes = [
    {
      deviceId: 'dev-mac', name: 'Mac Mini', osLabel: 'macOS', online: true, isPrimary: true, isLocal: true,
      rttMs: 0, deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION, harnessCaps: {}, remoteControlAllowed: true,
      canRunBot: true, botCap: 'harness_ready',
    },
    {
      deviceId: 'dev-win', name: 'POWERPC', osLabel: 'Windows', online: true, isPrimary: false, isLocal: false,
      rttMs: 12, deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION, harnessCaps: {}, remoteControlAllowed: true,
      canRunBot: true, botCap: 'harness_ready',
    },
  ];
  workspaceStore.bots = [
    normalizeBot({ id: 101, proj_id: 1, name: 'Director', vendor: 'agy', exec_device_id: 'dev-mac' }),
    normalizeBot({ id: 102, proj_id: 1, name: 'WinUI', vendor: 'agy', exec_device_id: 'dev-win' }),
  ];
}

describe('Train-4 WB-4 (T4-ISS-17): Slim Portrait Devices + 2-Stage Afar_C Floating Pill/Capsule/Menu HUD', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    remoteDeskStore.reset();
    mockHostBridge(null);
    seedNodes();
  });

  afterEach(() => {
    cleanup();
    remoteDeskStore.reset();
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('T4-ISS-17 Part A: CompactDevicesTab renders slim cards w/ single Remote CTA (no card Set-Primary); CompactDeviceDetailSheet shows 3-item summary + Set-Primary', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { allow_desktop_takeover: true } }));
    const onOpenRemoteDesk = vi.fn();
    const view = render(CompactDevicesTab, {
      props: { onOpenRemoteDesk, onOpenPairEnroll: vi.fn() },
    });

    const macCard = screen.getByTestId('phone-device-card-dev-mac');
    const winCard = screen.getByTestId('phone-device-card-dev-win');
    expect(macCard).toBeTruthy();
    expect(winCard).toBeTruthy();
    expect(screen.getByTestId('phone-device-bots-dev-mac').textContent).toContain('1');
    expect(screen.getByTestId('phone-device-bots-dev-win').textContent).toContain('12ms');

    // Card face has single Remote CTA and NO Set-Primary clutter
    expect(screen.queryByTestId('phone-device-set-primary-dev-win')).toBeNull();
    await fireEvent.click(screen.getByTestId('phone-device-remote-dev-win'));
    expect(onOpenRemoteDesk).toHaveBeenCalledWith('dev-win');

    // Tapping card opens slim 3-item detail sheet w/ Remote & conditional Set-Primary
    await fireEvent.click(winCard.querySelector('button')!);
    await tick();
    expect(screen.getByTestId('phone-device-detail-sheet')).toBeTruthy();
    expect(screen.getByTestId('phone-device-detail-summary').querySelectorAll('dt')).toHaveLength(3);
    expect(screen.getByTestId('phone-device-detail-remote-btn')).toBeTruthy();
    expect(screen.getByTestId('phone-device-detail-set-primary-btn')).toBeTruthy();
    view.unmount();
  });

  it('T4-ISS-17 Part B: 2-stage mini_centered -> edge-to-edge fullscreen Afar_C floating pill (2.5s dim, drag dock) -> capsule HUD (8s collapse) -> anchored ... menu & Back/Esc step-down', async () => {
    vi.useFakeTimers();
    const nativeMock = {
      openSession: vi.fn().mockResolvedValue({ ok: true }),
      updateBounds: vi.fn().mockResolvedValue(undefined),
      setPresentationMode: vi.fn().mockResolvedValue({ ok: true }),
      setInputMode: vi.fn().mockResolvedValue({ ok: true }),
      setAudio: vi.fn().mockResolvedValue({ ok: true }),
      sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
      closeSession: vi.fn().mockResolvedValue({ ok: true }),
      onMetrics: vi.fn(() => () => undefined),
    };
    mockHostBridge({ nativeRemoteDesk: nativeMock });
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.remote.status') return { ok: true, result: { ok: true, host_device_id: 'dev-mac', allow_desktop_takeover: true, displays: DISPLAYS } };
      if (req.method === 'dev.remote_control.policy') return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
      if (req.method === 'dev.remote.session.open') {
        return {
          ok: true,
          result: {
            ok: true, session_id: 'sess_t4_hud', host_device_id: 'dev-mac', host_os: 'darwin',
            protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
            master_key_b64: 'KEY_OK', ticket_expires_at_ms: Date.now() + 60_000,
            host_addrs: ['192.168.50.7'], video_port: 51200, input_port: 51201, audio_port: 51202,
            audio_down: true, audio_up_available: false, display_id: 1, width: 1280, height: 720, fps: 30,
            chroma444: false, no_cursor: false, input_mode: 'human_exclusive', displays: DISPLAYS,
            view_profile: 'mini', clipboard_sync: true, transport_mode: 'direct_udp',
          },
        };
      }
      return { ok: true, result: { ok: true, session_id: 'sess_t4_hud', closed: true } };
    });

    const view = render(AfarRemoteHost);
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac', hostDeviceName: 'Mac Mini', viewerDeviceId: 'dev-phone',
      viewerName: 'iPhone', viewerFormFactor: 'phone', presentation: 'mini_centered',
    });
    await tick();

    // Stage 1: minimal mini_centered header (ONLY Fullscreen + Close; 0 floating pill/expanded toolbar)
    const hudEl = screen.getByTestId('afar-stage-hud');
    expect(hudEl.getAttribute('data-mode')).toBe('mini_centered');
    expect(screen.getByTestId('afar-hud-presentation-toggle')).toBeTruthy();
    expect(screen.getByTestId('afar-hud-disconnect-btn')).toBeTruthy();
    expect(screen.queryByTestId('afar-hud-pill')).toBeNull();
    expect(screen.queryByTestId('afar-hud-expanded')).toBeNull();

    // Transition Stage 1 -> Stage 2 fullscreen
    await fireEvent.click(screen.getByTestId('afar-hud-presentation-toggle'));
    await vi.advanceTimersByTimeAsync(10);
    await tick();
    expect(screen.getByTestId('afar-remote-host').getAttribute('data-presentation')).toBe('fullscreen');

    // Stage 2 starts collapsed as floating pill, auto-dims at 2500ms idle
    const pill = screen.getByTestId('afar-hud-pill');
    const expanded = screen.getByTestId('afar-hud-expanded');
    const moreMenu = screen.getByTestId('afar-hud-more-menu');
    expect(pill.getAttribute('data-dimmed')).toBe('false');
    expect(expanded.getAttribute('data-open')).toBe('false');
    expect(moreMenu.getAttribute('data-open')).toBe('false');

    await vi.advanceTimersByTimeAsync(AFAR_PILL_IDLE_DIM_MS);
    await tick();
    expect(pill.getAttribute('data-dimmed')).toBe('true');

    // Pure edge-dock resolver clamps & docks left/right/top
    expect(resolveAfarPillDock(20, 300, 390, 844).edge).toBe('left');
    expect(resolveAfarPillDock(360, 300, 390, 844).edge).toBe('right');
    expect(resolveAfarPillDock(195, 24, 390, 844).edge).toBe('top');

    // Tap pill -> expands capsule HUD & wakes dim; tap '...' -> opens settings menu (pauses 8s collapse)
    await fireEvent.click(pill);
    await tick();
    expect(expanded.getAttribute('data-open')).toBe('true');
    expect(pill.getAttribute('data-dimmed')).toBe('false');
    expect(screen.getByTestId('afar-hud-audio-toggle')).toBeTruthy();
    expect(screen.getByTestId('afar-hud-collapse-btn')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('afar-hud-more-btn'));
    await tick();
    expect(moreMenu.getAttribute('data-open')).toBe('true');
    await vi.advanceTimersByTimeAsync(AFAR_HUD_AUTO_COLLAPSE_MS + 500);
    await tick();
    // Stays open while '...' menu is open
    expect(expanded.getAttribute('data-open')).toBe('true');

    // Close '...' menu -> 8000ms idle auto-collapses back to pill
    await fireEvent.click(screen.getByTestId('afar-hud-more-btn'));
    await tick();
    expect(moreMenu.getAttribute('data-open')).toBe('false');
    await vi.advanceTimersByTimeAsync(AFAR_HUD_AUTO_COLLAPSE_MS);
    await tick();
    expect(expanded.getAttribute('data-open')).toBe('false');

    // Android Back steps Fullscreen -> Mini-Window -> Close
    const back1 = { source: 'android_back', handled: false, layer: '' };
    window.dispatchEvent(new CustomEvent('bf:phone-back', { cancelable: true, detail: back1 }));
    await vi.advanceTimersByTimeAsync(10);
    await tick();
    expect(back1.handled).toBe(true);
    expect(screen.getByTestId('afar-remote-host').getAttribute('data-presentation')).toBe('mini_centered');

    // BF-1121: Escape in Afar mode NEVER hijacks/disconnects (passes through to remote host); Android Back closes mini_centered cleanly
    await fireEvent.keyDown(window, { key: 'Escape' });
    await vi.advanceTimersByTimeAsync(10);
    await tick();
    expect(screen.getByTestId('afar-remote-host')).toBeTruthy();

    const back2 = { source: 'android_back', handled: false, layer: '' };
    window.dispatchEvent(new CustomEvent('bf:phone-back', { cancelable: true, detail: back2 }));
    await vi.advanceTimersByTimeAsync(10);
    await tick();
    expect(back2.handled).toBe(true);
    expect(screen.queryByTestId('afar-remote-host')).toBeNull();
    view.unmount();

    // CSS contract: 0 backdrop-filter & 0 hardcoded hex/rgba in afar_stage.css
    const css = fs.readFileSync(path.resolve(__dirname, '../components/workbench/workbench/afar_stage.css'), 'utf8');
    expect(css).not.toMatch(/backdrop-filter/i);
    expect(css).not.toMatch(/#[0-9a-f]{3,8}\b|rgba?\(|hsla?\(/i);
  });
});

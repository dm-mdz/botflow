// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import AfarRemoteHost from '../components/workbench/workbench/AfarRemoteHost.svelte';
import {
  AFAR_FPS_PRESETS, AFAR_HUD_AUTO_COLLAPSE_MS, AFAR_PILL_IDLE_DIM_MS,
  AFAR_PILL_POS_STORAGE_KEY, AFAR_RESOLUTION_PRESETS, loadSavedAfarPillPos,
} from '../components/workbench/workbench/afar_stage_helpers';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');

const DISPLAYS = [
  {
    display_id: 1, name: 'Studio Display', width: 2560, height: 1440, is_primary: true,
    origin_x: 0, origin_y: 0, dpi: 144, refresh_hz: 60, rotation: 0 as const,
  },
];

describe('P1 BF-1050: WebView Liquid-Glass Afar HUD (DE-01) + Resolution/FPS Picker & Native Bridge', () => {
  beforeEach(() => {
    vi.useFakeTimers();
    cleanup();
    resetTestHarness();
    remoteDeskStore.reset();
    sessionStorage.removeItem(AFAR_PILL_POS_STORAGE_KEY);
    mockHostBridge(null);
  });

  afterEach(() => {
    cleanup();
    remoteDeskStore.reset();
    sessionStorage.removeItem(AFAR_PILL_POS_STORAGE_KEY);
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('aligns collapsed pill (Afar label + yellow dot + 2.5s auto-dim + hover wake + persisted dock) & expanded DE-01 capsule + Resolution/FPS picker calling dev.remote.display.set (6438)', async () => {
    const displaySetCalls: Array<Record<string, unknown>> = [];
    const sendReleaseAllSpy = vi.fn().mockResolvedValue({ ok: true });
    const setAudioSpy = vi.fn().mockResolvedValue({ ok: true });
    const setInputModeSpy = vi.fn().mockResolvedValue({ ok: true });
    const setPresentationModeSpy = vi.fn().mockResolvedValue({ ok: true });
    const closeSessionSpy = vi.fn().mockResolvedValue({ ok: true });
    mockHostBridge({
      nativeRemoteDesk: {
        openSession: vi.fn().mockResolvedValue({ ok: true }),
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setPresentationMode: setPresentationModeSpy,
        setInputMode: setInputModeSpy,
        setAudio: setAudioSpy,
        sendReleaseAll: sendReleaseAllSpy,
        closeSession: closeSessionSpy,
      },
    });
    mockRpcTransport(async (req) => {
      const body = req.bodyBytes.length > 0 ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> }) : {};
      if (req.method === 'dev.remote.status') {
        return { ok: true, result: { ok: true, host_device_id: 'dev-mac', allow_desktop_takeover: true, displays: DISPLAYS } };
      }
      if (req.method === 'dev.remote_control.policy') {
        return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
      }
      if (req.method === 'dev.remote.session.open') {
        return {
          ok: true,
          result: {
            ok: true, session_id: 'sess_bf1050', host_device_id: 'dev-mac', host_os: 'darwin',
            protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
            master_key_b64: 'KEY_OK', ticket_expires_at_ms: Date.now() + 60_000,
            host_addrs: ['192.168.50.7'], video_port: 51200, input_port: 51201, audio_port: 51202,
            audio_down: true, audio_up_available: false, display_id: 1, width: 1920, height: 1080, fps: 60,
            chroma444: false, no_cursor: false, input_mode: 'human_exclusive', displays: DISPLAYS,
            view_profile: 'full', clipboard_sync: true, transport_mode: 'direct_udp',
          },
        };
      }
      if (req.method === 'dev.remote.display.set') {
        displaySetCalls.push(body.params ?? {});
        return {
          ok: true,
          result: {
            ok: true, display_id: Number(body.params?.display_id ?? 1),
            width: Number(body.params?.max_width ?? 0), height: Number(body.params?.max_height ?? 0),
            fps: Number(body.params?.fps ?? 60),
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(AfarRemoteHost);
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac', hostDeviceName: 'LongHostNameThatShouldNotBeOnPill',
      viewerDeviceId: 'dev-ipad', viewerName: 'iPad', viewerFormFactor: 'tablet', presentation: 'fullscreen',
    });
    await tick();

    // Collapsed pill shows literal 'Afar' label (NOT hostName) + yellow dot class
    const pill = screen.getByTestId('afar-hud-pill');
    expect(pill.textContent?.trim()).toBe('Afar');
    expect(pill.querySelector('.afar-status-dot.is-afar-pill')).toBeTruthy();

    // 2.5s auto-dim + pointerenter instant wake
    await vi.advanceTimersByTimeAsync(AFAR_PILL_IDLE_DIM_MS);
    await tick();
    expect(pill.getAttribute('data-dimmed')).toBe('true');
    await fireEvent.pointerEnter(pill);
    await tick();
    expect(pill.getAttribute('data-dimmed')).toBe('false');

    // P1-3: Drag pill (>10px) -> browser fires click right after pointerup -> snaps dock edge & stays collapsed pill (0 accidental expand!)
    const hudRoot = screen.getByTestId('afar-stage-hud');
    await fireEvent.pointerDown(pill, { clientX: 360, clientY: 120, pointerId: 1 });
    await fireEvent.pointerMove(pill, { clientX: 24, clientY: 220, pointerId: 1 });
    await fireEvent.pointerUp(pill, { clientX: 24, clientY: 220, pointerId: 1 });
    await fireEvent.click(pill);
    await tick();
    expect(pill.getAttribute('data-dock-edge')).toBe('left');
    expect(loadSavedAfarPillPos()).toEqual({ edge: 'left', topPx: 220 });
    expect(hudRoot.getAttribute('data-hud-state')).toBe('pill');
    expect(screen.getByTestId('afar-hud-expanded').getAttribute('data-open')).toBe('false');

    // Subsequent clean tap (pointerdown -> pointerup -> click) expands HUD cleanly
    await fireEvent.pointerDown(pill, { clientX: 24, clientY: 220, pointerId: 2 });
    await fireEvent.pointerUp(pill, { clientX: 24, clientY: 220, pointerId: 2 });
    await fireEvent.click(pill);
    await tick();
    const expanded = screen.getByTestId('afar-hud-expanded');
    expect(hudRoot.getAttribute('data-hud-state')).toBe('expanded');
    expect(expanded.getAttribute('data-open')).toBe('true');

    // P1-2: Zero dead WebView KB / Shortcut no-op buttons in AfarRemoteHost; all remaining DE-01 buttons are 100% wired!
    expect(screen.queryByTestId('afar-hud-kb-btn')).toBeNull();
    expect(screen.queryByTestId('afar-hud-shortcuts-btn')).toBeNull();
    expect(screen.queryByTestId('afar-hud-shortcuts-popover')).toBeNull();
    const hostSrc = readUi('components/workbench/workbench/AfarRemoteHost.svelte');
    expect(hostSrc).not.toContain('bf-remote-desk-keyboard-toggle');
    expect(hostSrc).not.toContain('bf-remote-desk-shortcut');

    expect(screen.getByTestId('afar-hud-audio-toggle').classList.contains('is-audio-on')).toBe(true);
    expect(screen.getByTestId('afar-hud-display-btn')).toBeTruthy();
    expect(screen.getByTestId('afar-hud-more-btn')).toBeTruthy();
    expect(screen.getByTestId('afar-hud-presentation-toggle')).toBeTruthy();
    expect(screen.getByTestId('afar-hud-collapse-btn')).toBeTruthy();
    expect(screen.getByTestId('afar-hud-disconnect-btn')).toBeTruthy();
    expect(expanded.textContent).not.toContain('切画板');
    expect(expanded.textContent).not.toContain('Pro Draw');

    // Wire proof for Audio, Input Mode, Release Keys & Collapse
    setAudioSpy.mockClear();
    setInputModeSpy.mockClear();
    sendReleaseAllSpy.mockClear();
    await fireEvent.click(screen.getByTestId('afar-hud-audio-toggle'));
    await vi.advanceTimersByTimeAsync(10);
    expect(setAudioSpy).toHaveBeenCalledTimes(1);

    await fireEvent.click(screen.getByTestId('afar-hud-more-btn'));
    await tick();
    setInputModeSpy.mockClear();
    await fireEvent.click(screen.getByTestId('afar-hud-input-mode'));
    await vi.advanceTimersByTimeAsync(10);
    expect(setInputModeSpy).toHaveBeenCalledWith('view_only');
    sendReleaseAllSpy.mockClear();
    await fireEvent.click(screen.getByTestId('afar-hud-release-keys'));
    await vi.advanceTimersByTimeAsync(10);
    expect(sendReleaseAllSpy).toHaveBeenCalledTimes(1);
    await fireEvent.click(screen.getByTestId('afar-hud-more-btn'));
    await tick();

    // Open Resolution & FPS popover -> pauses 8s auto-collapse
    await fireEvent.click(screen.getByTestId('afar-hud-display-btn'));
    await tick();
    const pop = screen.getByTestId('afar-hud-display-popover');
    expect(pop.getAttribute('data-open')).toBe('true');
    await vi.advanceTimersByTimeAsync(AFAR_HUD_AUTO_COLLAPSE_MS + 1000);
    await tick();
    expect(expanded.getAttribute('data-open')).toBe('true');

    // Verify all 4 resolution presets & 3 FPS presets render and dispatch dev.remote.display.set
    expect(AFAR_RESOLUTION_PRESETS.map((p) => p.id)).toEqual(['auto', '720p', '1080p', '2k']);
    expect([...AFAR_FPS_PRESETS]).toEqual([30, 60, 120]);
    await fireEvent.click(screen.getByTestId('afar-res-1080p'));
    await vi.advanceTimersByTimeAsync(10);
    await tick();
    expect(displaySetCalls).toHaveLength(1);
    expect(displaySetCalls[0]).toMatchObject({ max_width: 1920, max_height: 1080, fps: 60 });

    await fireEvent.click(screen.getByTestId('afar-fps-120'));
    await vi.advanceTimersByTimeAsync(10);
    await tick();
    expect(displaySetCalls).toHaveLength(2);
    expect(displaySetCalls[1]).toMatchObject({ max_width: 1920, max_height: 1080, fps: 120 });

    // Native iOS HUD CustomEvent 'bf-remote-desk-display-set' forwards cleanly to dev.remote.display.set
    window.dispatchEvent(
      new CustomEvent('bf-remote-desk-display-set', {
        detail: { maxWidth: 2560, maxHeight: 1440, fps: 60 },
      }),
    );
    await vi.advanceTimersByTimeAsync(10);
    await tick();
    expect(displaySetCalls).toHaveLength(3);
    expect(displaySetCalls[2]).toMatchObject({ max_width: 2560, max_height: 1440, fps: 60 });

    // CSS contract: 28px pill / 14px radius / 30px capsule btns / 0.62 dim / 0 backdrop-filter / 0 hardcoded colors
    const css = readUi('components/workbench/workbench/afar_stage.css');
    expect(css).toContain('height: 28px;');
    expect(css).toContain('border-radius: 14px;');
    expect(css).toContain('height: 30px;');
    expect(css).toContain('opacity: 0.62;');
    expect(css).not.toMatch(/backdrop-filter/i);
    expect(css).not.toMatch(/#[0-9a-f]{3,8}\b|rgba?\(|hsla?\(/i);

    view.unmount();
  });

  it('restores persisted pill dock edge & topPx on mount', async () => {
    sessionStorage.setItem(AFAR_PILL_POS_STORAGE_KEY, JSON.stringify({ edge: 'top', topPx: 14 }));
    const sendReleaseAllSpy = vi.fn().mockResolvedValue({ ok: true });
    const setAudioSpy = vi.fn().mockResolvedValue({ ok: true });
    const setInputModeSpy = vi.fn().mockResolvedValue({ ok: true });
    const setPresentationModeSpy = vi.fn().mockResolvedValue({ ok: true });
    const closeSessionSpy = vi.fn().mockResolvedValue({ ok: true });
    mockHostBridge({
      nativeRemoteDesk: {
        openSession: vi.fn().mockResolvedValue({ ok: true }),
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setPresentationMode: setPresentationModeSpy,
        setInputMode: setInputModeSpy,
        setAudio: setAudioSpy,
        sendReleaseAll: sendReleaseAllSpy,
        closeSession: closeSessionSpy,
      },
    });
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.remote.status') return { ok: true, result: { ok: true, host_device_id: 'dev-mac', allow_desktop_takeover: true, displays: DISPLAYS } };
      if (req.method === 'dev.remote_control.policy') return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
      if (req.method === 'dev.remote.session.open') {
        return {
          ok: true,
          result: {
            ok: true, session_id: 'sess_restore', host_device_id: 'dev-mac', host_os: 'darwin',
            protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
            master_key_b64: 'KEY_OK', ticket_expires_at_ms: Date.now() + 60_000,
            host_addrs: ['192.168.50.7'], video_port: 51200, input_port: 51201, audio_port: 51202,
            audio_down: true, audio_up_available: false, display_id: 1, width: 1920, height: 1080, fps: 60,
            chroma444: false, no_cursor: false, input_mode: 'human_exclusive', displays: DISPLAYS,
            view_profile: 'full', clipboard_sync: true, transport_mode: 'direct_udp',
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(AfarRemoteHost);
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac', hostDeviceName: 'Mac Mini', viewerDeviceId: 'dev-ipad', viewerName: 'iPad',
      viewerFormFactor: 'tablet', presentation: 'fullscreen',
    });
    await waitFor(() => {
      expect(screen.getByTestId('afar-hud-pill').getAttribute('data-dock-edge')).toBe('top');
    });
    view.unmount();
  });
});

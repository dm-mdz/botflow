import { afterEach, describe, expect, it, vi } from 'vitest';
import { VOICE_ERR_MIC_BUSY } from '@botflow/core/state/voice';
import { mapVoiceError } from '../components/chat/voice_session_controller';
import {
  assertControlOnlyRpcAllowed,
  RemoteDeskBridge,
  type RemoteDeskRpcCallDescriptor,
} from '@botflow/core/transport';
import { DM_FRAME_F_SENSITIVE } from '@botflow/core/transport';
import {
  buildAtomicHandBackReq,
  buildMobileCdpScreenshotReq,
  canDispatchCdpFrame,
  isTakeoverTodoKind,
} from '@botflow/core/state/remote';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';

describe('Train 2-3B BF-666 Dual-Track & BF-652 Afar_C FE/Bridge Contracts', () => {
  afterEach(() => {
    remoteDeskStore.reset();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('R-2 & R-3(b): accepts takeover|browser_takeover, builds 5650 w/ peer_id+max_fps:5+max_bytes:65536, enforces 200ms & atomic 5657', () => {
    expect(isTakeoverTodoKind('takeover')).toBe(true);
    expect(isTakeoverTodoKind('browser_takeover')).toBe(true);
    expect(isTakeoverTodoKind('approval')).toBe(false);

    const shot = buildMobileCdpScreenshotReq(43430, 'mrzdeMac-Mini', 'tab_1');
    expect(shot.peer_id).toBe('mrzdeMac-Mini');
    expect('target_device_id' in shot).toBe(false);
    expect(shot.params.max_fps).toBe(5);
    expect(shot.params.max_bytes).toBe(65_536);

    expect(canDispatchCdpFrame(1_000, 1_199)).toBe(false);
    expect(canDispatchCdpFrame(1_000, 1_200)).toBe(true);

    const hb = buildAtomicHandBackReq({ projId: 43430, tabId: 'tab_1', todoId: 'td_tk_9' });
    expect(hb).toEqual({
      proj_id: 43430,
      tab_id: 'tab_1',
      todo_id: 'td_tk_9',
      action: 'hand_back',
      origin: 'mobile_takeover_hud',
      is_human: true,
    });
  });

  it('R-1 & R-3(a): 6436 sends DM_FRAME_F_SENSITIVE (0x04) / /rpc/sensitive, strips master_key_b64, 6437 sends viewer_device_id, blocks 6412 set & 5652/5665 on mobile', async () => {
    const calls: RemoteDeskRpcCallDescriptor[] = [];
    const openNative = vi.fn().mockResolvedValue({ ok: true });
    const releaseAll = vi.fn().mockResolvedValue({ ok: true });
    const closeNative = vi.fn().mockResolvedValue({ ok: true });

    const bridge = new RemoteDeskBridge({
      isControlOnly: () => true,
      getNativeHandle: () => ({
        openSession: openNative,
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio: vi.fn().mockResolvedValue({ ok: true }),
        sendReleaseAll: releaseAll,
        closeSession: closeNative,
      }),
      invokeRpc: async (desc) => {
        calls.push(desc);
        if (desc.linkId === 6436) {
          return {
            ok: true,
            session_id: 'a1b2c3d4e5f60708',
            host_device_id: 'mac-mini-01',
            host_os: 'darwin',
            protocol: 'af_direct_proto_v6',
            cipher: 'chacha20-poly1305',
            hkdf: 'hkdf-sha256',
            master_key_b64: 'SECRET_32B_KEY_DO_NOT_RETAIN_BASE64==',
            ticket_expires_at_ms: Date.now() + 60_000,
            host_addrs: ['192.168.50.7'],
            video_port: 51200,
            input_port: 51201,
            audio_port: 51202,
            audio_down: true,
            audio_up_available: true,
            display_id: 1,
            width: 1920,
            height: 1080,
            fps: 30,
            chroma444: false,
            no_cursor: false,
            input_mode: 'human_exclusive',
            displays: [{ display_id: 1, name: 'Main', width: 2560, height: 1600, is_primary: true }],
            cua_border_state: 'none',
          } as never;
        }
        return { ok: true, closed: true, session_id: 'a1b2c3d4e5f60708' } as never;
      },
    });

    const { session, nativeResult } = await bridge.openSessionAndAttach(
      {
        target_device_id: 'mac-mini-01',
        viewer_device_id: 'iphone-13',
        viewer_name: 'Boss iPhone',
        viewer_form_factor: 'phone',
        display_id: 0,
        max_width: 1920,
        max_height: 1080,
        fps: 30,
        chroma444: false,
        no_cursor: false,
        audio_down: true,
        audio_up: false,
        input_mode: 'human_exclusive',
        force_takeover: false,
      },
      { x: 0, y: 48, width: 390, height: 640 },
    );

    expect(nativeResult.ok).toBe(true);
    expect(calls[0]?.linkId).toBe(6436);
    expect(calls[0]?.sensitive).toBe(true);
    expect(calls[0]?.frameFlags).toBe(DM_FRAME_F_SENSITIVE);
    expect(calls[0]?.endpoint).toBe('/rpc/sensitive');
    expect(calls[0]?.headers['X-BF-Frame-Flags']).toBe('4');
    // master_key_b64 passed to native Z1 and zero-retained in returned session object
    expect(openNative).toHaveBeenCalledTimes(1);
    expect('master_key_b64' in session).toBe(false);
    expect(session.displays[0]?.is_primary).toBe(true);

    await bridge.closeSession({
      target_device_id: 'mac-mini-01',
      session_id: 'a1b2c3d4e5f60708',
      viewer_device_id: 'iphone-13',
      reason: 'user_close',
    });
    expect(calls[1]?.linkId).toBe(6437);
    expect(calls[1]?.params.viewer_device_id).toBe('iphone-13');
    expect(releaseAll).toHaveBeenCalledTimes(1);

    // Control-only blocks 6412 set + 5652 + 5665
    await expect(bridge.setRemoteControlPolicy({ allow_desktop_takeover: true })).rejects.toThrow(
      /MOBILE_POLICY_SET_FORBIDDEN/,
    );
    expect(() => assertControlOnlyRpcAllowed(true, 5652, 'tool.browser.autofill')).toThrow(
      /CONTROL_ONLY_RPC_FORBIDDEN/,
    );
    expect(() => assertControlOnlyRpcAllowed(true, 5665, 'tool.cu.lease.release')).toThrow(
      /CONTROL_ONLY_RPC_FORBIDDEN/,
    );
  });

  it('maps native/C11 BF_VOICE_E_MIC_BUSY (-206007) arbitration contention to Chinese copy', () => {
    expect(mapVoiceError(VOICE_ERR_MIC_BUSY)).toContain('占用');
  });
});

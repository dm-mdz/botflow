import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  assertControlOnlyRpcAllowed,
  DM_FRAME_F_SENSITIVE,
  RemoteDeskBridge,
  type RemoteDeskRpcCallDescriptor,
} from '@botflow/core/transport';
import { VOICE_ERR_MIC_BUSY } from '@botflow/core/state/voice';
import {
  buildAtomicHandBackReq,
  buildMobileCdpScreenshotReq,
  canDispatchCdpFrame,
  isTakeoverTodoKind,
} from '@botflow/core/state/remote';
import type { NativeHttpRequest } from '../rpc/host_bridge_types';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';

describe('T1-FE-S1B §3.5 RemoteDesk Sensitive RPC (6436/6437/5657) & Takeover Security Contracts', () => {
  afterEach(() => {
    remoteDeskStore.reset();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('enforces takeover todo kinds, 5650 screenshot cap (peer_id, 5fps, 64KiB), 200ms frame lock & atomic 5657 hand-back', () => {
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

  it('6436 sends DM_FRAME_F_SENSITIVE (0x04) / /rpc/sensitive, scrubs master_key_b64, 6437 sends viewer_device_id, blocks 6412/5652/5665 on mobile', async () => {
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
    expect(openNative).toHaveBeenCalledTimes(1);
    expect('master_key_b64' in session).toBe(false);
    expect(JSON.stringify(session)).not.toContain('SECRET_32B_KEY_DO_NOT_RETAIN_BASE64==');

    await bridge.closeSession({
      target_device_id: 'mac-mini-01',
      session_id: 'a1b2c3d4e5f60708',
      viewer_device_id: 'iphone-13',
      reason: 'user_close',
    });
    expect(calls[1]?.linkId).toBe(6437);
    expect(calls[1]?.params.viewer_device_id).toBe('iphone-13');
    expect(releaseAll).toHaveBeenCalledTimes(1);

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

  it('BF-867: audio arbitration offloaded to core VOICE_ERR_MIC_BUSY (-206007) & remoteDeskStore audioUp state', () => {
    expect(VOICE_ERR_MIC_BUSY).toBe(-206007);
    remoteDeskStore.state = {
      ...remoteDeskStore.state,
      afarSessionId: 'afar-audio-1',
    };
    remoteDeskStore.audioUp = true;
    expect(Boolean(remoteDeskStore.state.afarSessionId && remoteDeskStore.audioUp)).toBe(true);
    remoteDeskStore.reset();
    expect(Boolean(remoteDeskStore.state.afarSessionId && remoteDeskStore.audioUp)).toBe(false);
  });

  it('remoteDeskStore escalates to Afar via sensitive 6436, tracks CUA paused_human/auto_exited, and runs atomic 5657 hand-back (0 5653)', async () => {
    const rpcCalls: Array<{
      url: string;
      headers: Record<string, string>;
      sensitive?: boolean;
      linkId: number;
      method: string;
      params: Record<string, unknown>;
    }> = [];
    (window as unknown as { bfHost: unknown }).bfHost = {
      isControlOnly: true,
      nativeHttpRequest: async (req: NativeHttpRequest) => {
        const rawBytes = Uint8Array.from(atob(req.bodyBase64 ?? ''), (c) => c.charCodeAt(0));
        const parsed = JSON.parse(new TextDecoder().decode(rawBytes)) as {
          linkId: number;
          method: string;
          params: Record<string, unknown>;
        };
        rpcCalls.push({
          url: req.url,
          headers: req.headers ?? {},
          sensitive: req.sensitive,
          linkId: parsed.linkId,
          method: parsed.method,
          params: parsed.params,
        });
        let result: Record<string, unknown> = { ok: true, todo_id: 'td_tk_1', proj_id: 43430, action: 'hand_back' };
        if (parsed.linkId === 6440) {
          result = {
            ok: true,
            host_device_id: 'mac-mini-01',
            allow_desktop_takeover: true,
            displays: [{ display_id: 1, name: 'Main', width: 2560, height: 1600, is_primary: true }],
          };
        } else if (parsed.linkId === 6412) {
          result = { ok: true, allow_desktop_takeover: true };
        } else if (parsed.linkId === 6436) {
          result = {
            ok: true,
            session_id: 'feedface00112233',
            host_device_id: 'mac-mini-01',
            host_os: 'darwin',
            protocol: 'af_direct_proto_v6',
            cipher: 'chacha20-poly1305',
            hkdf: 'hkdf-sha256',
            master_key_b64: 'TEMP_KEY_ZERO_RETAIN',
            ticket_expires_at_ms: Date.now() + 60_000,
            host_addrs: ['192.168.50.7'],
            video_port: 51200,
            input_port: 51201,
            audio_port: 51202,
            audio_down: true,
            audio_up_available: false,
            display_id: 1,
            width: 1920,
            height: 1080,
            fps: 30,
            chroma444: false,
            no_cursor: false,
            input_mode: 'human_exclusive',
            displays: [{ display_id: 1, name: 'Main', width: 2560, height: 1600, is_primary: true }],
            cua_border_state: 'none',
          };
        }
        return { ok: true, status: 200, bodyText: JSON.stringify({ ok: true, result }) };
      },
      nativeRemoteDesk: {
        openSession: vi.fn().mockResolvedValue({ ok: true }),
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio: vi.fn().mockResolvedValue({ ok: true }),
        sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
        closeSession: vi.fn().mockResolvedValue({ ok: true }),
      },
    };

    remoteDeskStore.beginCdpTakeover({
      projId: 43430,
      tabId: 'tab_1',
      todoId: 'td_tk_1',
      peerId: 'mac-mini-01',
      hostDeviceName: 'Mac Mini',
      reason: 'captcha',
    });
    const escalated = await remoteDeskStore.escalateToAfar(
      {
        target_device_id: 'mac-mini-01',
        viewer_device_id: 'iphone-13',
        viewer_name: 'Boss iPhone',
        viewer_form_factor: 'phone',
        display_id: 1,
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
    expect(escalated.ok).toBe(true);
    expect(remoteDeskStore.state.transport).toBe('afar_hevc');
    expect(JSON.stringify(remoteDeskStore.state)).not.toContain('TEMP_KEY_ZERO_RETAIN');

    remoteDeskStore.ingestToolStatePush({
      kind: 'cua_border_state',
      cua_border_state: 'paused_human',
      control_mode: 'foreground',
      proj_id: 43430,
      bot_id: 93686,
      preempt_count: 1,
      retry_base_sec: 3,
      retry_delay_ms: 3000,
      next_retry_at_ms: Date.now() + 3000,
      auto_exited: false,
      reason: '',
    });
    expect(remoteDeskStore.state.cuaBorderState).toBe('paused_human');

    remoteDeskStore.ingestToolStatePush({
      kind: 'cua_border_state',
      cua_border_state: 'none',
      control_mode: 'foreground',
      proj_id: 43430,
      bot_id: 93686,
      preempt_count: 4,
      retry_base_sec: 3,
      retry_delay_ms: 0,
      next_retry_at_ms: 0,
      auto_exited: true,
      reason: 'HUMAN_PREEMPTED_EXIT',
    });
    expect(remoteDeskStore.state.cuaAutoExited).toBe(true);

    await remoteDeskStore.handBackTakeover('iphone-13');
    expect(remoteDeskStore.state.transport).toBe('idle');
    expect(
      rpcCalls.some(
        (c) =>
          c.linkId === 6436 &&
          c.url.endsWith('/rpc/sensitive') &&
          c.sensitive === true &&
          c.headers['X-BF-Frame-Flags'] === '4',
      ),
    ).toBe(true);
    expect(rpcCalls.some((c) => c.linkId === 6437 && c.params.viewer_device_id === 'iphone-13')).toBe(true);
    expect(
      rpcCalls.some(
        (c) => c.linkId === 5657 && c.params.action === 'hand_back' && c.params.todo_id === 'td_tk_1',
      ),
    ).toBe(true);
    expect(rpcCalls.some((c) => c.linkId === 5653)).toBe(false);
  });
});

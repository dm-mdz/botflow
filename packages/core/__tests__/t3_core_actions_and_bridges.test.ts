import { describe, expect, it, vi } from 'vitest';
import {
  BOT_MEMORY_GET_LINK_ID,
  BOT_MEMORY_MAX_CODEPOINTS,
  BOT_MEMORY_SET_LINK_ID,
  BOT_UPDATE_LINK_ID,
  buildBotMemoryGetReq,
  buildBotMemorySetReq,
  countUnicodeCodePoints,
  executeBotAvatarUpdate,
  executeBotMemoryGet,
  executeBotMemorySet,
  validateBotMemoryInput,
} from '../state/workspace';
import {
  buildVoiceAsrConfigSetDescriptor,
  buildVoiceTranscribeReq,
  mergeVoiceTextAtCursor,
  validateVoiceTranscribePayload,
  VOICE_ASR_CONFIG_GET_LINK_ID,
  VOICE_ASR_CONFIG_SET_LINK_ID,
  VOICE_ASR_LOCAL_MAX_BYTES,
  VOICE_ASR_PEER_MAX_BYTES,
  VOICE_ASR_SENSITIVE_FLAG,
  VOICE_ASR_TEST_LINK_ID,
  VOICE_ASR_TRANSCRIBE_LINK_ID,
} from '../state/voice';
import {
  createRemoteMediaLifecycleController,
  EMERGENCY_KILL_MAX_LATENCY_MS,
  REMOTE_MEDIA_ABORT_OPCODE,
} from '../state/remote';
import {
  buildMobileBridgeCapabilitySnapshot,
  CANONICAL_MOBILE_BRIDGE_OPS,
  createMobileSixBridgeClient,
  createUnifiedHostBridge,
  normalizeMobileBridgeResult,
  RemoteDeskBridge,
} from '../transport';
import {
  evaluateMobileBridgeCapability,
  evaluateMobileRpcCapability,
  evaluateMobileTerminalCapability,
  MOBILE_DENIED_LINK_IDS,
  SENSITIVE_ONLY_LINK_IDS,
} from '../viewmodels';

describe('Train 3 T3-S1 Core Actions (ACT-12, ACT-19, ACT-21)', () => {
  it('ACT-12: 5915/5916 bot memory validation (4000 codepoints) and 5900 diff-only Tier-1 avatar update', async () => {
    expect(BOT_MEMORY_GET_LINK_ID).toBe(5915);
    expect(BOT_MEMORY_SET_LINK_ID).toBe(5916);
    expect(BOT_UPDATE_LINK_ID).toBe(5900);
    expect(countUnicodeCodePoints('你好😀')).toBe(3);

    expect(validateBotMemoryInput('bot', 'ok', 0).errorCode).toBe('INVALID_BOT_ID');
    expect(validateBotMemoryInput('global', 'bad\u0000byte').errorCode).toBe('MEMORY_CONTAINS_NUL');
    expect(validateBotMemoryInput('bot', 'a'.repeat(BOT_MEMORY_MAX_CODEPOINTS + 1), 7).errorCode).toBe('MEMORY_TOO_LONG');
    expect(buildBotMemoryGetReq('bot', 7)).toEqual({ scope: 'bot', bot_id: 7 });
    expect(buildBotMemorySetReq('bot', 'hello', { botId: 7, projId: 2 })).toEqual({
      scope: 'bot',
      bot_id: 7,
      content: 'hello',
      proj_id: 2,
    });

    const calls: Array<{ method: string; params: Record<string, unknown> }> = [];
    const invoke = async <T,>(method: 'chat.mem.get' | 'chat.mem.set' | 'chat.bot.update', params: Record<string, unknown>) => {
      calls.push({ method, params });
      if (method === 'chat.mem.get') return { scope: 'bot', bot_id: 7, content: 'persisted-mem', updated_ms: 1234 } as T;
      return { ok: true, content: params.content ?? '' } as T;
    };

    const got = await executeBotMemoryGet(invoke, 'bot', 7);
    expect(got.content).toBe('persisted-mem');
    expect(got.codePointCount).toBe(13);

    const saved = await executeBotMemorySet(invoke, 'bot', 'updated-mem', { botId: 7 });
    expect(saved.content).toBe('updated-mem');

    // Unchanged avatar skips 5900 wire call
    const skipped = await executeBotAvatarUpdate(invoke, 7, { avatarJson: '{"hat":"cap"}', model: 'm1' }, '{"hat":"cap"}');
    expect(skipped.skipped).toBe(true);

    // Changed avatar emits ONLY diff-only avatar_json (never clobbers vendor/model)
    const updated = await executeBotAvatarUpdate(invoke, 7, { avatarJson: '{"hat":"cap"}', model: 'm1' }, '{"hat":"beret"}');
    expect(updated.skipped).toBe(false);
    expect(updated.changedWireKeys).toEqual(['avatar_json']);
    expect(calls[calls.length - 1]).toEqual({
      method: 'chat.bot.update',
      params: { id: 7, bot_id: 7, avatar_json: '{"hat":"beret"}' },
    });
  });

  it('ACT-19: 6412 get-only on mobile, 6436[0x04]-6440, <100ms emergencyKill, inactive retain vs paused kill, generation/target race guard', async () => {
    const dispatched: Array<{ method: string; linkId: number; sensitive: boolean; frameFlags: number }> = [];
    const bridge = new RemoteDeskBridge({
      isControlOnly: () => true,
      invokeRpc: async (desc) => {
        dispatched.push({
          method: desc.method,
          linkId: desc.linkId,
          sensitive: desc.sensitive,
          frameFlags: desc.frameFlags,
        });
        return {
          ok: true,
          allow_desktop_takeover: true,
          session_id: 'sess-19',
          protocol: 'af_direct_proto_v6',
          master_key_b64: 'secret-key-wiped',
          ticket_expires_at_ms: Date.now() + 60_000,
          host_addrs: ['127.0.0.1'],
          video_port: 1,
          input_port: 2,
          audio_port: 3,
          width: 1920,
          height: 1080,
          fps: 30,
          audio_down: true,
          audio_up_available: false,
          input_mode: 'human_exclusive',
          displays: [],
          display_id: 0,
        } as never;
      },
      getNativeHandle: () => ({
        openSession: async () => ({ ok: true }),
        updateBounds: async () => undefined,
        setInputMode: async () => ({ ok: true }),
        setAudio: async () => ({ ok: true }),
        sendReleaseAll: async () => ({ ok: true }),
        closeSession: async () => ({ ok: true }),
      }),
    });

    await bridge.getRemoteControlPolicy('dev-host');
    await expect(bridge.setRemoteControlPolicy({ allow_desktop_takeover: true })).rejects.toThrow('MOBILE_POLICY_SET_FORBIDDEN');
    const opened = await bridge.openSessionAndAttach(
      {
        target_device_id: 'dev-host',
        viewer_device_id: 'dev-mob',
        viewer_name: 'iPhone',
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
      { x: 0, y: 0, width: 390, height: 844 },
    );
    expect(opened.nativeResult.ok).toBe(true);
    expect('master_key_b64' in opened.session).toBe(false);
    expect(dispatched.some((d) => d.linkId === 6436 && d.sensitive && d.frameFlags === 0x04)).toBe(true);

    // Lifecycle & generation/target race guard
    const aborts: Array<{ opcode: number; sid: string }> = [];
    const detaches: string[] = [];
    const ctrl = createRemoteMediaLifecycleController({
      sendAbortPacket: (opcode, sid) => aborts.push({ opcode, sid }),
      detachSurface: (sid) => detaches.push(sid),
    });
    const attA = ctrl.beginAttempt('dev-A');
    const attB = ctrl.beginAttempt('dev-B'); // supersedes dev-A
    expect(ctrl.isCurrentAttempt(attA)).toBe(false);
    expect(ctrl.attach('sess-A', attA)).toBe(false); // stale generation rejected!
    expect(ctrl.isCurrentAttempt(attB)).toBe(true);
    expect(ctrl.attach('sess-B', attB)).toBe(true);

    // inactive MUST retain active session (0 kill); paused MUST kill < 100ms with 0x04 abort
    expect(ctrl.onAppLifecycle('inactive')).toBeNull();
    expect(ctrl.isActive()).toBe(true);
    const killReceipt = ctrl.onAppLifecycle('paused');
    expect(killReceipt?.killed).toBe(true);
    expect(killReceipt?.opcodeSent).toBe(REMOTE_MEDIA_ABORT_OPCODE);
    expect((killReceipt?.elapsedMs ?? 999)).toBeLessThan(EMERGENCY_KILL_MAX_LATENCY_MS);
    expect(ctrl.isActive()).toBe(false);
    expect(aborts).toEqual([{ opcode: 0x04, sid: 'sess-B' }]);
    expect(detaches).toEqual(['sess-B']);
  });

  it('ACT-21: 5720-5723 1 MiB PEER cap, 5721 0x04 sensitive flag, and cursor-preserving draft merge', () => {
    expect(VOICE_ASR_CONFIG_GET_LINK_ID).toBe(5720);
    expect(VOICE_ASR_CONFIG_SET_LINK_ID).toBe(5721);
    expect(VOICE_ASR_TEST_LINK_ID).toBe(5722);
    expect(VOICE_ASR_TRANSCRIBE_LINK_ID).toBe(5723);

    const smallB64 = Buffer.alloc(1024, 1).toString('base64');
    const overPeerB64 = Buffer.alloc(VOICE_ASR_PEER_MAX_BYTES + 128, 1).toString('base64');
    expect(validateVoiceTranscribePayload(smallB64, true).ok).toBe(true);
    expect(validateVoiceTranscribePayload(overPeerB64, true).errorCode).toBe('PAYLOAD_EXCEEDS_PEER_1MIB');
    expect(validateVoiceTranscribePayload(overPeerB64, false).maxBytes).toBe(VOICE_ASR_LOCAL_MAX_BYTES);
    expect(validateVoiceTranscribePayload(overPeerB64, false).ok).toBe(true);
    expect(() => buildVoiceTranscribeReq({ audioB64: overPeerB64 }, true)).toThrow('PAYLOAD_EXCEEDS_PEER_1MIB');

    const cfgDesc = buildVoiceAsrConfigSetDescriptor({ enabled: true, api_key: 'k' });
    expect(cfgDesc.sensitive).toBe(true);
    expect(cfgDesc.frameFlags).toBe(VOICE_ASR_SENSITIVE_FLAG);

    const midInsert = mergeVoiceTextAtCursor('hello world', 'voice', 5, 5);
    expect(midInsert.text).toBe('hello voice world');
  });
});

describe('Train 3 T3-S1 6-Bridge Transport Contract & Pure L2 mobile_capability_vm (TC-BRD-03-R2)', () => {
  it('distinguishes unsupported_on_host vs permission_denied with ZERO fake {ok:true} fallback', async () => {
    expect(CANONICAL_MOBILE_BRIDGE_OPS).toHaveLength(6);

    // Non-object / undefined raw return MUST NEVER coerce to { ok: true }
    expect(normalizeMobileBridgeResult('system.share', undefined).ok).toBe(false);
    expect(normalizeMobileBridgeResult('system.share', 'ok').ok).toBe(false);
    expect(normalizeMobileBridgeResult('qr.scan', { ok: false, error: 'camera permission denied' })).toMatchObject({
      ok: false,
      errorCode: 'permission_denied',
      recoverableAction: 'open_os_settings',
    });
    expect(normalizeMobileBridgeResult('qr.scan', { ok: false, code: 'UNSUPPORTED_ON_HOST' })).toMatchObject({
      ok: false,
      errorCode: 'unsupported_on_host',
      recoverableAction: 'manual_pair_code',
    });

    // Host without 6 bridges: every op fails closed with unsupported_on_host
    const emptyClient = createMobileSixBridgeClient({ hostPlatform: 'web' });
    expect((await emptyClient.scanQr()).ok).toBe(false);
    expect((await emptyClient.pickAndUploadMedia({ uploadUrl: 'http://127.0.0.1/file/upload' })).ok).toBe(false);
    expect((await emptyClient.shareSystem({ kind: 'bot', title: 'B' })).ok).toBe(false);
    expect((await emptyClient.notifyLocal({ id: '1', title: 'T', body: 'B' })).ok).toBe(false);
    expect((await emptyClient.getNetworkType()).ok).toBe(false);
    expect(emptyClient.subscribeLifecycleState(() => {}).errorCode).toBe('unsupported_on_host');

    // Unified host bridge also refuses non-object haptic / missing preview with unsupported_on_host
    const unified = createUnifiedHostBridge({ hostPlatform: 'ios', triggerHaptic: async () => (undefined as never) });
    const hap = await unified.triggerHaptic('light');
    expect(hap.ok).toBe(false);
    expect(hap.errorCode).toBe('host_error');

    // Host with 6 bridges: expired QR (>300s) fails closed; web upload pretending to be native picker fails closed; permission_denied preserved
    const lifeCb = vi.fn();
    let emitLife: ((s: string) => void) | null = null;
    const richClient = createMobileSixBridgeClient({
      hostPlatform: 'ios',
      isControlOnly: true,
      mobileSixBridges: {
        scanQr: async () => ({ ok: true, rawText: 'bf-pair://tok', expiresAtMs: 1_000 }),
        pickAndUploadMedia: async () => ({ ok: true, path: '/tmp/a.png', nativePickerUsed: false }),
        shareSystem: async () => ({ ok: false, error: 'permission_denied by user' }),
        notifyLocal: async () => ({ ok: true }),
        getNetworkType: async () => ({ ok: true, networkType: 'wifi' }),
        onLifecycleState: (cb) => { emitLife = cb; return () => { emitLife = null; }; },
      },
    });
    const expiredQr = await richClient.scanQr(2_000);
    expect(expiredQr.ok).toBe(false);
    if (!expiredQr.ok) expect(expiredQr.errorCode).toBe('expired_ticket');

    const fakeNativePick = await richClient.pickAndUploadMedia({ uploadUrl: 'http://127.0.0.1/file/upload' });
    expect(fakeNativePick.ok).toBe(false);
    if (!fakeNativePick.ok) expect(fakeNativePick.errorCode).toBe('invalid_payload');

    const deniedShare = await richClient.shareSystem({ kind: 'bot', title: 'Bot' });
    expect(deniedShare.ok).toBe(false);
    if (!deniedShare.ok) expect(deniedShare.errorCode).toBe('permission_denied');

    const netRes = await richClient.getNetworkType();
    expect(netRes.ok).toBe(true);
    if (netRes.ok) expect(netRes.data.networkType).toBe('wifi');

    const sub = richClient.subscribeLifecycleState(lifeCb);
    expect(sub.ok).toBe(true);
    emitLife?.('inactive');
    emitLife?.('paused');
    expect(lifeCb).toHaveBeenCalledWith('inactive');
    expect(lifeCb).toHaveBeenCalledWith('paused');
    sub.unsubscribe();

    // Pure L2 mobile_capability_vm takes pure snapshot (0 direct host calls!)
    const snap = buildMobileBridgeCapabilitySnapshot({
      hostPlatform: 'android',
      mobileSixBridges: { getNetworkType: async () => ({ ok: true, networkType: 'wifi' }) },
    });
    expect(evaluateMobileBridgeCapability(snap, 'system.networkType')).toMatchObject({ status: 'available', allowed: true });
    expect(evaluateMobileBridgeCapability(snap, 'qr.scan')).toMatchObject({
      status: 'unsupported_on_host',
      allowed: false,
      fallbackAction: 'manual_pair_code',
    });
    expect(evaluateMobileBridgeCapability(snap, 'system.networkType', { permissionDenied: true })).toMatchObject({
      status: 'permission_denied',
      allowed: false,
      fallbackAction: 'open_os_settings',
    });
  });

  it('TC-BRD-03-R2: enforces 3-tier DM_ROLE_MOBILE capability matrix in pure L2 VM', () => {
    const mobileAuthed = { isMobileRole: true, isAuthenticated: true, allowDesktopTakeover: false };
    expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: 6427 }).allowed).toBe(true);
    expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: 6412, action: 'get' }).allowed).toBe(true);
    expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: 6412, action: 'set' }).allowed).toBe(false);
    expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: 5910, targetConvKind: 'dm_bot', senderType: 'human' }).allowed).toBe(false);
    for (const lid of MOBILE_DENIED_LINK_IDS) {
      expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: lid }).allowed).toBe(false);
    }
    for (const lid of SENSITIVE_ONLY_LINK_IDS) {
      expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: lid, viaSensitiveChannel: false }).allowed).toBe(false);
      expect(evaluateMobileRpcCapability(mobileAuthed, { linkId: lid, viaSensitiveChannel: true }).allowed).toBe(true);
    }
    expect(evaluateMobileTerminalCapability(mobileAuthed, 'tool.term.open').allowed).toBe(false);
    expect(evaluateMobileTerminalCapability(mobileAuthed, 'tool.term.close').allowed).toBe(true);
    expect(evaluateMobileTerminalCapability({ ...mobileAuthed, allowDesktopTakeover: true }, 'tool.term.open').allowed).toBe(true);
  });
});

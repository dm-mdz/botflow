/**
 * Pure-Node (0 DOM) unit tests in @botflow/core covering:
 * - T2 Hard-Lock TMR-01: event-driven primary_redirector (0 setInterval)
 * - L0 Transport pair_qr: fail-closed Ed25519 verifySignature + role_tier=1 + 300s expiry
 * - L1 Remote remote_media_lifecycle: emergencyKill <100ms + 0x04 + inactive/paused privacy
 * - L1 Chat send_message: resolveDeliveryMode + BF_CHAT_E_QUEUE_FULL (-207012)
 */
import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  PAIR_QR_MAX_AGE_MS,
  RpcError,
  buildPairQrCanonicalMessage,
  verifyPairQrPayload,
} from '../transport';
import { createFollowerPollController } from '../state/cluster';
import {
  EMERGENCY_KILL_MAX_LATENCY_MS,
  REMOTE_MEDIA_ABORT_OPCODE,
  createRemoteMediaLifecycleController,
} from '../state/remote';
import {
  BF_CHAT_E_QUEUE_FULL,
  isChatQueueFullError,
  resolveDeliveryMode,
} from '../state/chat';
import { extractRpcErrorCode, isRpcErrorLike } from '../contracts';

describe('@botflow/core pure-Node T2 hard-lock & TC-CUT-04 core modules', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('primary_redirector (TMR-01): 0 setInterval calls and strict event-driven trigger/error isolation', async () => {
    const spy = vi.spyOn(globalThis, 'setInterval');
    let eligible = true;
    let hidden = false;
    let count = 0;
    const errs: unknown[] = [];

    const ctrl = createFollowerPollController({
      isEligible: () => eligible,
      isHidden: () => hidden,
      onPollTick: () => {
        count += 1;
        if (count === 1) throw new Error('sync_boom');
        if (count === 2) return Promise.reject(new Error('async_boom'));
        return undefined;
      },
      onPollError: (e) => errs.push(e),
    });

    ctrl.start();
    expect(ctrl.isRunning()).toBe(true);
    expect(spy).toHaveBeenCalledTimes(0);

    ctrl.triggerNow();
    ctrl.triggerNow();
    await Promise.resolve();
    ctrl.triggerNow();
    expect(count).toBe(3);
    expect(errs).toHaveLength(2);

    ctrl.setHidden(true);
    expect(ctrl.isRunning()).toBe(false);
    ctrl.triggerNow();
    expect(count).toBe(3);

    ctrl.setHidden(false);
    eligible = false;
    ctrl.sync();
    expect(ctrl.isRunning()).toBe(false);
    ctrl.restart();
    expect(ctrl.isRunning()).toBe(false);
    ctrl.stop();
  });

  it('pair_qr: enforces role_tier=1, 300s expiry, and fail-closed Ed25519 signature verification', async () => {
    const t0 = 1_760_000_000_000;
    const raw = {
      version: 1,
      host: '192.168.50.7',
      port: 41688,
      token: 'tok-qr',
      device_id: 'dev-1',
      role_tier: 1,
      issued_at_ms: t0,
      expires_at_ms: t0 + PAIR_QR_MAX_AGE_MS,
      spki_fingerprint: 'sha256:1234',
      pubkey_b64: 'pk',
      signature_b64: 'sig',
    };
    const msg = buildPairQrCanonicalMessage({
      host: raw.host,
      port: raw.port,
      deviceId: raw.device_id,
      roleTier: raw.role_tier,
      issuedAtMs: raw.issued_at_ms,
      expiresAtMs: raw.expires_at_ms,
      spkiFingerprint: raw.spki_fingerprint,
    });
    const ok = await verifyPairQrPayload(raw, t0 + 300_000, (m, s, p) => m === msg && s === 'sig' && p === 'pk');
    expect(ok.ok).toBe(true);
    const expired = await verifyPairQrPayload(raw, t0 + 300_001, () => true);
    expect(expired.ok).toBe(false);
    const badSig = await verifyPairQrPayload(raw, t0 + 1000, () => false);
    expect(badSig.ok).toBe(false);
    const noCb = await verifyPairQrPayload(raw, t0 + 1000);
    expect(noCb.ok).toBe(false);
  });

  it('remote_media_lifecycle: emergencyKill <100ms + 0x04; inactive keeps alive vs paused kills', () => {
    const sent: number[] = [];
    const detached: string[] = [];
    const ctrl = createRemoteMediaLifecycleController({
      sendAbortPacket: (op) => sent.push(op),
      detachSurface: (sid) => detached.push(sid),
    });
    ctrl.attach('s-1');
    expect(ctrl.onAppLifecycle('inactive')).toBeNull();
    expect(ctrl.isActive()).toBe(true);
    const r = ctrl.onAppLifecycle('paused');
    expect(r?.killed).toBe(true);
    expect(r?.opcodeSent).toBe(REMOTE_MEDIA_ABORT_OPCODE);
    expect(r?.elapsedMs).toBeLessThan(EMERGENCY_KILL_MAX_LATENCY_MS);
    expect(sent).toEqual([0x04]);
    expect(detached).toEqual(['s-1']);
  });

  it('resolveDeliveryMode & RpcErrorLike duck-typing across L0/L3 contract boundary', () => {
    expect(resolveDeliveryMode({ intent: 'steer', isStreaming: true, isRemoteExec: false })).toBe('steer');
    expect(resolveDeliveryMode({ intent: 'steer', isStreaming: true, isRemoteExec: true })).toBe('queue');
    expect(resolveDeliveryMode({ intent: 'auto', isStreaming: true })).toBe('auto');
    const err = new RpcError('chat.msg.send', {
      code: BF_CHAT_E_QUEUE_FULL,
      name: 'BF_CHAT_E_QUEUE_FULL',
      message: 'queue full',
    });
    expect(isRpcErrorLike(err)).toBe(true);
    expect(extractRpcErrorCode(err)).toBe(-207012);
    expect(isChatQueueFullError(err)).toBe(true);
  });
});

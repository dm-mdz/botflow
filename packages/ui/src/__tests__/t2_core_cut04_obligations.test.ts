/**
 * T2-M05B / TC-CUT-04: Active TS Vitest coverage for ALL 7/7 retired-Dart runtime obligations
 * (aligned 1:1 with FE_V3_T6_CASES_R3.md T2-M05B & PHONE_CASES.md:36).
 *
 * Obligation Ledger:
 *  1) QR verifySignature fail-closed + 300s expiry       -> @botflow/core/transport (verifyPairQrPayload)
 *  2) Remote emergencyKill <100ms + 0x04 + inactive/paused -> @botflow/core/state/remote (createRemoteMediaLifecycleController)
 *  3) task.create C11 wire keys bot_id/desc/id           -> bindings/tasks_rpc_ops.ts (createTaskRpc)
 *  4) SyncRefreshScheduler hidden-pause vs dispose        -> bindings/sync_refresh_coordinator.ts (SyncRefreshScheduler)
 *  5) WS_DISCONNECT 60s coalescing + totalSuppressed     -> lib/client_diag_ring.ts (clientDiagRing)
 *  6) resolveDeliveryMode steer vs auto + -207012        -> @botflow/core/state/chat (resolveDeliveryMode, isChatQueueFullError)
 *  7) bf662 cross-host draftsByConv lossless migration   -> bindings/drafts.svelte.ts (draftsStore.restoreMigratedDraft)
 */
import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  PAIR_QR_MAX_AGE_MS,
  RpcError,
  buildPairQrCanonicalMessage,
  verifyPairQrPayload,
} from '@botflow/core/transport';
import {
  EMERGENCY_KILL_MAX_LATENCY_MS,
  REMOTE_MEDIA_ABORT_OPCODE,
  createRemoteMediaLifecycleController,
} from '@botflow/core/state/remote';
import {
  BF_CHAT_E_QUEUE_FULL,
  isChatQueueFullError,
  resolveDeliveryMode,
} from '@botflow/core/state/chat';
import { createFollowerPollController } from '@botflow/core/state/cluster';
import { isRpcErrorLike } from '@botflow/core/contracts';
import { rpcClient } from '../rpc/client';
import { createTaskRpc } from '../bindings/tasks_rpc_ops';
import { draftsStore } from '../bindings/drafts.svelte';
import { SyncRefreshScheduler } from '../bindings/sync_refresh_coordinator';
import { clientDiagRing } from '../lib/client_diag_ring';

describe('T2-M05B / TC-CUT-04: 7/7 Retired-Dart Runtime Obligations in Active TS Vitest', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    clientDiagRing.reset();
    draftsStore.clearAll();
  });

  it('Obligation #1 (primary_connector): QR verifySignature is fail-closed, enforces role_tier=1 & exact 300s expiry', async () => {
    const issuedAtMs = 1_760_000_000_000;
    const expiresAtMs = issuedAtMs + PAIR_QR_MAX_AGE_MS;
    const baseQr = {
      version: 1,
      host: '192.168.50.7',
      port: 41688,
      token: 'ephemeral-token-01',
      device_id: 'dev-mac-primary',
      role_tier: 1,
      issued_at_ms: issuedAtMs,
      expires_at_ms: expiresAtMs,
      spki_fingerprint: 'sha256:abcdef0123456789',
      pubkey_b64: 'MCowBQYDK2VwAyEAtestpubkey',
      signature_b64: 'valid-ed25519-sig',
    };
    const expectedCanonical = buildPairQrCanonicalMessage({
      host: baseQr.host,
      port: baseQr.port,
      deviceId: baseQr.device_id,
      roleTier: baseQr.role_tier,
      issuedAtMs,
      expiresAtMs,
      spkiFingerprint: baseQr.spki_fingerprint,
    });

    // Positive at exact 300s boundary (300_000ms)
    const okRes = await verifyPairQrPayload(
      JSON.stringify(baseQr),
      issuedAtMs + 300_000,
      (msg, sig, pk) => msg === expectedCanonical && sig === baseQr.signature_b64 && pk === baseQr.pubkey_b64,
    );
    expect(okRes.ok).toBe(true);
    if (okRes.ok) {
      expect(okRes.payload.roleTier).toBe(1);
      expect(okRes.payload.deviceId).toBe('dev-mac-primary');
    }

    // Negative 1: 300s + 1ms MUST reject as expired
    const expiredRes = await verifyPairQrPayload(baseQr, issuedAtMs + 300_001, () => true);
    expect(expiredRes.ok).toBe(false);
    if (!expiredRes.ok) expect(expiredRes.reason).toBe('expired');

    // Negative 2: invalid Ed25519 signature MUST fail-closed
    const badSig = await verifyPairQrPayload(baseQr, issuedAtMs + 1_000, () => false);
    expect(badSig.ok).toBe(false);
    if (!badSig.ok) expect(badSig.reason).toBe('signature_invalid');

    // Negative 3: missing or throwing verifier MUST fail-closed
    const noVerifier = await verifyPairQrPayload(baseQr, issuedAtMs + 1_000, undefined);
    expect(noVerifier.ok).toBe(false);
    if (!noVerifier.ok) expect(noVerifier.reason).toBe('verifier_error');

    const throwVerifier = await verifyPairQrPayload(baseQr, issuedAtMs + 1_000, () => {
      throw new Error('ed25519_verify_exception');
    });
    expect(throwVerifier.ok).toBe(false);
    if (!throwVerifier.ok) expect(throwVerifier.reason).toBe('verifier_error');

    // Negative 4: wrong role_tier != 1 MUST reject
    const wrongRole = await verifyPairQrPayload({ ...baseQr, role_tier: 2 }, issuedAtMs + 1_000, () => true);
    expect(wrongRole.ok).toBe(false);
    if (!wrongRole.ok) expect(wrongRole.reason).toBe('invalid_role_tier');
  });

  it('Obligation #2 (remote_media_controller): emergencyKill emits 0x04 in <100ms; inactive preserves vs paused kills', () => {
    const aborts: Array<{ opcode: number; sessionId: string }> = [];
    const detached: string[] = [];

    const ctrl = createRemoteMediaLifecycleController({
      sendAbortPacket: (opcode, sessionId) => aborts.push({ opcode, sessionId }),
      detachSurface: (sessionId) => detached.push(sessionId),
    });

    ctrl.attach('sess-remote-42');
    expect(ctrl.isActive()).toBe(true);

    // App 'inactive' (e.g. control center / switcher glimpse) MUST NOT kill
    const inactiveReceipt = ctrl.onAppLifecycle('inactive');
    expect(inactiveReceipt).toBeNull();
    expect(ctrl.isActive()).toBe(true);
    expect(aborts).toHaveLength(0);

    // App 'paused' (backgrounded) MUST kill immediately for privacy with 0x04
    const pausedReceipt = ctrl.onAppLifecycle('paused');
    expect(pausedReceipt).not.toBeNull();
    expect(pausedReceipt?.killed).toBe(true);
    expect(pausedReceipt?.opcodeSent).toBe(REMOTE_MEDIA_ABORT_OPCODE);
    expect(pausedReceipt?.opcodeSent).toBe(0x04);
    expect(pausedReceipt?.elapsedMs).toBeLessThan(EMERGENCY_KILL_MAX_LATENCY_MS);
    expect(ctrl.isActive()).toBe(false);
    expect(detached).toEqual(['sess-remote-42']);

    // Direct emergencyKill on active session MUST complete synchronously <100ms
    ctrl.attach('sess-remote-99');
    const killReceipt = ctrl.emergencyKill('panic_button');
    expect(killReceipt.killed).toBe(true);
    expect(killReceipt.opcodeSent).toBe(0x04);
    expect(killReceipt.elapsedMs).toBeLessThan(100);
    expect(ctrl.isActive()).toBe(false);
    expect(aborts).toEqual([
      { opcode: 0x04, sessionId: 'sess-remote-42' },
      { opcode: 0x04, sessionId: 'sess-remote-99' },
    ]);
  });

  it('Obligation #3 (rpc_wire_contract): task.create sends exact C11 wire keys bot_id, desc & reads response id', async () => {
    const callSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({
      id: 7788,
      proj_id: 43430,
      title: 'Wire contract check',
      desc: 'C11 exact wire keys',
      bot_id: 93686,
      status: 'todo',
    });

    const created = await createTaskRpc(
      {
        projId: 43430,
        title: '  Wire contract check  ',
        description: 'C11 exact wire keys',
        upstreamId: 41681,
      },
      93686,
    );

    expect(callSpy).toHaveBeenCalledTimes(1);
    const [method, params] = callSpy.mock.calls[0] as [string, Record<string, unknown>];
    expect(method).toBe('task.create');
    expect(params.bot_id).toBe(93686);
    expect(params.desc).toBe('C11 exact wire keys');
    expect(params.proj_id).toBe(43430);
    expect(params.title).toBe('Wire contract check');
    expect(params.upstream_id).toBe(41681);
    expect(created.id).toBe(7788);
    expect(created.assigneeBotId).toBe(93686);
  });

  it('Obligation #4 (w3_bf679): SyncRefreshScheduler freezes cleanly while hidden, resumes once visible, and never fires after dispose', async () => {
    vi.useFakeTimers();

    let hidden = false;
    let nowMs = 10_000;
    let runs = 0;
    const scheduler = new SyncRefreshScheduler({
      initialDebounceMs: 200,
      minCooldownMs: 1_000,
      isHidden: () => hidden,
      now: () => nowMs,
      run: async () => {
        runs += 1;
      },
    });

    // Hidden/paused suppresses timer wakeup until visible
    scheduler.schedule();
    hidden = true;
    scheduler.setHidden(true);
    nowMs += 5_000;
    await vi.advanceTimersByTimeAsync(5_000);
    expect(runs).toBe(0);

    // Resume flushes dirty refresh once after debounce
    hidden = false;
    scheduler.setHidden(false);
    nowMs += 200;
    await vi.advanceTimersByTimeAsync(200);
    expect(runs).toBe(1);

    // Cooldown prevents burst fire before minCooldownMs elapses
    scheduler.schedule();
    nowMs += 500;
    await vi.advanceTimersByTimeAsync(500);
    expect(runs).toBe(1);

    // Dispose permanently cancels pending timers and blocks subsequent schedules/resumes
    scheduler.dispose();
    scheduler.setHidden(false);
    scheduler.schedule();
    nowMs += 30_000;
    await vi.advanceTimersByTimeAsync(30_000);
    expect(runs).toBe(1);
  });

  it('Obligation #5 (w3_bf681): WS_DISCONNECT coalesces within 60s window and increments totalSuppressed', () => {
    const t0 = 1_760_500_000_000;
    clientDiagRing.record('CLI_WS', 4, 'WS_DISCONNECT', { code: 1006 }, { coalesceKey: 'ws_disc', nowMs: t0 });
    clientDiagRing.record('CLI_WS', 4, 'WS_DISCONNECT', { code: 1006 }, { coalesceKey: 'ws_disc', nowMs: t0 + 5_000 });
    clientDiagRing.record('CLI_WS', 4, 'WS_DISCONNECT', { code: 1006 }, { coalesceKey: 'ws_disc', nowMs: t0 + 25_000 });
    clientDiagRing.record('CLI_WS', 4, 'WS_DISCONNECT', { code: 1006 }, { coalesceKey: 'ws_disc', nowMs: t0 + 55_000 });

    const midStats = clientDiagRing.getStats();
    expect(midStats.suppressed).toBe(3);

    // Past 60s window -> flushes suppressed summary entry
    clientDiagRing.record('CLI_WS', 4, 'WS_DISCONNECT', { code: 1006 }, { coalesceKey: 'ws_disc', nowMs: t0 + 61_000 });
    const entries = clientDiagRing.snapshot(true);
    const flushed = entries.find((e) => e.ev === 'WS_DISCONNECT' && e.fields.suppressed === 3);
    expect(flushed).toBeDefined();
    expect(clientDiagRing.getStats().suppressed).toBeGreaterThanOrEqual(3);
  });

  it('Obligation #6 (bf475): resolveDeliveryMode handles steer vs auto vs queue + -207012 queue-full error', () => {
    expect(resolveDeliveryMode({ intent: 'auto', isStreaming: false })).toBe('auto');
    expect(resolveDeliveryMode({ intent: 'auto', isStreaming: true })).toBe('auto');
    expect(resolveDeliveryMode({ intent: 'steer', isStreaming: true, isRemoteExec: false })).toBe('steer');
    expect(resolveDeliveryMode({ intent: 'steer', isStreaming: true, isRemoteExec: true })).toBe('queue');
    expect(resolveDeliveryMode({ intent: 'steer', isStreaming: false })).toBe('auto');
    expect(resolveDeliveryMode({ intent: 'queue', isStreaming: true })).toBe('queue');
    expect(resolveDeliveryMode({ intent: 'interrupt', isStreaming: true })).toBe('interrupt');

    const queueFullErr = new RpcError('chat.msg.send', {
      code: BF_CHAT_E_QUEUE_FULL,
      name: 'BF_CHAT_E_QUEUE_FULL',
      message: 'Message queue full (-207012)',
    });
    expect(isRpcErrorLike(queueFullErr)).toBe(true);
    expect(isChatQueueFullError(queueFullErr)).toBe(true);
    expect(isChatQueueFullError(new Error('unrelated'))).toBe(false);
  });

  it('Obligation #7 (bf662): cross-host draftsByConv remapping migrates text, attachments & replyTo losslessly', () => {
    const oldConvId = 101;
    const newConvId = 909;
    const untouchedConvId = 202;

    draftsStore.setText(oldConvId, 'Unsent cross-host draft message');
    draftsStore.addAttachment(oldConvId, {
      id: 'att-1',
      name: 'diagram.png',
      mime: 'image/png',
      sizeBytes: 4096,
      deliveryMode: 'inline',
      dataBase64: 'iVBORw0KGgo=',
    });
    draftsStore.setReplyTo(oldConvId, {
      msgId: 55,
      sender: 'BotA',
      snippet: 'Original quoted line',
    });
    draftsStore.setText(untouchedConvId, 'Keep other conv intact');

    // Simulate cross-host switch snapshot & restore into remapped newConvId
    const snapshot = draftsStore.get(oldConvId);
    draftsStore.clear(oldConvId);
    draftsStore.restoreMigratedDraft(newConvId, snapshot);

    const migrated = draftsStore.get(newConvId);
    expect(migrated.text).toBe('Unsent cross-host draft message');
    expect(migrated.attachments).toHaveLength(1);
    expect(migrated.attachments[0]?.name).toBe('diagram.png');
    expect(migrated.attachments[0]?.dataBase64).toBe('iVBORw0KGgo=');
    expect(migrated.replyTo?.sender).toBe('BotA');
    expect(migrated.replyTo?.snippet).toBe('Original quoted line');
    expect(migrated.replyTo?.isPartial).toBe(true);
    expect(draftsStore.get(oldConvId).text).toBe('');
    expect(draftsStore.get(untouchedConvId).text).toBe('Keep other conv intact');
  });

  it('T2 Hard-Lock TMR-01: primary_redirector controller uses 0 setInterval and drives probes purely on event triggers', async () => {
    const intervalSpy = vi.spyOn(globalThis, 'setInterval');
    let eligible = true;
    let hidden = false;
    let triggers = 0;
    const errors: unknown[] = [];

    const ctrl = createFollowerPollController({
      isEligible: () => eligible,
      isHidden: () => hidden,
      onPollTick: () => {
        triggers += 1;
        if (triggers === 2) throw new Error('sync_err');
      },
      onPollError: (e) => errors.push(e),
    });

    ctrl.start();
    expect(ctrl.isRunning()).toBe(true);
    expect(intervalSpy).toHaveBeenCalledTimes(0);

    ctrl.triggerNow();
    expect(triggers).toBe(1);
    ctrl.triggerNow();
    expect(triggers).toBe(2);
    expect(errors).toHaveLength(1);

    ctrl.setHidden(true);
    expect(ctrl.isRunning()).toBe(false);
    ctrl.triggerNow();
    expect(triggers).toBe(2);

    ctrl.setHidden(false);
    eligible = false;
    ctrl.sync();
    expect(ctrl.isRunning()).toBe(false);
    ctrl.stop();
  });
});

import { describe, expect, it } from 'vitest';
import {
  advancePushCursorAfterApply,
  buildWsHelloCursorParams,
  computeReconnectDelayMs,
  createInitialWsPushCursor,
  decideWsHelloCursorAction,
  evaluateForegroundWsAction,
  normalizeFinitePushSeq,
  parseWsHelloAck,
  resolvePostRecoveryCursor,
  WS_READY_STATE,
  WS_RECONNECT_STEPS_MS,
  WS_REPLAY_RING_CAP,
  WS_STUCK_HANDSHAKE_MS,
} from '../transport';

describe('BF-833 Core: ws_reconnect_policy', () => {
  it('computes 5-step exponential backoff within exact +/-20% jitter bounds', () => {
    expect(WS_RECONNECT_STEPS_MS).toEqual([500, 1_500, 4_000, 10_000, 15_000]);
    for (let attempt = 0; attempt < 7; attempt += 1) {
      const base = WS_RECONNECT_STEPS_MS[Math.min(attempt, WS_RECONNECT_STEPS_MS.length - 1)]!;
      expect(computeReconnectDelayMs(attempt, () => 0)).toBe(Math.round(base * 0.8));
      expect(computeReconnectDelayMs(attempt, () => 0.5)).toBe(base);
      expect(computeReconnectDelayMs(attempt, () => 1)).toBe(Math.round(base * 1.2));
    }
  });

  it('implements locked dm.hello cursor-0, cold-seed, same-boot replay (2048 vs 2049), and boot_id change', () => {
    const init = createInitialWsPushCursor();
    expect(buildWsHelloCursorParams(init)).toEqual({ last_push_seq: 0 });

    // Case 1: Cold first hello seeds bootId & serverPushSeq
    const coldAck = parseWsHelloAck({ boot_id: 'boot-A', server_push_seq: 42, need_snapshot: false, replayed: 0 });
    const coldDec = decideWsHelloCursorAction(init, coldAck);
    expect(coldDec).toEqual({ kind: 'seed', nextState: { bootId: 'boot-A', lastPushSeq: 42 }, bootChanged: false });

    // Case 2: Same-boot reconnect at cursor 0 with 1..2048 pending keeps lastPushSeq=0 until frames apply
    const sameBootZero = { bootId: 'boot-A', lastPushSeq: 0 };
    expect(buildWsHelloCursorParams(sameBootZero)).toEqual({ boot_id: 'boot-A', last_push_seq: 0 });
    const ackZero1 = parseWsHelloAck({ boot_id: 'boot-A', server_push_seq: 1, need_snapshot: false, replayed: 1 });
    expect(decideWsHelloCursorAction(sameBootZero, ackZero1)).toEqual({
      kind: 'replay',
      nextState: { bootId: 'boot-A', lastPushSeq: 0 },
      bootChanged: false,
    });
    const ackZero2048 = parseWsHelloAck({
      boot_id: 'boot-A', server_push_seq: WS_REPLAY_RING_CAP, need_snapshot: false, replayed: WS_REPLAY_RING_CAP,
    });
    expect(decideWsHelloCursorAction(sameBootZero, ackZero2048)).toEqual({
      kind: 'replay',
      nextState: { bootId: 'boot-A', lastPushSeq: 0 },
      bootChanged: false,
    });

    // Case 4a: 2049 ring overflow -> need_snapshot=true (cursor NOT mutated yet)
    const ack2049 = parseWsHelloAck({
      boot_id: 'boot-A', server_push_seq: WS_REPLAY_RING_CAP + 1, need_snapshot: true, replayed: 0,
    });
    expect(decideWsHelloCursorAction(sameBootZero, ack2049)).toEqual({
      kind: 'need_snapshot',
      bootChanged: false,
      targetBootId: 'boot-A',
      targetServerPushSeq: 2049,
    });

    // Case 4b: boot_id changed -> need_snapshot=true with bootChanged=true
    const ackBootB = parseWsHelloAck({ boot_id: 'boot-B', server_push_seq: 7, need_snapshot: true, replayed: 0 });
    expect(decideWsHelloCursorAction({ bootId: 'boot-A', lastPushSeq: 42 }, ackBootB)).toEqual({
      kind: 'need_snapshot',
      bootChanged: true,
      targetBootId: 'boot-B',
      targetServerPushSeq: 7,
    });
  });

  it('strictly guards finite positive seq and preserves previous finite cursor on failure or non-finite server_push_seq', () => {
    expect(normalizeFinitePushSeq(Number.NaN)).toBeNull();
    expect(normalizeFinitePushSeq(Number.POSITIVE_INFINITY)).toBeNull();
    expect(normalizeFinitePushSeq(0)).toBeNull();
    expect(normalizeFinitePushSeq(-5)).toBeNull();
    expect(normalizeFinitePushSeq('abc')).toBeNull();
    expect(normalizeFinitePushSeq(123)).toBe(123);

    const prev = { bootId: 'boot-A', lastPushSeq: 88 };
    expect(advancePushCursorAfterApply(prev, 0)).toBe(prev);
    expect(advancePushCursorAfterApply(prev, 50)).toBe(prev);
    expect(advancePushCursorAfterApply(prev, 89)).toEqual({ bootId: 'boot-A', lastPushSeq: 89 });

    // Recovery failed -> preserve prev unchanged
    expect(resolvePostRecoveryCursor(prev, { ok: false, bootId: 'boot-B', serverPushSeq: 500 })).toBe(prev);
    // Recovery succeeded with non-finite/0/NaN server_push_seq -> preserve prev.lastPushSeq unchanged!
    expect(resolvePostRecoveryCursor(prev, { ok: true, bootId: 'boot-A', serverPushSeq: Number.NaN })).toEqual(prev);
    expect(resolvePostRecoveryCursor(prev, { ok: true, bootId: 'boot-A', serverPushSeq: 0 })).toEqual(prev);
    expect(resolvePostRecoveryCursor(prev, { ok: true, bootId: 'boot-A', serverPushSeq: undefined })).toEqual(prev);
    // Recovery succeeded with finite > 0 -> commit new cursor on boot change
    expect(resolvePostRecoveryCursor(prev, { ok: true, bootId: 'boot-B', serverPushSeq: 1234 })).toEqual({
      bootId: 'boot-B',
      lastPushSeq: 1234,
    });
    // Same-boot late snapshot (10 after 11) MUST stay monotonic (11), unless boot changed or forceReset=true
    const sameBoot11 = { bootId: 'boot-1', lastPushSeq: 11 };
    expect(resolvePostRecoveryCursor(sameBoot11, { ok: true, serverPushSeq: 10 })).toEqual({ bootId: 'boot-1', lastPushSeq: 11 });
    expect(resolvePostRecoveryCursor(sameBoot11, { ok: true, bootId: 'boot-1', serverPushSeq: 10 })).toEqual({ bootId: 'boot-1', lastPushSeq: 11 });
    expect(resolvePostRecoveryCursor(sameBoot11, { ok: true, bootId: 'boot-1', serverPushSeq: 15 })).toEqual({ bootId: 'boot-1', lastPushSeq: 15 });
    expect(resolvePostRecoveryCursor(sameBoot11, { ok: true, bootId: 'boot-2', serverPushSeq: 10 })).toEqual({ bootId: 'boot-2', lastPushSeq: 10 });
    expect(resolvePostRecoveryCursor(sameBoot11, { ok: true, bootId: 'boot-1', serverPushSeq: 10, forceReset: true })).toEqual({ bootId: 'boot-1', lastPushSeq: 10 });
  });

  it('evaluates foreground WS liveness including stuck CONNECTING & unauthed OPEN force_recreate', () => {
    expect(evaluateForegroundWsAction({
      readyState: null, helloAuthed: false, handshakeStartedAtMs: 0, nowMs: 1000, resumedFromBg: false, forceProbe: true,
    })).toBe('connect_now');
    expect(evaluateForegroundWsAction({
      readyState: WS_READY_STATE.CLOSED, helloAuthed: false, handshakeStartedAtMs: 0, nowMs: 1000, resumedFromBg: false, forceProbe: true,
    })).toBe('connect_now');
    // Fresh foreground CONNECTING (<2500ms) -> noop (no duplicate recreate)
    expect(evaluateForegroundWsAction({
      readyState: WS_READY_STATE.CONNECTING, helloAuthed: false, handshakeStartedAtMs: 1000, nowMs: 2000, resumedFromBg: false, forceProbe: true,
    })).toBe('noop');
    // Stuck CONNECTING (>=2500ms) -> force_recreate
    expect(evaluateForegroundWsAction({
      readyState: WS_READY_STATE.CONNECTING, helloAuthed: false, handshakeStartedAtMs: 1000, nowMs: 1000 + WS_STUCK_HANDSHAKE_MS, resumedFromBg: false, forceProbe: true,
    })).toBe('force_recreate');
    // Pre-background CONNECTING resumed from bg -> immediate force_recreate
    expect(evaluateForegroundWsAction({
      readyState: WS_READY_STATE.CONNECTING, helloAuthed: false, handshakeStartedAtMs: 1000, nowMs: 1100, resumedFromBg: true, forceProbe: true,
    })).toBe('force_recreate');
    // Authed OPEN + forceProbe -> probe_now
    expect(evaluateForegroundWsAction({
      readyState: WS_READY_STATE.OPEN, helloAuthed: true, handshakeStartedAtMs: 1000, nowMs: 5000, resumedFromBg: true, forceProbe: true,
    })).toBe('probe_now');
  });
});

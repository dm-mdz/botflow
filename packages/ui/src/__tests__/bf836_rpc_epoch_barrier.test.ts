import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { BF_ERRORS, TOPICS } from '@botflow/core/protocol';
import { AccountSessionBarrier, RPC_STALE_SESSION_EPOCH_NAME } from '@botflow/core/transport';
import { RpcError, rpcClient } from '../rpc/client';
import { pushRouter } from '../rpc/push_router';

interface Deferred<T> {
  promise: Promise<T>;
  resolve: (value: T) => void;
  reject: (err: unknown) => void;
}

function makeDeferred<T>(): Deferred<T> {
  const holder: { resolve?: (v: T) => void; reject?: (e: unknown) => void } = {};
  const promise = new Promise<T>((resolve, reject) => {
    holder.resolve = resolve;
    holder.reject = reject;
  });
  return { promise, resolve: holder.resolve!, reject: holder.reject! };
}

class FakeWebSocket {
  static readonly CONNECTING = 0;
  static readonly OPEN = 1;
  static readonly CLOSING = 2;
  static readonly CLOSED = 3;
  static instances: FakeWebSocket[] = [];
  readyState = FakeWebSocket.CONNECTING;
  sent: string[] = [];
  onopen: (() => void) | null = null;
  onmessage: ((ev: { data: string }) => void) | null = null;
  onclose: ((ev: { code: number }) => void) | null = null;
  onerror: (() => void) | null = null;

  constructor(public readonly url: string) {
    FakeWebSocket.instances.push(this);
  }
  send(data: string): void { this.sent.push(data); }
  close(code = 1000): void {
    this.readyState = FakeWebSocket.CLOSED;
    this.onclose?.({ code });
  }
  emitOpen(): void {
    this.readyState = FakeWebSocket.OPEN;
    this.onopen?.();
  }
  emitJson(obj: Record<string, unknown>): void {
    this.onmessage?.({ data: JSON.stringify(obj) });
  }
}

describe('BF-836 RPC & PushRouter sessionEpoch barrier (preserving BF-833)', () => {
  let barrier: AccountSessionBarrier;

  beforeEach(() => {
    FakeWebSocket.instances = [];
    vi.stubGlobal('WebSocket', FakeWebSocket);
    barrier = new AccountSessionBarrier();
    barrier.commitIdentity({ accountId: 'acct_a', groupTagPrefix: 'acct_a:', authEpoch: 1 });
    rpcClient.disconnectPush();
    rpcClient.setSessionBarrier(barrier);
    pushRouter.stop();
    pushRouter.resetSeqs();
    pushRouter.syncSessionEpoch(barrier.sessionEpoch);
  });

  afterEach(() => {
    pushRouter.stop();
    rpcClient.disconnectPush();
    rpcClient.setSessionBarrier(null);
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  });

  it('aborts in-flight HTTP RPC and rejects stale-epoch response with RPC_STALE_SESSION_EPOCH', async () => {
    const fetchGate = makeDeferred<Response>();
    const signalHolder: { abortedDuringFlight: boolean } = { abortedDuringFlight: false };
    vi.stubGlobal('fetch', vi.fn((_url: string, init?: RequestInit) => {
      init?.signal?.addEventListener('abort', () => { signalHolder.abortedDuringFlight = true; });
      return fetchGate.promise;
    }));

    const callPromise = rpcClient.call('dm.ping', {});
    barrier.beginSwitch('acct_b');
    expect(signalHolder.abortedDuringFlight).toBe(true);

    // Even if an underlying transport resolves late with Account A payload, it MUST be discarded.
    fetchGate.resolve(new Response(JSON.stringify({ ok: true, result: { account: 'acct_a' } }), { status: 200 }));

    await expect(callPromise).rejects.toSatisfy(
      (err: unknown) => err instanceof RpcError && err.errorName === RPC_STALE_SESSION_EPOCH_NAME,
    );
  });

  it('detaches old-epoch WS on switch, drops stale-epoch push frames, and preserves BF-833 REPLAY_GAP on active epoch', async () => {
    const received: Array<Record<string, unknown>> = [];
    const unsubTopic = pushRouter.onTopic(TOPICS.TOPIC_MSG, (payload) => { received.push(payload); });
    const snapshots: Array<Record<string, unknown>> = [];
    const unsubSnap = pushRouter.onSnapshot((snap) => { snapshots.push(snap); });
    pushRouter.start();

    rpcClient.connectPush();
    const ws1 = FakeWebSocket.instances[0]!;
    ws1.emitOpen();
    const hello1 = JSON.parse(ws1.sent[0]!) as { id: number };
    ws1.emitJson({ id: hello1.id, ok: true, result: { boot_id: 'boot_a', server_push_seq: 10, replay_truncated: false } });
    ws1.emitJson({ topic: TOPICS.TOPIC_MSG, seq: 11, payload: { text: 'from_a' } });
    expect(received).toEqual([{ text: 'from_a' }]);
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(11);

    // Switch account: old WS detached, push cursor reset, stale-epoch frame dropped cleanly.
    const oldEpoch = barrier.sessionEpoch;
    barrier.beginSwitch('acct_b');
    expect(ws1.readyState).toBe(FakeWebSocket.CLOSED);
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(0);

    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_MSG, seq: 12, sessionEpoch: oldEpoch, payload: { text: 'stale_a' } });
    expect(received).toEqual([{ text: 'from_a' }]);
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(0);

    // Current epoch (Account B) keeps BF-833 REPLAY_GAP recovery intact.
    barrier.commitIdentity({ accountId: 'acct_b', groupTagPrefix: 'acct_b:', authEpoch: 2 });
    vi.stubGlobal('fetch', vi.fn(async () => new Response(JSON.stringify({ ok: true, result: { msgs: ['b_snap'] } }), { status: 200 })));

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_MSG,
      seq: 0,
      gap: true,
      event: 'REPLAY_GAP',
      errorCode: BF_ERRORS.BF_PUSH_E_REPLAY_GAP,
      sessionEpoch: barrier.sessionEpoch,
      payload: { event: 'REPLAY_GAP', server_push_seq: 42 },
    });
    expect(snapshots).toEqual([{ msgs: ['b_snap'] }]);
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(42);

    unsubTopic();
    unsubSnap();
  });

  it('discards in-flight REPLAY_GAP snapshot recovery if account switches before completion', async () => {
    const snapGate = makeDeferred<Response>();
    vi.stubGlobal('fetch', vi.fn(() => snapGate.promise));
    const snapshots: Array<Record<string, unknown>> = [];
    const unsubSnap = pushRouter.onSnapshot((snap) => { snapshots.push(snap); });

    const recoverPromise = pushRouter.recoverFromReplayGap('replay_gap', 99);
    barrier.beginSwitch('acct_b');
    snapGate.resolve(new Response(JSON.stringify({ ok: true, result: { stale: true } }), { status: 200 }));

    await recoverPromise;
    expect(snapshots).toEqual([]);
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(0);
    unsubSnap();
  });
});

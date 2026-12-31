import { BF_ERRORS, RPC_LINK_IDS, TOPICS } from '@botflow/core/protocol';
import { extractDiagErrHook, recordRpcDiag, reportActiveWorkStallHook } from './rpc_diag_hooks';
import { rpcClient, type PushMessageEvent } from './client';

export type TopicId = (typeof TOPICS)[keyof typeof TOPICS];
export type TopicPayloadHandler = (payload: Record<string, unknown>, raw: PushMessageEvent) => unknown;
export type SnapshotCallback = (snapshot: Record<string, unknown>) => void;
export type RecoveryReason = 'replay_gap' | 'reconnect' | 'apply_error';
export type ReplayGapReconciler = (reason: RecoveryReason, prefetchedSnapshot?: Record<string, unknown>) => Promise<void>;

const RECOVERY_BUFFER_CAP = 128;
const MAX_OVERFLOW_RESYNCS = 3;
const isThenable = (v: unknown): v is PromiseLike<unknown> =>
  Boolean(v && (typeof v === 'object' || typeof v === 'function') && typeof (v as PromiseLike<unknown>).then === 'function');

class PushRouter {
  private topicHandlers = new Map<number, Set<TopicPayloadHandler>>();
  private snapshotCallbacks = new Set<SnapshotCallback>();
  private replayGapReconciler: ReplayGapReconciler | null = null;
  private unsubClient: (() => void) | null = null;
  private unsubWsOpen: (() => void) | null = null;
  private unsubRecoveryResolved: (() => void) | null = null;
  private lastSeqByTopic = new Map<number, number>();
  private replayInFlight: Promise<void> | null = null;
  private activeSessionEpoch = 0;
  private barrierGen = -1;
  private barrierFaulted = false;
  private applyInFlight = false;
  private recoveryBuffered: PushMessageEvent[] = [];
  private recoveryBufferOverflowed = false;
  private overflowResyncCount = 0;
  private pendingQueue: Array<{ msg: PushMessageEvent; resolve: () => void; reject: (err: unknown) => void }> = [];

  private syncBarrierGen(gen: number): void {
    if (gen === this.barrierGen) return;
    this.barrierGen = gen;
    this.barrierFaulted = false;
    this.applyInFlight = false;
    this.replayInFlight = null;
    this.recoveryBuffered.length = 0;
    this.recoveryBufferOverflowed = false;
    this.overflowResyncCount = 0;
    for (const item of this.pendingQueue.splice(0)) item.resolve();
  }
  syncSessionEpoch(epoch: number): void {
    if (epoch === this.activeSessionEpoch) return;
    this.activeSessionEpoch = epoch;
    this.lastSeqByTopic.clear();
    this.barrierFaulted = false;
    this.applyInFlight = false;
    this.replayInFlight = null;
    this.recoveryBuffered.length = 0;
    this.recoveryBufferOverflowed = false;
    this.overflowResyncCount = 0;
    for (const item of this.pendingQueue.splice(0)) item.resolve();
  }
  private isStaleEpochMessage(msgEpoch: number | undefined): boolean {
    const currentEpoch = rpcClient.getSessionEpoch();
    if (currentEpoch !== this.activeSessionEpoch) this.syncSessionEpoch(currentEpoch);
    return typeof msgEpoch === 'number' && msgEpoch !== currentEpoch;
  }
  start(): void {
    this.syncSessionEpoch(rpcClient.getSessionEpoch());
    this.syncBarrierGen(rpcClient.getSocketGen());
    if (!this.unsubClient) this.unsubClient = rpcClient.onPush((msg) => { void this.enqueueMessage(msg, true).catch(() => undefined); });
    if (!this.unsubWsOpen) {
      this.unsubWsOpen = rpcClient.onWsOpen((_isReconnect, meta) => {
        this.syncBarrierGen(meta?.socketGen ?? rpcClient.getSocketGen());
        if (meta?.needSnapshot) { this.resetSeqs(); this.barrierFaulted = true; }
        else if (meta?.bootChanged || !rpcClient.getPushCursor().bootId) this.resetSeqs();
      });
    }
    if (!this.unsubRecoveryResolved) {
      this.unsubRecoveryResolved = rpcClient.onRecoveryResolved((gen) => {
        if (gen !== rpcClient.getSocketGen()) return;
        if (this.recoveryBufferOverflowed) {
          this.recoveryBufferOverflowed = false;
          this.recoveryBuffered.length = 0;
          this.barrierFaulted = true;
          rpcClient.setRecoveryPending(gen, true);
          this.overflowResyncCount += 1;
          if (this.overflowResyncCount <= MAX_OVERFLOW_RESYNCS) {
            recordRpcDiag('CLI_PUSH', 4, 'RECOVERY_BUFFER_OVERFLOW', { gen, attempt: this.overflowResyncCount });
            void this.recoverFromReplayGap('replay_gap').catch(() => undefined);
          } else {
            recordRpcDiag('CLI_PUSH', 3, 'RECOVERY_BUFFER_OVERFLOW_LATCH', { gen, attempts: this.overflowResyncCount });
          }
          return;
        }
        this.overflowResyncCount = 0;
        this.barrierFaulted = false;
        const committed = rpcClient.getPushCursor().lastPushSeq;
        const buffered = this.recoveryBuffered.splice(0);
        for (const m of buffered) {
          if (typeof m.seq === 'number' && m.seq > committed) void this.enqueueMessage(m, true).catch(() => undefined);
        }
      });
    }
  }
  stop(): void {
    this.unsubClient?.(); this.unsubClient = null;
    this.unsubWsOpen?.(); this.unsubWsOpen = null;
    this.unsubRecoveryResolved?.(); this.unsubRecoveryResolved = null;
    this.barrierFaulted = false;
    this.applyInFlight = false;
    this.replayInFlight = null;
    this.recoveryBuffered.length = 0;
    this.recoveryBufferOverflowed = false;
    this.overflowResyncCount = 0;
    for (const item of this.pendingQueue.splice(0)) item.resolve();
  }
  resetSeqs(): void {
    this.lastSeqByTopic.clear();
    this.barrierFaulted = false;
    this.recoveryBuffered.length = 0;
    this.recoveryBufferOverflowed = false;
    this.overflowResyncCount = 0;
  }
  isBarrierFaulted(): boolean { return this.barrierFaulted; }
  setReplayGapReconciler(fn: ReplayGapReconciler | null): () => void {
    this.replayGapReconciler = fn;
    return () => { if (this.replayGapReconciler === fn) this.replayGapReconciler = null; };
  }
  onTopic(topic: TopicId, handler: TopicPayloadHandler): () => void {
    let bucket = this.topicHandlers.get(topic);
    if (!bucket) { bucket = new Set(); this.topicHandlers.set(topic, bucket); }
    bucket.add(handler);
    return () => { bucket?.delete(handler); };
  }
  onSnapshot(cb: SnapshotCallback): () => void {
    this.snapshotCallbacks.add(cb);
    return () => { this.snapshotCallbacks.delete(cb); };
  }

  private faultBarrier(gen: number, epoch: number, autoRecover: boolean, err: unknown): void {
    if (gen !== rpcClient.getSocketGen() || epoch !== rpcClient.getSessionEpoch()) return;
    this.barrierFaulted = true;
    this.recoveryBuffered.length = 0;
    this.recoveryBufferOverflowed = false;
    this.overflowResyncCount = 0;
    for (const item of this.pendingQueue.splice(0)) item.resolve();
    recordRpcDiag('CLI_PUSH', 3, 'PUSH_APPLY_FAULT', { gen, err: err instanceof Error ? err.message.slice(0, 80) : 'apply_failed' });
    if (autoRecover && (this.replayGapReconciler !== null || this.snapshotCallbacks.size > 0)) {
      void this.recoverFromReplayGap('apply_error').catch(() => undefined);
    }
  }
  private drainPending(autoRecover: boolean): void {
    while (!this.applyInFlight && this.pendingQueue.length > 0) {
      const next = this.pendingQueue.shift()!;
      const res = this.runOne(next.msg, autoRecover);
      if (isThenable(res)) { res.then(() => next.resolve(), (err) => next.reject(err)); return; }
      next.resolve();
    }
  }
  private enqueueMessage(msg: PushMessageEvent, autoRecover: boolean): Promise<void> {
    if (this.isStaleEpochMessage(msg.sessionEpoch)) return Promise.resolve();
    const gen = rpcClient.getSocketGen();
    this.syncBarrierGen(gen);
    if (msg.socketGen !== undefined && msg.socketGen !== gen) return Promise.resolve();
    if (this.applyInFlight) return new Promise<void>((resolve, reject) => { this.pendingQueue.push({ msg, resolve, reject }); });
    try {
      const res = this.runOne(msg, autoRecover);
      return isThenable(res) ? Promise.resolve(res) : Promise.resolve();
    } catch (err) { return Promise.reject(err); }
  }
  private runOne(msg: PushMessageEvent, autoRecover: boolean): void | Promise<void> {
    if (this.isStaleEpochMessage(msg.sessionEpoch)) return;
    const msgEpoch = rpcClient.getSessionEpoch();
    const gen = msg.socketGen ?? rpcClient.getSocketGen();
    if (gen !== rpcClient.getSocketGen()) return;
    const payloadEvent = typeof msg.payload?.event === 'string' ? msg.payload.event : '';
    const isGap = msg.gap === true || msg.errorCode === BF_ERRORS.BF_PUSH_E_REPLAY_GAP || msg.event === 'REPLAY_GAP' || payloadEvent === 'REPLAY_GAP';
    if (isGap) {
      recordRpcDiag('CLI_PUSH', 4, 'REPLAY_GAP', { topic: msg.topic, seq: typeof msg.seq === 'number' ? msg.seq : 0, rc: typeof msg.errorCode === 'number' ? msg.errorCode : BF_ERRORS.BF_PUSH_E_REPLAY_GAP });
      return this.recoverFromReplayGap('replay_gap', msg.payload?.server_push_seq);
    }
    const hasPositiveSeq = typeof msg.seq === 'number' && Number.isFinite(msg.seq) && msg.seq > 0;
    if (hasPositiveSeq && rpcClient.isRecoveryPending(gen)) {
      if (!this.recoveryBufferOverflowed && this.recoveryBuffered.length < RECOVERY_BUFFER_CAP) this.recoveryBuffered.push(msg);
      else { this.recoveryBufferOverflowed = true; this.recoveryBuffered.length = 0; }
      return;
    }
    if (hasPositiveSeq && this.barrierFaulted) return;
    if (hasPositiveSeq) {
      const prev = this.lastSeqByTopic.get(msg.topic);
      if (prev !== undefined && msg.seq! <= prev) return;
    }
    const isCurrent = (): boolean => gen === rpcClient.getSocketGen() && msgEpoch === rpcClient.getSessionEpoch();
    const commitSeq = (): void => {
      if (hasPositiveSeq && !this.barrierFaulted && isCurrent()) {
        this.lastSeqByTopic.set(msg.topic, msg.seq!);
        rpcClient.markPushApplied(msg.seq!, gen);
      }
    };
    const handlers = this.topicHandlers.get(msg.topic);
    if (!handlers || handlers.size === 0) { commitSeq(); return; }
    const t0 = typeof performance !== 'undefined' ? performance.now() : Date.now();
    const pendingAsync: PromiseLike<unknown>[] = [];
    try {
      for (const h of handlers) {
        if (!isCurrent()) return;
        const out = h(msg.payload ?? {}, msg);
        if (isThenable(out)) pendingAsync.push(out);
      }
    } catch (err) {
      if (hasPositiveSeq) this.faultBarrier(gen, msgEpoch, autoRecover, err);
      throw err;
    }
    if (pendingAsync.length === 0) {
      reportActiveWorkStallHook('push_dispatch', (typeof performance !== 'undefined' ? performance.now() : Date.now()) - t0);
      commitSeq();
      return;
    }
    this.applyInFlight = true;
    return Promise.all(pendingAsync).then(
      () => { reportActiveWorkStallHook('push_dispatch', (typeof performance !== 'undefined' ? performance.now() : Date.now()) - t0); if (isCurrent()) commitSeq(); },
      (err) => { if (hasPositiveSeq) this.faultBarrier(gen, msgEpoch, autoRecover, err); throw err; },
    ).finally(() => { this.applyInFlight = false; this.drainPending(autoRecover); });
  }
  handleMessage(msg: PushMessageEvent): Promise<void> { return this.enqueueMessage(msg, false); }
  recoverFromReplayGap(reason: RecoveryReason = 'replay_gap', serverPushSeq?: unknown): Promise<void> {
    const startEpoch = rpcClient.getSessionEpoch();
    if (startEpoch !== this.activeSessionEpoch) this.syncSessionEpoch(startEpoch);
    const startGen = rpcClient.getSocketGen();
    this.syncBarrierGen(startGen);
    if (this.replayInFlight) return this.replayInFlight;
    this.barrierFaulted = true;
    rpcClient.setRecoveryPending(startGen, true);
    const t0 = Date.now();
    const isStillCurrent = (): boolean => rpcClient.getSessionEpoch() === startEpoch && rpcClient.getSocketGen() === startGen;
    let job: Promise<void> | null = null;
    job = (async () => {
      try {
        const snapshot = await rpcClient.call<Record<string, unknown>>('chat.snapshot', { reason, link_id: RPC_LINK_IDS['chat.snapshot'] });
        if (!isStillCurrent()) return;
        for (const cb of this.snapshotCallbacks) cb(snapshot);
        if (this.replayGapReconciler) await this.replayGapReconciler(reason, snapshot);
        if (!isStillCurrent()) return;
        this.barrierFaulted = false;
        if (this.replayInFlight === job) this.replayInFlight = null;
        const nextSeq = serverPushSeq !== undefined ? serverPushSeq : (snapshot.server_push_seq ?? snapshot.last_push_seq);
        if (nextSeq !== undefined) rpcClient.commitRecoveredPushCursor(nextSeq, undefined, { expectedSocketGen: startGen });
        else rpcClient.setRecoveryPending(startGen, false);
        recordRpcDiag('CLI_PUSH', 6, 'SNAPSHOT_RECOVER', { reason, ms: Date.now() - t0, hit: 1, rc: 0 });
      } catch (err) {
        if (rpcClient.getSessionEpoch() !== startEpoch) return;
        if (rpcClient.getSocketGen() === startGen) {
          this.barrierFaulted = true;
          this.recoveryBuffered.length = 0;
          this.recoveryBufferOverflowed = false;
        }
        const { rc } = extractDiagErrHook(err, 'SNAPSHOT_FAIL');
        recordRpcDiag('CLI_PUSH', 3, 'SNAPSHOT_RECOVER', { reason, ms: Date.now() - t0, hit: 0, rc });
        throw err;
      } finally { if (this.replayInFlight === job) this.replayInFlight = null; }
    })();
    this.replayInFlight = job;
    return job;
  }
}

export const pushRouter = new PushRouter();
export { TOPICS };

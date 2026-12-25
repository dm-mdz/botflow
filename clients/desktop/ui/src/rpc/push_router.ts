import { BF_ERRORS, RPC_LINK_IDS, TOPICS } from '../gen/rpc.gen';
import { clientDiagRing, extractDiagErr } from '../lib/client-diag-ring';
import { reportActiveWorkStall } from '../lib/frame-jank-observer';
import { rpcClient, type PushMessageEvent } from './client';

export type TopicId = (typeof TOPICS)[keyof typeof TOPICS];
export type TopicPayloadHandler = (payload: Record<string, unknown>, raw: PushMessageEvent) => void;
export type SnapshotCallback = (snapshot: Record<string, unknown>) => void;

class PushRouter {
  private topicHandlers = new Map<number, Set<TopicPayloadHandler>>();
  private snapshotCallbacks = new Set<SnapshotCallback>();
  private unsubClient: (() => void) | null = null;
  private unsubWsOpen: (() => void) | null = null;
  private lastSeqByTopic = new Map<number, number>();
  private replayInFlight = false;

  start(): void {
    if (!this.unsubClient) {
      this.unsubClient = rpcClient.onPush((msg) => {
        void this.handleMessage(msg);
      });
    }
    if (!this.unsubWsOpen) {
      this.unsubWsOpen = rpcClient.onWsOpen(() => {
        // Core restarts reset push seq to 1; always clear seq watermarks on new WS open.
        // Full reconnect reconciliation is orchestrated by reconnect_reconcile.ts.
        this.resetSeqs();
      });
    }
  }

  stop(): void {
    this.unsubClient?.();
    this.unsubClient = null;
    this.unsubWsOpen?.();
    this.unsubWsOpen = null;
  }

  resetSeqs(): void {
    this.lastSeqByTopic.clear();
  }

  onTopic(topic: TopicId, handler: TopicPayloadHandler): () => void {
    let bucket = this.topicHandlers.get(topic);
    if (!bucket) {
      bucket = new Set();
      this.topicHandlers.set(topic, bucket);
    }
    bucket.add(handler);
    return () => {
      bucket?.delete(handler);
    };
  }

  onSnapshot(cb: SnapshotCallback): () => void {
    this.snapshotCallbacks.add(cb);
    return () => {
      this.snapshotCallbacks.delete(cb);
    };
  }

  async handleMessage(msg: PushMessageEvent): Promise<void> {
    const isGap =
      msg.gap === true ||
      msg.errorCode === BF_ERRORS.BF_PUSH_E_REPLAY_GAP ||
      msg.event === 'REPLAY_GAP';

    if (isGap) {
      clientDiagRing.record('CLI_PUSH', 4, 'REPLAY_GAP', {
        topic: msg.topic,
        seq: typeof msg.seq === 'number' ? msg.seq : 0,
        rc: typeof msg.errorCode === 'number' ? msg.errorCode : BF_ERRORS.BF_PUSH_E_REPLAY_GAP,
      });
      await this.recoverFromReplayGap();
      return;
    }

    if (typeof msg.seq === 'number' && msg.seq > 0) {
      const prev = this.lastSeqByTopic.get(msg.topic);
      if (prev !== undefined && msg.seq <= prev) {
        return;
      }
      this.lastSeqByTopic.set(msg.topic, msg.seq);
    }

    const handlers = this.topicHandlers.get(msg.topic);
    if (!handlers) return;
    const t0 = typeof performance !== 'undefined' ? performance.now() : Date.now();
    for (const h of handlers) {
      h(msg.payload ?? {}, msg);
    }
    const elapsed = (typeof performance !== 'undefined' ? performance.now() : Date.now()) - t0;
    reportActiveWorkStall('push_dispatch', elapsed);
  }

  async recoverFromReplayGap(reason: 'replay_gap' | 'reconnect' = 'replay_gap'): Promise<void> {
    if (this.replayInFlight) return;
    this.replayInFlight = true;
    const t0 = Date.now();
    try {
      const snapshot = await rpcClient.call<Record<string, unknown>>('chat.snapshot', {
        reason,
        link_id: RPC_LINK_IDS['chat.snapshot'],
      });
      for (const cb of this.snapshotCallbacks) {
        cb(snapshot);
      }
      clientDiagRing.record('CLI_PUSH', 6, 'SNAPSHOT_RECOVER', {
        reason,
        ms: Date.now() - t0,
        hit: 1,
        rc: 0,
      });
    } catch (err) {
      const { rc } = extractDiagErr(err, 'SNAPSHOT_FAIL');
      clientDiagRing.record('CLI_PUSH', 3, 'SNAPSHOT_RECOVER', {
        reason,
        ms: Date.now() - t0,
        hit: 0,
        rc,
      });
      throw err;
    } finally {
      this.replayInFlight = false;
    }
  }
}

export const pushRouter = new PushRouter();
export { TOPICS };

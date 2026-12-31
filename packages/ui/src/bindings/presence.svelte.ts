import { clientDiagRing } from '../lib/client_diag_ring';
import { pushRouter, TOPICS } from '../rpc/push_router';
import {
  resolveBotIdByUidFallback,
  resolveConvIdByUidFallback,
} from './stream_turn_helpers';
import {
  comparePresenceVersion,
  hasPresenceSemanticChange,
  isBotPresenceBusy,
  isBusyPresenceState,
  normalizePresenceState,
  parseRawPresenceEntry,
  type BotHeartbeatListener,
  type BotNotBusyListener,
  type BotPresenceEntry,
  type BotPresenceState,
} from './presence_parser';

export {
  comparePresenceVersion,
  isBotPresenceBusy,
  isBusyPresenceState,
  normalizePresenceState,
  type BotHeartbeatListener,
  type BotNotBusyListener,
  type BotPresenceEntry,
  type BotPresenceState,
};

class PresenceStore {
  byBot = $state<Record<number, BotPresenceEntry>>({});
  private rawByBot = new Map<number, BotPresenceEntry>();
  private deferredHiddenByBot = new Map<number, BotPresenceEntry>();
  private pendingRafByBot = new Map<number, BotPresenceEntry>();
  private rafId: number | null = null;
  private lastFrameCommitMs = 0;
  private documentHidden = false;
  private lastByBotRef: Record<number, BotPresenceEntry> = this.byBot;
  private unsub: (() => void) | null = null;
  private notBusyListeners = new Set<BotNotBusyListener>();
  private heartbeatListeners = new Set<BotHeartbeatListener>();
  private execHostAliveListeners = new Set<(execDeviceId: string) => void>();

  private cancelPendingRaf(): void {
    if (this.rafId !== null && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(this.rafId);
    this.rafId = null;
  }

  private reconcileExternalReset(): void {
    if (this.byBot !== this.lastByBotRef) {
      this.cancelPendingRaf();
      this.rawByBot.clear();
      this.deferredHiddenByBot.clear();
      this.pendingRafByBot.clear();
      this.lastFrameCommitMs = 0;
      this.lastByBotRef = this.byBot;
    }
  }

  flushPendingPresence(): void {
    this.reconcileExternalReset();
    this.cancelPendingRaf();
    if (this.pendingRafByBot.size === 0) return;
    if (this.documentHidden) {
      for (const [botId, next] of this.pendingRafByBot.entries()) {
        if (hasPresenceSemanticChange(this.byBot[botId], next) || this.deferredHiddenByBot.has(botId)) {
          this.deferredHiddenByBot.set(botId, next);
        }
      }
      this.pendingRafByBot.clear();
      return;
    }
    let committed = false;
    for (const [botId, next] of this.pendingRafByBot.entries()) {
      if (hasPresenceSemanticChange(this.byBot[botId], next)) {
        this.byBot[botId] = next;
        committed = true;
      }
    }
    this.pendingRafByBot.clear();
    if (committed) this.lastFrameCommitMs = Date.now();
  }

  private commitBotEntry(botId: number, next: BotPresenceEntry, coalesce = false): boolean {
    this.rawByBot.set(botId, next);
    const visibleCur = this.byBot[botId];
    if (this.documentHidden) {
      if (hasPresenceSemanticChange(visibleCur, next) || this.deferredHiddenByBot.has(botId)) {
        this.deferredHiddenByBot.set(botId, next);
      }
      return false;
    }
    if (!hasPresenceSemanticChange(visibleCur, next)) {
      this.pendingRafByBot.delete(botId);
      return false;
    }
    if (coalesce && typeof requestAnimationFrame === 'function') {
      const now = Date.now();
      if (this.rafId !== null || now - this.lastFrameCommitMs < 16) {
        this.pendingRafByBot.set(botId, next);
        if (this.rafId === null) {
          this.rafId = requestAnimationFrame(() => this.flushPendingPresence());
        }
        return true;
      }
      this.lastFrameCommitMs = now;
    }
    this.pendingRafByBot.delete(botId);
    this.byBot[botId] = next;
    return true;
  }

  setDocumentHidden(hidden: boolean): void {
    this.reconcileExternalReset();
    if (this.documentHidden === hidden) return;
    this.documentHidden = hidden;
    if (hidden) {
      this.flushPendingPresence();
      return;
    }
    if (this.deferredHiddenByBot.size === 0) return;
    let committed = false;
    for (const [botId, pending] of this.deferredHiddenByBot.entries()) {
      if (hasPresenceSemanticChange(this.byBot[botId], pending)) {
        this.byBot[botId] = pending;
        committed = true;
      }
    }
    this.deferredHiddenByBot.clear();
    if (committed) this.lastFrameCommitMs = Date.now();
  }

  enqueueTopicBot(payload: Record<string, unknown>): boolean {
    return this.ingestTopicBot(payload, { coalesce: true });
  }

  init(): void {
    if (this.unsub) return;
    this.unsub = pushRouter.onTopic(TOPICS.TOPIC_BOT, (payload) => {
      this.enqueueTopicBot(payload);
    });
  }

  onBotNotBusy(listener: BotNotBusyListener): () => void {
    this.notBusyListeners.add(listener);
    return () => { this.notBusyListeners.delete(listener); };
  }

  onBotHeartbeat(listener: BotHeartbeatListener): () => void {
    this.heartbeatListeners.add(listener);
    return () => { this.heartbeatListeners.delete(listener); };
  }

  onExecHostAlive(cb: (execDeviceId: string) => void): () => void {
    this.execHostAliveListeners.add(cb);
    return () => { this.execHostAliveListeners.delete(cb); };
  }
  private emitExecHostAlive(devId?: string): void {
    if (devId) for (const fn of this.execHostAliveListeners) fn(devId);
  }

  private emitBotNotBusy(botId: number, prevConvId: number | null, nextState: BotPresenceState, wasBusy: boolean): void {
    for (const listener of this.notBusyListeners) listener(botId, prevConvId, nextState, wasBusy);
  }

  private emitBotHeartbeat(botId: number, activeConvId: number | null, activeTurnId: number | null, state: BotPresenceState): void {
    for (const listener of this.heartbeatListeners) listener(botId, activeConvId, activeTurnId, state);
  }

  /**
   * Single authority for Bot presence state (M2 TOPIC_BOT).
   * (bootEpoch, presenceSeq) total order + BF-643-N1 localCleared recovery.
   */
  ingestTopicBot(payload: Record<string, unknown>, opts?: { coalesce?: boolean }): boolean {
    this.reconcileExternalReset();
    const rawBotId = Number(payload.bot_id ?? payload.botId ?? 0);
    const botUid = String(payload.bot_uid ?? payload.botUid ?? '').trim();
    const botId = resolveBotIdByUidFallback(Number.isFinite(rawBotId) ? rawBotId : 0, botUid);
    const seq = Number(payload.presence_seq ?? payload.presenceSeq ?? 0);
    if (!botId || !Number.isFinite(seq)) return false;

    const current = this.rawByBot.get(botId) ?? this.byBot[botId];
    const convUid = String(payload.conv_uid ?? payload.convUid ?? payload.active_conv_uid ?? '').trim();
    const rawActiveConv = Number(payload.active_conv_id ?? payload.activeConvId ?? payload.conv_id ?? 0);
    const resolvedActiveConv = resolveConvIdByUidFallback(
      Number.isFinite(rawActiveConv) ? rawActiveConv : 0,
      convUid,
    );
    const enrichedPayload =
      botId !== rawBotId || (resolvedActiveConv > 0 && resolvedActiveConv !== rawActiveConv)
        ? { ...payload, bot_id: botId, ...(resolvedActiveConv > 0 ? { active_conv_id: resolvedActiveConv } : {}) }
        : payload;
    const parsed = parseRawPresenceEntry(enrichedPayload, current);
    if (!parsed) return false;
    const busy = isBusyPresenceState(parsed.state);
    if (current) {
      // BF-630 + BF-674 R1: Strict execDeviceId equality so Follower IDLE frames (exec_device_id="")
      // are never rejected against a remote host's higher bootEpoch while preserving local ""==="" order.
      const sameExecHost = parsed.execDeviceId === current.execDeviceId;
      const cmp = sameExecHost
        ? comparePresenceVersion(parsed.bootEpoch, parsed.presenceSeq, current.bootEpoch ?? 0, current.presenceSeq)
        : 1;
      if (cmp < 0) return false;
      if (cmp === 0) {
        if (current.localCleared && isBotPresenceBusy(parsed.state)) {
          this.commitBotEntry(botId, { ...parsed, localCleared: false }, opts?.coalesce === true);
          if (parsed.state !== 'OFFLINE') this.emitExecHostAlive(parsed.execDeviceId);
          if (busy) this.emitBotHeartbeat(botId, parsed.activeConvId, parsed.activeTurnId, parsed.state);
          return true;
        }
        if (busy) this.emitBotHeartbeat(botId, parsed.activeConvId, parsed.activeTurnId, parsed.state);
        return false;
      }
    }

    const wasBusy = Boolean(current && (isBusyPresenceState(current.state) || current.canStop));
    const prevConvId = current?.activeConvId ?? null;
    const nextEntry: BotPresenceEntry = { ...parsed, localCleared: false };
    const semanticChanged = hasPresenceSemanticChange(current, nextEntry);
    this.commitBotEntry(botId, nextEntry, opts?.coalesce === true);
    if (parsed.state !== 'OFFLINE') this.emitExecHostAlive(parsed.execDeviceId);
    if (busy) this.emitBotHeartbeat(botId, parsed.activeConvId, parsed.activeTurnId, parsed.state);
    else if (wasBusy || semanticChanged) this.emitBotNotBusy(botId, prevConvId, parsed.state, wasBusy);
    return true;
  }

  applySnapshotPresence(
    entries: readonly (BotPresenceEntry | Record<string, unknown>)[],
    opts?: { bootReset?: boolean },
  ): void {
    this.reconcileExternalReset();
    const bootReset = opts?.bootReset === true;
    const seenBotIds = new Set<number>();
    const settled: Array<{ botId: number; prevConvId: number | null; state: BotPresenceState; wasBusy: boolean }> = [];
    const aliveBusy: BotPresenceEntry[] = [];
    for (const rawItem of entries) {
      if (!rawItem || typeof rawItem !== 'object') continue;
      const rec = rawItem as Record<string, unknown>;
      const rawBotId = Number(rec.botId ?? rec.bot_id ?? 0);
      const botUid = String(rec.bot_uid ?? rec.botUid ?? '').trim();
      const botId = resolveBotIdByUidFallback(Number.isFinite(rawBotId) ? rawBotId : 0, botUid);
      const cur = botId ? (this.rawByBot.get(botId) ?? this.byBot[botId]) : undefined;
      const convUid = String(rec.conv_uid ?? rec.convUid ?? rec.active_conv_uid ?? '').trim();
      const rawActiveConv = Number(rec.activeConvId ?? rec.active_conv_id ?? rec.conv_id ?? 0);
      const resolvedActiveConv = resolveConvIdByUidFallback(Number.isFinite(rawActiveConv) ? rawActiveConv : 0, convUid);
      const enriched =
        botId !== rawBotId || (resolvedActiveConv > 0 && resolvedActiveConv !== rawActiveConv)
          ? { ...rec, botId, bot_id: botId, ...(resolvedActiveConv > 0 ? { activeConvId: resolvedActiveConv, active_conv_id: resolvedActiveConv } : {}) }
          : rawItem;
      const item = parseRawPresenceEntry(enriched, cur);
      if (!item) continue;
      seenBotIds.add(item.botId);
      const sameExecHost = !cur || item.execDeviceId === cur.execDeviceId;
      const cmp = cur
        ? (sameExecHost ? comparePresenceVersion(item.bootEpoch, item.presenceSeq, cur.bootEpoch ?? 0, cur.presenceSeq) : 1)
        : 1;
      if (!cur || bootReset || cmp >= 0 || cur.localCleared === true) {
        const busy = isBusyPresenceState(item.state);
        const nextEntry: BotPresenceEntry = { ...item, localCleared: false };
        const committed = this.commitBotEntry(item.botId, nextEntry);
        if (bootReset && !committed && !this.documentHidden && this.byBot[item.botId]) this.byBot[item.botId] = nextEntry;
        if ((bootReset || cmp > 0) && busy) this.emitExecHostAlive(item.execDeviceId);
        if (busy) aliveBusy.push(item);
        else settled.push({
          botId: item.botId,
          prevConvId: cur?.activeConvId ?? null,
          state: item.state,
          wasBusy: Boolean(cur && (isBusyPresenceState(cur.state) || cur.canStop)),
        });
      }
    }
    if (bootReset) {
      const existingIds = new Set<number>([...this.rawByBot.keys(), ...Object.keys(this.byBot).map((k) => Number(k))]);
      for (const botId of existingIds) {
        if (!botId || botId <= 0 || seenBotIds.has(botId)) continue;
        const cur = this.rawByBot.get(botId) ?? this.byBot[botId];
        if (!cur) continue;
        if (isBusyPresenceState(cur.state) || cur.canStop) {
          const nextIdle: BotPresenceEntry = {
            ...cur, state: 'IDLE', activeTurnId: null, activeConvId: null, turnUid: undefined,
            canStop: false, leaseExpireMs: 0, presenceSeq: 0, bootEpoch: 0, localCleared: false,
          };
          this.commitBotEntry(botId, nextIdle);
          settled.push({ botId, prevConvId: cur.activeConvId ?? null, state: 'IDLE', wasBusy: true });
        } else {
          const resetEntry: BotPresenceEntry = {
            ...cur,
            presenceSeq: 0,
            bootEpoch: 0,
            localCleared: false,
          };
          this.rawByBot.set(botId, resetEntry);
          if (this.documentHidden) {
            if (this.deferredHiddenByBot.has(botId)) {
              this.deferredHiddenByBot.set(botId, resetEntry);
            }
          } else if (this.byBot[botId]) {
            this.byBot[botId] = resetEntry;
          }
        }
      }
    }
    for (const b of aliveBusy) {
      this.emitBotHeartbeat(b.botId, b.activeConvId, b.activeTurnId, b.state);
    }
    for (const s of settled) {
      this.emitBotNotBusy(s.botId, s.prevConvId, s.state, s.wasBusy);
    }
  }

  clearErrorLocal(botId: number): void {
    this.reconcileExternalReset();
    if (!botId || botId <= 0) return;
    const current = this.rawByBot.get(botId) ?? this.byBot[botId];
    if (!current || current.state !== 'ERROR') return;
    this.commitBotEntry(botId, {
      ...current,
      state: 'IDLE',
      activeTurnId: null,
      activeConvId: null,
      canStop: false,
      leaseExpireMs: 0,
      errorSummary: undefined,
    });
  }

  /**
   * Locally clears stale busy/canStop state when streamStore hits heartbeat timeout
   * or receives a terminal stream frame, preserving presenceSeq for future server pushes.
   * QA-W1-06: NEVER clobber WAITING_USER / ERROR / PAUSED / OFFLINE states.
   */
  clearLocalBusy(botId: number, convId?: number): void {
    this.reconcileExternalReset();
    if (!botId || botId <= 0) return;
    const current = this.rawByBot.get(botId) ?? this.byBot[botId];
    if (!current) return;
    if (!isBusyPresenceState(current.state)) return;
    if (
      convId &&
      convId > 0 &&
      current.activeConvId &&
      current.activeConvId > 0 &&
      current.activeConvId !== convId
    ) {
      return;
    }
    this.commitBotEntry(botId, {
      ...current,
      state: 'IDLE',
      activeTurnId: null,
      activeConvId: null,
      canStop: false,
      leaseExpireMs: 0,
      localCleared: true,
    });
  }

  /**
   * BF-643-N1: Clear localCleared flags on WS reconnect so fresh snapshot always heals.
   */
  clearLocalClearedOnReconnect(): void {
    this.reconcileExternalReset();
    this.cancelPendingRaf();
    const hadDeferred = this.deferredHiddenByBot.size + this.pendingRafByBot.size;
    this.deferredHiddenByBot.clear();
    this.pendingRafByBot.clear();
    this.lastFrameCommitMs = 0;
    const candidateIds = new Set<number>([
      ...this.rawByBot.keys(),
      ...Object.keys(this.byBot).map((k) => Number(k)),
    ]);
    let resetCount = hadDeferred;
    for (const id of candidateIds) {
      const visible = this.byBot[id];
      if (visible) {
        const cleared: BotPresenceEntry = { ...visible, localCleared: false, presenceSeq: 0, bootEpoch: 0 };
        this.byBot[id] = cleared;
        this.rawByBot.set(id, cleared);
        resetCount += 1;
      } else {
        this.rawByBot.delete(id);
        resetCount += 1;
      }
    }
    if (resetCount > 0) {
      clientDiagRing.record('CLI_PUSH', 6, 'PRES_WATERMARK_RESET', { count: resetCount }, { coalesceKey: 'reconnect' });
    }
  }

  /**
   * BF-643-N5: Restore busy presence when a live stream snapshot is hydrated
   * after a soft local idle hint.
   */
  restoreBusyFromActiveStream(
    botId: number,
    convId: number,
    turnId: number,
    turnUid?: string,
    phase?: string,
  ): void {
    this.reconcileExternalReset();
    if (!botId || botId <= 0) return;
    const current = this.rawByBot.get(botId) ?? this.byBot[botId];
    if (current && isBotPresenceBusy(current.state)) return;
    if (current && !current.localCleared && current.state !== 'IDLE') return;
    const nextState: BotPresenceState =
      phase === 'streaming' ? 'STREAMING' : 'THINKING';
    this.commitBotEntry(botId, {
      botId,
      state: nextState,
      bootEpoch: current?.bootEpoch ?? 0,
      presenceSeq: current?.presenceSeq ?? 0,
      activeTurnId: turnId > 0 ? turnId : (current?.activeTurnId ?? null),
      activeConvId: convId > 0 ? convId : (current?.activeConvId ?? null),
      ...(turnUid ? { turnUid } : {}),
      execDeviceId: current?.execDeviceId ?? '',
      canStop: true,
      leaseExpireMs: current?.leaseExpireMs ?? 0,
      ...(current?.lastCompletedAtMs ? { lastCompletedAtMs: current.lastCompletedAtMs } : {}),
      localCleared: false,
    });
  }

  get(botId: number): BotPresenceEntry {
    return this.byBot[botId] ?? {
      botId, state: 'IDLE', bootEpoch: 0, presenceSeq: 0,
      activeTurnId: null, activeConvId: null, execDeviceId: '', canStop: false, leaseExpireMs: 0,
    };
  }

  isBusy(botId: number): boolean {
    return isBusyPresenceState(this.get(botId).state);
  }

}

export const presenceStore = new PresenceStore();

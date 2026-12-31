import { BF_ERRORS, FRAME_FLAGS, RPC_LINK_IDS, SENSITIVE_LINK_IDS } from '@botflow/core/protocol';
import {
  advancePushCursorAfterApply, buildWsHelloCursorParams, computeReconnectDelayMs,
  createInitialWsPushCursor, decideWsHelloCursorAction, evaluateForegroundWsAction,
  parseWsHelloAck, resolvePostRecoveryCursor,
  type AccountSessionBarrier, type WsHelloAckInfo, type WsPushCursorState,
} from '@botflow/core/transport';
import { diagRpcOutcomeHook, recordRpcDiag } from './rpc_diag_hooks';
import { getCoreEndpoints, isControlOnlyHost, setRuntimeCoreCredentials } from './host_bridge';
import {
  buildRpcHttpRequest, clearSensitiveObject, DEFAULT_RPC_TIMEOUT_MS, executeHttpRpcTransport,
  QUOTA_RPC_TIMEOUT_MS, RpcError, STALE_SESSION_EPOCH_ERR, wipeBytes,
  type AnyRpcMethodName, type Phase2FrozenRpcMethod, type RpcCallOptions, type RpcErrorShape,
  type RpcTransportFn, type RpcTransportRequest, type RpcTransportResponse,
} from './http_transport';
import { createWsHelloGuard } from './ws_hello_guard';
import { WS_FOREGROUND_PROBE_TIMEOUT_MS, WsKeepaliveController } from './ws_keepalive';

const FROZEN_PHASE2_LINK_IDS: Readonly<Record<Phase2FrozenRpcMethod, number>> = {
  'tool.browser.act': 5656, 'tool.browser.takeover.resolve': 5657,
  'tool.cua.status': 5714, 'tool.cua.upgrade': 5715,
  'workspace.proj_groups.get': 5942, 'workspace.proj_groups.set': 5943,
};
export type {
  AnyRpcMethodName, Phase2FrozenRpcMethod, RpcCallOptions, RpcErrorShape,
  RpcTransportFn, RpcTransportRequest, RpcTransportResponse, WsHelloAckInfo, WsPushCursorState,
};
export { clearSensitiveObject, DEFAULT_RPC_TIMEOUT_MS, QUOTA_RPC_TIMEOUT_MS, RpcError, wipeBytes };

export interface PushMessageEvent { topic: number; seq?: number; gap?: boolean; errorCode?: number; event?: string; sessionEpoch?: number; socketGen?: number; payload: Record<string, unknown>; }
export interface WsOpenMeta { readonly bootChanged?: boolean; readonly needSnapshot?: boolean; readonly socketGen?: number; }
export type PushHandler = (msg: PushMessageEvent) => void;
export type ConnStateListener = (state: 'connected' | 'reconnecting' | 'offline', rttMs?: number) => void;
export type WsOpenListener = (isReconnect: boolean, meta?: WsOpenMeta) => void;
export type NeedSnapshotHandler = (ack: WsHelloAckInfo, bootChanged: boolean) => Promise<void>;
interface PendingSnapshotRecovery { ack: WsHelloAckInfo; bootChanged: boolean; targetServerPushSeq: number | null; targetBootId: string; futureCursorReset: boolean; wsEpoch: number; gen: number; retries: number; }
const SNAPSHOT_RECOVERY_MAX_RETRIES = 3;

class BotFlowRpcClient {
  private seq = 1;
  private ws: WebSocket | null = null;
  private pushHandlers = new Set<PushHandler>();
  private connListeners = new Set<ConnStateListener>();
  private wsOpenListeners = new Set<WsOpenListener>();
  private needSnapshotHandler: NeedSnapshotHandler | null = null;
  private reconnectTimer: ReturnType<typeof setTimeout> | null = null;
  private reconnectAttempt = 0;
  private connState: 'connected' | 'reconnecting' | 'offline' = 'offline';
  private hasOpenedOnce = false;
  private disposed = false;
  private documentHidden = false;
  private suspendedForBackground = false;
  private authRejected = false;
  private handshakeStartedAtMs = 0;
  private lastWsEndpoint = '';
  private cursorEpoch = 0;
  private socketGen = 0;
  private sessionBarrier: AccountSessionBarrier | null = null;
  private unsubSessionBarrier: (() => void) | null = null;
  private lastBoundSessionEpoch = 0;
  private snapshotRecoveryPendingGen: number | null = null;
  private pendingSnapshotRecovery: PendingSnapshotRecovery | null = null;
  private snapshotRecoveryInFlightGen: number | null = null;
  private snapshotRetryTimer: ReturnType<typeof setTimeout> | null = null;
  private recoveryResolvedListeners = new Set<(gen: number) => void>();
  private pushCursor: WsPushCursorState = createInitialWsPushCursor();
  private helloGuard = createWsHelloGuard();
  private readonly keepalive = new WsKeepaliveController({
    sendPing: (sock) => {
      const pingId = this.seq++;
      sock.send(JSON.stringify({ id: pingId, linkId: RPC_LINK_IDS['dm.ping'], method: 'dm.ping', params: {} }));
    },
    onTimeout: (sock) => {
      if (this.disposed || this.ws !== sock) return;
      recordRpcDiag('CLI_WS', 4, 'WS_PING_TIMEOUT', { attempt: this.reconnectAttempt }, { coalesceKey: 'ws_ping_to' });
      this.reconnectNow();
    },
  });

  private clearReconnectTimer(): void { if (this.reconnectTimer !== null) { clearTimeout(this.reconnectTimer); this.reconnectTimer = null; } }
  private clearSnapshotRecovery(): void {
    this.snapshotRecoveryPendingGen = null;
    this.pendingSnapshotRecovery = null;
    this.snapshotRecoveryInFlightGen = null;
    if (this.snapshotRetryTimer !== null) clearTimeout(this.snapshotRetryTimer);
    this.snapshotRetryTimer = null;
  }
  private detachSocket(closeSock = true): void {
    this.clearSnapshotRecovery();
    const prev = this.ws;
    if (!prev) return;
    this.ws = null;
    prev.onopen = prev.onmessage = prev.onclose = prev.onerror = null;
    if (closeSock) try { prev.close(); } catch (err) { void err; }
  }
  getSocketGen(): number { return this.socketGen; }
  isRecoveryPending(gen = this.socketGen): boolean { return this.snapshotRecoveryPendingGen !== null && this.snapshotRecoveryPendingGen === gen; }
  setRecoveryPending(gen: number, pending: boolean): void {
    if (gen !== this.socketGen) return;
    if (pending) { this.snapshotRecoveryPendingGen = gen; return; }
    const wasPending = this.snapshotRecoveryPendingGen === gen;
    this.snapshotRecoveryPendingGen = null;
    if (wasPending) for (const fn of this.recoveryResolvedListeners) fn(gen);
  }
  onRecoveryResolved(fn: (gen: number) => void): () => void {
    this.recoveryResolvedListeners.add(fn);
    return () => { this.recoveryResolvedListeners.delete(fn); };
  }
  getPushCursor(): Readonly<WsPushCursorState> { return { ...this.pushCursor }; }
  resetPushCursor(): void { this.cursorEpoch += 1; this.socketGen += 1; this.clearSnapshotRecovery(); this.pushCursor = createInitialWsPushCursor(); }
  getSessionEpoch(): number { return this.sessionBarrier ? this.sessionBarrier.sessionEpoch : this.lastBoundSessionEpoch; }
  setSessionBarrier(barrier: AccountSessionBarrier | null): void {
    this.unsubSessionBarrier?.(); this.unsubSessionBarrier = null;
    this.sessionBarrier = barrier;
    if (!barrier) { this.lastBoundSessionEpoch = 0; return; }
    this.lastBoundSessionEpoch = barrier.sessionEpoch;
    this.unsubSessionBarrier = barrier.onChange((epoch) => {
      if (epoch === this.lastBoundSessionEpoch) return;
      this.lastBoundSessionEpoch = epoch;
      this.helloGuard.clear(); this.keepalive.stop(); this.clearReconnectTimer(); this.detachSocket(true);
      this.resetPushCursor();
    });
  }
  markPushApplied(seq: number, expectedSocketGen?: number): void {
    if (expectedSocketGen !== undefined && expectedSocketGen !== this.socketGen) return;
    if (this.snapshotRecoveryPendingGen === this.socketGen) return;
    this.pushCursor = advancePushCursorAfterApply(this.pushCursor, seq);
  }
  commitRecoveredPushCursor(serverPushSeq: unknown, bootId?: string, opts?: { readonly forceReset?: boolean; readonly expectedSocketGen?: number }): Readonly<WsPushCursorState> {
    if (opts?.expectedSocketGen !== undefined && opts.expectedSocketGen !== this.socketGen) return this.getPushCursor();
    this.pushCursor = resolvePostRecoveryCursor(this.pushCursor, { ok: true, serverPushSeq, bootId, forceReset: opts?.forceReset });
    if (this.snapshotRecoveryPendingGen === this.socketGen) {
      const resolvedGen = this.socketGen;
      this.clearSnapshotRecovery();
      for (const fn of this.recoveryResolvedListeners) fn(resolvedGen);
    }
    return this.getPushCursor();
  }
  isPushAuthed(): boolean { return Boolean(this.ws && this.ws.readyState === WebSocket.OPEN && this.helloGuard.isAuthed()); }
  setNeedSnapshotHandler(handler: NeedSnapshotHandler | null): () => void {
    this.needSnapshotHandler = handler;
    if (handler && this.pendingSnapshotRecovery && this.snapshotRecoveryPendingGen === this.socketGen && this.pendingSnapshotRecovery.gen === this.socketGen) this.runPendingSnapshotRecovery();
    return () => { if (this.needSnapshotHandler === handler) this.needSnapshotHandler = null; };
  }
  setDocumentHidden(hidden: boolean): void {
    const wasBg = this.documentHidden || this.suspendedForBackground;
    this.documentHidden = hidden;
    this.keepalive.setDocumentHidden(hidden);
    if (hidden) {
      this.clearReconnectTimer();
      if (isControlOnlyHost() && this.ws && (this.ws.readyState === WebSocket.OPEN || this.ws.readyState === WebSocket.CONNECTING)) {
        this.suspendedForBackground = true;
        this.helloGuard.clear(); this.keepalive.stop(); this.detachSocket(true);
        recordRpcDiag('CLI_WS', 6, 'WS_BG_SUSPEND', { reason: 'bg_suspend', control_only: 1 }, { coalesceKey: 'ws_bg_suspend' });
      }
      return;
    }
    const dropped = this.hasOpenedOnce && (!this.ws || this.ws.readyState === WebSocket.CLOSED || this.ws.readyState === WebSocket.CLOSING);
    if (this.suspendedForBackground || dropped) {
      this.suspendedForBackground = false;
      this.reconnectAttempt = 0;
      if (!this.disposed) this.connectPush();
      return;
    }
    this.suspendedForBackground = false;
    if (isControlOnlyHost() && !this.disposed && (wasBg || this.hasOpenedOnce || this.ws !== null)) {
      this.nudgeOnForeground({ forceProbe: true });
    }
  }
  onPush(handler: PushHandler): () => void { this.pushHandlers.add(handler); return () => { this.pushHandlers.delete(handler); }; }
  onConnState(listener: ConnStateListener): () => void { this.connListeners.add(listener); return () => { this.connListeners.delete(listener); }; }
  onWsOpen(listener: WsOpenListener): () => void { this.wsOpenListeners.add(listener); return () => { this.wsOpenListeners.delete(listener); }; }
  private emitConnState(state: 'connected' | 'reconnecting' | 'offline', rttMs?: number): void {
    this.connState = state;
    for (const listener of this.connListeners) listener(state, rttMs);
  }
  private resolveLinkId(method: AnyRpcMethodName): number {
    return (RPC_LINK_IDS as Record<string, number>)[method] ?? (FROZEN_PHASE2_LINK_IDS as Record<string, number>)[method];
  }
  async call<T = Record<string, unknown>>(method: AnyRpcMethodName, params: Record<string, unknown> = {}, opts?: RpcCallOptions): Promise<T> {
    const linkId = this.resolveLinkId(method);
    if (SENSITIVE_LINK_IDS.has(linkId)) {
      throw new RpcError(method, {
        code: BF_ERRORS.BF_SEC_E_SENSITIVE_REQUIRED,
        name: 'BF_SEC_E_SENSITIVE_REQUIRED',
        message: `RPC "${method}" requires callSensitive() with DM_FRAME_F_SENSITIVE (0x04)`,
      });
    }
    return this.execute<T>(method, linkId, params, 0, opts, false);
  }
  async callSensitive<T = Record<string, unknown>>(method: AnyRpcMethodName, sensitiveParams: Record<string, unknown>, opts?: RpcCallOptions): Promise<T> {
    const linkId = this.resolveLinkId(method);
    try {
      return await this.execute<T>(method, linkId, sensitiveParams, FRAME_FLAGS.DM_FRAME_F_SENSITIVE, opts, true);
    } finally { clearSensitiveObject(sensitiveParams); }
  }
  private async execute<T>(
    method: AnyRpcMethodName, linkId: number, params: Record<string, unknown>,
    frameFlags: number, opts: RpcCallOptions | undefined, isSensitive: boolean,
  ): Promise<T> {
    const reqEpoch = this.getSessionEpoch();
    const req = buildRpcHttpRequest(this.seq++, method, linkId, params, frameFlags, opts, isSensitive);
    req.sessionEpoch = reqEpoch;
    req.getCurrentSessionEpoch = () => this.getSessionEpoch();
    req.barrierSignal = this.sessionBarrier?.signal;
    const t0 = Date.now();
    try {
      const resp = await this.fetchTransport(req);
      if (reqEpoch !== this.getSessionEpoch()) throw new RpcError(method, STALE_SESSION_EPOCH_ERR);
      if (!resp.ok) {
        const rpcErr = new RpcError(method, resp.error ?? { code: -1, name: 'RPC_FAILED', message: `RPC ${method} failed` });
        diagRpcOutcomeHook(method, Date.now() - t0, rpcErr);
        throw rpcErr;
      }
      diagRpcOutcomeHook(method, Date.now() - t0);
      return (resp.result ?? {}) as T;
    } catch (err) {
      if (!(err instanceof RpcError)) diagRpcOutcomeHook(method, Date.now() - t0, err);
      throw err;
    } finally { if (isSensitive) wipeBytes(req.bodyBytes); }
  }
  private async fetchTransport(req: RpcTransportRequest): Promise<RpcTransportResponse> { return executeHttpRpcTransport(req); }
  async ping(): Promise<number> {
    const started = performance.now();
    await this.call('dm.ping', {});
    const rtt = Math.max(1, Math.round(performance.now() - started));
    this.emitConnState('connected', rtt);
    return rtt;
  }
  connectPush(): void {
    this.disposed = false;
    if (typeof WebSocket === 'undefined') return;
    if (this.ws && (this.ws.readyState === WebSocket.OPEN || this.ws.readyState === WebSocket.CONNECTING)) return;
    this.detachSocket(true);
    const { wsUrl, authToken } = getCoreEndpoints();
    const cleanWsUrl = wsUrl.split('?')[0] ?? '';
    if (this.lastWsEndpoint && this.lastWsEndpoint !== cleanWsUrl) this.resetPushCursor();
    this.lastWsEndpoint = cleanWsUrl;
    try {
      const wsEpoch = this.getSessionEpoch();
      const gen = ++this.socketGen;
      this.clearSnapshotRecovery();
      const socket = new WebSocket(cleanWsUrl);
      this.ws = socket;
      this.handshakeStartedAtMs = Date.now();
      const isLive = (): boolean => this.ws === socket && this.socketGen === gen && wsEpoch === this.getSessionEpoch();
      const markSocketAuthed = (meta?: WsOpenMeta): void => {
        if (!isLive()) return;
        this.helloGuard.markAuthed(() => {
          const isReconnect = this.hasOpenedOnce;
          this.hasOpenedOnce = true;
          this.authRejected = false;
          this.reconnectAttempt = 0;
          this.keepalive.start(socket);
          recordRpcDiag('CLI_WS', 6, 'WS_HELLO_OK', {
            is_reconnect: isReconnect ? 1 : 0, control_only: isControlOnlyHost() ? 1 : 0,
            need_snapshot: meta?.needSnapshot ? 1 : 0,
          });
          if (this.connState !== 'connected') this.emitConnState('connected');
          const openMeta: WsOpenMeta = { ...(meta ?? {}), socketGen: gen };
          for (const listener of this.wsOpenListeners) listener(isReconnect, openMeta);
        });
      };
      socket.onopen = () => {
        if (!isLive()) return;
        this.clearReconnectTimer();
        this.handshakeStartedAtMs = Date.now();
        const helloId = this.seq++;
        const controlOnly = isControlOnlyHost();
        this.helloGuard.startHandshake(socket, helloId, () => {
          if (!isLive()) return;
          recordRpcDiag('CLI_WS', 4, 'WS_HELLO_TIMEOUT', { attempt: this.reconnectAttempt });
          this.emitConnState('reconnecting');
          try { socket.close(); } catch (err) { void err; }
        });
        const helloParams: Record<string, unknown> = {
          role: 'ui',
          device_form_factor: controlOnly ? 'tablet' : 'desktop',
          ...(controlOnly ? { role_tier: 1 } : {}),
          ...buildWsHelloCursorParams(this.pushCursor),
          token: authToken,
        };
        const helloFrame = JSON.stringify({
          id: helloId, linkId: RPC_LINK_IDS['dm.hello'], method: 'dm.hello',
          flags: FRAME_FLAGS.DM_FRAME_F_SENSITIVE, params: helloParams,
        });
        try { socket.send(helloFrame); } finally { clearSensitiveObject(helloParams); }
      };
      socket.onmessage = (ev) => {
        if (!isLive()) return;
        this.keepalive.onFrameReceived(socket);
        try {
          const parsed = JSON.parse(String(ev.data)) as PushMessageEvent & { id?: number; ok?: boolean; result?: Record<string, unknown> };
          if (this.helloGuard.isCurrentHelloId(parsed?.id)) {
            if (parsed.ok === false) {
              this.helloGuard.markRejected();
              this.authRejected = true;
              this.reconnectAttempt = Math.max(this.reconnectAttempt, 1);
              recordRpcDiag('CLI_WS', 4, 'WS_AUTH_REJECT', { attempt: this.reconnectAttempt });
              this.emitConnState('reconnecting');
              try { socket.close(); } catch (err) { void err; }
              return;
            }
            if (parsed.ok === true) { this.handleHelloAck(parsed.result, wsEpoch, gen, markSocketAuthed); return; }
          }
          if (parsed && typeof parsed.topic === 'number') {
            this.clearReconnectTimer();
            if (!this.helloGuard.isAuthed()) markSocketAuthed();
            else if (this.connState !== 'connected') {
              this.authRejected = false;
              this.reconnectAttempt = 0;
              this.emitConnState('connected');
            }
            parsed.sessionEpoch = wsEpoch;
            parsed.socketGen = gen;
            this.dispatchPush(parsed);
          }
        } catch (err) { void err; }
      };
      socket.onclose = (ev) => {
        if (!isLive()) return;
        this.clearSnapshotRecovery();
        this.helloGuard.clear(); this.keepalive.stop(); this.ws = null;
        if (!this.disposed) {
          const code = typeof ev?.code === 'number' ? ev.code : 0;
          recordRpcDiag('CLI_WS', 4, 'WS_CLOSE', { code, attempt: this.reconnectAttempt }, { coalesceKey: 'ws_close' });
          this.scheduleReconnect();
        }
      };
      socket.onerror = () => {
        if (!isLive()) return;
        recordRpcDiag('CLI_WS', 4, 'WS_ERR', { attempt: this.reconnectAttempt }, { coalesceKey: 'ws_err' });
        this.emitConnState('reconnecting');
      };
    } catch { this.scheduleReconnect(); }
  }
  private scheduleSnapshotRecoveryRetry(pending: PendingSnapshotRecovery): void {
    const stale = this.disposed || this.socketGen !== pending.gen || this.getSessionEpoch() !== pending.wsEpoch || this.pendingSnapshotRecovery !== pending;
    if (stale || this.snapshotRetryTimer !== null) return;
    const exhausted = pending.retries >= SNAPSHOT_RECOVERY_MAX_RETRIES;
    const delayMs = exhausted ? 4000 : 1000 * (1 << pending.retries);
    if (!exhausted) pending.retries += 1;
    this.snapshotRetryTimer = setTimeout(() => {
      this.snapshotRetryTimer = null;
      if (this.disposed || this.socketGen !== pending.gen || this.getSessionEpoch() !== pending.wsEpoch || this.pendingSnapshotRecovery !== pending) return;
      if (!exhausted) return this.runPendingSnapshotRecovery();
      recordRpcDiag('CLI_WS', 3, 'WS_SNAP_RECOVERY_RECONNECT', { gen: pending.gen });
      this.reconnectNow();
    }, delayMs);
  }
  private runPendingSnapshotRecovery(): void {
    const [pending, handler] = [this.pendingSnapshotRecovery, this.needSnapshotHandler];
    if (!pending || !handler || this.snapshotRecoveryPendingGen !== pending.gen || this.socketGen !== pending.gen || this.getSessionEpoch() !== pending.wsEpoch || this.snapshotRecoveryInFlightGen === pending.gen) return;
    this.snapshotRecoveryInFlightGen = pending.gen;
    const epoch = this.cursorEpoch;
    void handler(pending.ack, pending.bootChanged).then(
      () => {
        if (this.snapshotRecoveryInFlightGen === pending.gen) this.snapshotRecoveryInFlightGen = null;
        if (this.socketGen !== pending.gen || this.getSessionEpoch() !== pending.wsEpoch) return;
        if (this.cursorEpoch !== epoch) return this.scheduleSnapshotRecoveryRetry(pending);
        this.commitRecoveredPushCursor(pending.targetServerPushSeq, pending.targetBootId, { forceReset: pending.futureCursorReset, expectedSocketGen: pending.gen });
      },
      () => {
        if (this.snapshotRecoveryInFlightGen === pending.gen) this.snapshotRecoveryInFlightGen = null;
        this.scheduleSnapshotRecoveryRetry(pending);
      },
    );
  }
  private handleHelloAck(result: Record<string, unknown> | undefined, wsEpoch: number, gen: number, markAuthed: (meta?: WsOpenMeta) => void): void {
    if (this.socketGen !== gen || wsEpoch !== this.getSessionEpoch()) return;
    const ack = parseWsHelloAck(result);
    const decision = decideWsHelloCursorAction(this.pushCursor, ack);
    if (decision.kind !== 'need_snapshot') {
      this.pushCursor = decision.nextState;
      return markAuthed({ bootChanged: decision.bootChanged, needSnapshot: false });
    }
    const futureCursorReset = !decision.bootChanged && decision.targetServerPushSeq !== null && this.pushCursor.lastPushSeq > decision.targetServerPushSeq;
    this.clearSnapshotRecovery();
    this.snapshotRecoveryPendingGen = gen;
    this.pendingSnapshotRecovery = { ack, bootChanged: decision.bootChanged, targetServerPushSeq: decision.targetServerPushSeq, targetBootId: decision.targetBootId, futureCursorReset, wsEpoch, gen, retries: 0 };
    markAuthed({ bootChanged: decision.bootChanged, needSnapshot: true });
    this.runPendingSnapshotRecovery();
  }

  dispatchPush(msg: PushMessageEvent): void {
    if (typeof msg.sessionEpoch === 'number' && msg.sessionEpoch !== this.getSessionEpoch()) return;
    const tagged = msg.socketGen === undefined ? { ...msg, socketGen: this.socketGen } : msg;
    if (tagged.socketGen !== this.socketGen) return;
    for (const handler of this.pushHandlers) handler(tagged);
  }
  private scheduleReconnect(): void {
    if (this.disposed || this.documentHidden || this.suspendedForBackground || this.reconnectTimer !== null) return;
    const delay = computeReconnectDelayMs(this.reconnectAttempt);
    this.reconnectAttempt += 1;
    this.emitConnState('reconnecting');
    this.reconnectTimer = setTimeout(() => { this.reconnectTimer = null; if (!this.disposed) this.connectPush(); }, delay);
  }
  reconnectNow(creds?: { apiBaseUrl?: string; wsUrl?: string; authToken?: string }): void {
    if (creds) {
      const nextUrl = creds.wsUrl ? creds.wsUrl.split('?')[0] : '';
      if (nextUrl && this.lastWsEndpoint && nextUrl !== this.lastWsEndpoint) this.resetPushCursor();
      setRuntimeCoreCredentials(creds);
    }
    this.disposed = false; this.authRejected = false; this.reconnectAttempt = 0;
    this.helloGuard.clear(); this.keepalive.stop(); this.clearReconnectTimer(); this.detachSocket(true);
    this.connectPush();
  }
  nudgeOnForeground(opts?: { forceProbe?: boolean }): void {
    if (this.disposed || typeof WebSocket === 'undefined') return;
    const wasBg = this.documentHidden || this.suspendedForBackground;
    this.documentHidden = false; this.suspendedForBackground = false;
    this.keepalive.setDocumentHidden(false);
    const action = evaluateForegroundWsAction({
      readyState: this.ws ? this.ws.readyState : null,
      helloAuthed: this.helloGuard.isAuthed(),
      handshakeStartedAtMs: this.handshakeStartedAtMs,
      nowMs: Date.now(), resumedFromBg: wasBg, forceProbe: Boolean(opts?.forceProbe),
    });
    if (action === 'connect_now') { this.reconnectAttempt = 0; this.clearReconnectTimer(); this.connectPush(); }
    else if (action === 'force_recreate') this.reconnectNow();
    else if (action === 'probe_now' && this.ws) this.keepalive.probeNow(this.ws, WS_FOREGROUND_PROBE_TIMEOUT_MS);
  }

  disconnectPush(): void {
    this.disposed = true; this.hasOpenedOnce = false; this.documentHidden = false;
    this.suspendedForBackground = false; this.handshakeStartedAtMs = 0; this.lastWsEndpoint = '';
    this.resetPushCursor(); this.helloGuard.clear(); this.keepalive.stop();
    this.keepalive.setDocumentHidden(false); this.clearReconnectTimer();
    if (this.ws) { this.ws.close(); this.ws = null; }
    this.emitConnState('offline');
  }
}

export const rpcClient = new BotFlowRpcClient();

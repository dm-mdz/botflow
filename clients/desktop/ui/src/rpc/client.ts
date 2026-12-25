import {
  BF_ERRORS,
  RPC_LINK_IDS,
  SENSITIVE_LINK_IDS,
  type RpcMethodName,
} from '../gen/rpc.gen';
import { FRAME_FLAGS } from '../gen/wire.gen';
import { clientDiagRing, diagRpcOutcome } from '../lib/client-diag-ring';
import { getCoreEndpoints, isControlOnlyHost, setRuntimeCoreCredentials } from './host_bridge';
import {
  buildRpcHttpRequest,
  clearSensitiveObject,
  DEFAULT_RPC_TIMEOUT_MS,
  executeHttpRpcTransport,
  QUOTA_RPC_TIMEOUT_MS,
  RpcError,
  wipeBytes,
  type RpcCallOptions,
  type RpcErrorShape,
  type RpcTransportFn,
  type RpcTransportRequest,
  type RpcTransportResponse,
} from './http_transport';
import { createWsHelloGuard } from './ws_hello_guard';
import { WS_FOREGROUND_PROBE_TIMEOUT_MS, WsKeepaliveController } from './ws_keepalive';

export {
  clearSensitiveObject,
  DEFAULT_RPC_TIMEOUT_MS,
  QUOTA_RPC_TIMEOUT_MS,
  RpcError,
  wipeBytes,
  type RpcCallOptions,
  type RpcErrorShape,
  type RpcTransportFn,
  type RpcTransportRequest,
  type RpcTransportResponse,
};

export interface PushMessageEvent {
  topic: number;
  seq?: number;
  gap?: boolean;
  errorCode?: number;
  event?: string;
  payload: Record<string, unknown>;
}

export type PushHandler = (msg: PushMessageEvent) => void;
export type ConnStateListener = (state: 'connected' | 'reconnecting' | 'offline', rttMs?: number) => void;
export type WsOpenListener = (isReconnect: boolean) => void;

class BotFlowRpcClient {
  private seq = 1;
  private ws: WebSocket | null = null;
  private pushHandlers = new Set<PushHandler>();
  private connListeners = new Set<ConnStateListener>();
  private wsOpenListeners = new Set<WsOpenListener>();
  private reconnectTimer: ReturnType<typeof setTimeout> | null = null;
  private reconnectAttempt = 0;
  private connState: 'connected' | 'reconnecting' | 'offline' = 'offline';
  private hasOpenedOnce = false;
  private disposed = false;
  private documentHidden = false;
  private suspendedForBackground = false;
  private helloGuard = createWsHelloGuard();
  private authRejected = false;
  private readonly keepalive = new WsKeepaliveController({
    sendPing: (sock) => {
      const pingId = this.seq++;
      sock.send(JSON.stringify({ id: pingId, linkId: RPC_LINK_IDS['dm.ping'], method: 'dm.ping', params: {} }));
    },
    onTimeout: (sock) => {
      if (this.disposed || this.ws !== sock) return;
      clientDiagRing.record(
        'CLI_WS',
        4,
        'WS_PING_TIMEOUT',
        { attempt: this.reconnectAttempt },
        { coalesceKey: 'ws_ping_to' },
      );
      this.reconnectNow();
    },
  });

  setDocumentHidden(hidden: boolean): void {
    this.documentHidden = hidden;
    this.keepalive.setDocumentHidden(hidden);
    if (hidden) {
      if (this.reconnectTimer !== null) {
        clearTimeout(this.reconnectTimer);
        this.reconnectTimer = null;
      }
      if (
        isControlOnlyHost() &&
        this.ws &&
        (this.ws.readyState === WebSocket.OPEN || this.ws.readyState === WebSocket.CONNECTING)
      ) {
        this.suspendedForBackground = true;
        this.helloGuard.clear();
        this.keepalive.stop();
        const prev = this.ws;
        this.ws = null;
        prev.onopen = null;
        prev.onmessage = null;
        prev.onclose = null;
        prev.onerror = null;
        try { prev.close(); } catch { /* ignore */ }
        clientDiagRing.record(
          'CLI_WS',
          6,
          'WS_BG_SUSPEND',
          { reason: 'bg_suspend', control_only: 1 },
          { coalesceKey: 'ws_bg_suspend' },
        );
      }
      return;
    }
    if (this.suspendedForBackground) {
      this.suspendedForBackground = false;
      this.reconnectAttempt = 0;
      if (!this.disposed) this.connectPush();
    }
  }

  onPush(handler: PushHandler): () => void {
    this.pushHandlers.add(handler);
    return () => {
      this.pushHandlers.delete(handler);
    };
  }

  onConnState(listener: ConnStateListener): () => void {
    this.connListeners.add(listener);
    return () => {
      this.connListeners.delete(listener);
    };
  }

  onWsOpen(listener: WsOpenListener): () => void {
    this.wsOpenListeners.add(listener);
    return () => {
      this.wsOpenListeners.delete(listener);
    };
  }

  private emitConnState(state: 'connected' | 'reconnecting' | 'offline', rttMs?: number): void {
    this.connState = state;
    for (const listener of this.connListeners) {
      listener(state, rttMs);
    }
  }

  async call<T = Record<string, unknown>>(
    method: RpcMethodName,
    params: Record<string, unknown> = {},
    opts?: RpcCallOptions,
  ): Promise<T> {
    const linkId = RPC_LINK_IDS[method];
    if (SENSITIVE_LINK_IDS.has(linkId)) {
      throw new RpcError(method, {
        code: BF_ERRORS.BF_SEC_E_SENSITIVE_REQUIRED,
        name: 'BF_SEC_E_SENSITIVE_REQUIRED',
        message: `RPC "${method}" requires callSensitive() with DM_FRAME_F_SENSITIVE (0x04)`,
      });
    }
    return this.execute<T>(method, linkId, params, 0, opts, false);
  }

  async callSensitive<T = Record<string, unknown>>(
    method: RpcMethodName,
    sensitiveParams: Record<string, unknown>,
    opts?: RpcCallOptions,
  ): Promise<T> {
    const linkId = RPC_LINK_IDS[method];
    try {
      return await this.execute<T>(
        method,
        linkId,
        sensitiveParams,
        FRAME_FLAGS.DM_FRAME_F_SENSITIVE,
        opts,
        true,
      );
    } finally {
      clearSensitiveObject(sensitiveParams);
    }
  }

  private async execute<T>(
    method: RpcMethodName,
    linkId: number,
    params: Record<string, unknown>,
    frameFlags: number,
    opts: RpcCallOptions | undefined,
    isSensitive: boolean
  ): Promise<T> {
    const req = buildRpcHttpRequest(this.seq++, method, linkId, params, frameFlags, opts, isSensitive);
    const t0 = Date.now();
    try {
      const resp = await this.fetchTransport(req);
      if (!resp.ok) {
        const rpcErr = new RpcError(
          method,
          resp.error ?? { code: -1, name: 'RPC_FAILED', message: `RPC ${method} failed` }
        );
        diagRpcOutcome(method, Date.now() - t0, rpcErr);
        throw rpcErr;
      }
      diagRpcOutcome(method, Date.now() - t0);
      return (resp.result ?? {}) as T;
    } catch (err) {
      if (!(err instanceof RpcError)) diagRpcOutcome(method, Date.now() - t0, err);
      throw err;
    } finally {
      if (isSensitive) wipeBytes(req.bodyBytes);
    }
  }

  private async fetchTransport(req: RpcTransportRequest): Promise<RpcTransportResponse> {
    return executeHttpRpcTransport(req);
  }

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
    if (this.ws && (this.ws.readyState === WebSocket.OPEN || this.ws.readyState === WebSocket.CONNECTING)) {
      return;
    }
    if (this.ws) {
      const stale = this.ws;
      this.ws = null;
      stale.onopen = null;
      stale.onmessage = null;
      stale.onclose = null;
      stale.onerror = null;
      try {
        stale.close();
      } catch {
        // Ignore close errors on stale socket
      }
    }
    const { wsUrl, authToken } = getCoreEndpoints();
    // Never append authToken into WebSocket URL query string; authenticate via first-frame sensitive dm.hello
    const cleanWsUrl = wsUrl.split('?')[0];
    try {
      const socket = new WebSocket(cleanWsUrl);
      this.ws = socket;
      const markSocketAuthed = (): void => {
        this.helloGuard.markAuthed(() => {
          const isReconnect = this.hasOpenedOnce;
          this.hasOpenedOnce = true;
          this.authRejected = false;
          this.reconnectAttempt = 0;
          this.keepalive.start(socket);
          clientDiagRing.record('CLI_WS', 6, 'WS_HELLO_OK', {
            is_reconnect: isReconnect ? 1 : 0,
            control_only: isControlOnlyHost() ? 1 : 0,
          });
          if (this.connState !== 'connected') this.emitConnState('connected');
          for (const listener of this.wsOpenListeners) listener(isReconnect);
        });
      };
      socket.onopen = () => {
        if (this.ws !== socket) return;
        if (this.reconnectTimer !== null) { clearTimeout(this.reconnectTimer); this.reconnectTimer = null; }
        const helloId = this.seq++;
        const controlOnly = isControlOnlyHost();
        this.helloGuard.startHandshake(socket, helloId, () => {
          if (this.ws !== socket) return;
          clientDiagRing.record('CLI_WS', 4, 'WS_HELLO_TIMEOUT', { attempt: this.reconnectAttempt });
          this.emitConnState('reconnecting');
          try { socket.close(); } catch { /* ignore */ }
        });
        const helloParams: Record<string, unknown> = {
          role: 'ui',
          device_form_factor: controlOnly ? 'tablet' : 'desktop',
          ...(controlOnly ? { role_tier: 1 } : {}),
          token: authToken,
        };
        const helloFrame = JSON.stringify({
          id: helloId,
          linkId: RPC_LINK_IDS['dm.hello'],
          method: 'dm.hello',
          flags: FRAME_FLAGS.DM_FRAME_F_SENSITIVE,
          params: helloParams,
        });
        try { socket.send(helloFrame); } finally { clearSensitiveObject(helloParams); }
        this.emitConnState('connected');
      };
      socket.onmessage = (ev) => {
        if (this.ws !== socket) return;
        this.keepalive.onFrameReceived(socket);
        try {
          const parsed = JSON.parse(String(ev.data)) as PushMessageEvent & { id?: number; ok?: boolean };
          if (this.helloGuard.isCurrentHelloId(parsed?.id)) {
            if (parsed.ok === false) {
              this.helloGuard.markRejected();
              this.authRejected = true;
              this.reconnectAttempt = Math.max(this.reconnectAttempt, 1);
              clientDiagRing.record('CLI_WS', 4, 'WS_AUTH_REJECT', { attempt: this.reconnectAttempt });
              this.emitConnState('reconnecting');
              try { socket.close(); } catch { /* ignore */ }
              return;
            }
            if (parsed.ok === true) { markSocketAuthed(); return; }
          }
          if (parsed && typeof parsed.topic === 'number') {
            if (this.reconnectTimer !== null) { clearTimeout(this.reconnectTimer); this.reconnectTimer = null; }
            if (!this.helloGuard.isAuthed()) markSocketAuthed();
            else if (this.connState !== 'connected') {
              this.authRejected = false;
              this.reconnectAttempt = 0;
              this.emitConnState('connected');
            }
            this.dispatchPush(parsed);
          }
        } catch {
          // Ignore malformed push frames
        }
      };
      socket.onclose = (ev) => {
        if (this.ws !== socket) return;
        this.helloGuard.clear();
        this.keepalive.stop();
        this.ws = null;
        if (!this.disposed) {
          const code = typeof ev?.code === 'number' ? ev.code : 0;
          clientDiagRing.record(
            'CLI_WS',
            4,
            'WS_CLOSE',
            { code, attempt: this.reconnectAttempt },
            { coalesceKey: 'ws_close' },
          );
          this.scheduleReconnect();
        }
      };
      socket.onerror = () => {
        if (this.ws !== socket) return;
        clientDiagRing.record('CLI_WS', 4, 'WS_ERR', { attempt: this.reconnectAttempt }, { coalesceKey: 'ws_err' });
        this.emitConnState('reconnecting');
      };
    } catch {
      this.scheduleReconnect();
    }
  }

  dispatchPush(msg: PushMessageEvent): void {
    for (const handler of this.pushHandlers) {
      handler(msg);
    }
  }

  private scheduleReconnect(): void {
    if (this.disposed || this.documentHidden || this.suspendedForBackground) return;
    if (this.reconnectTimer !== null) return;
    const delays = [500, 2000, 5000, 15000];
    const delay = delays[Math.min(this.reconnectAttempt, delays.length - 1)];
    this.reconnectAttempt += 1;
    this.emitConnState('reconnecting');
    this.reconnectTimer = setTimeout(() => {
      this.reconnectTimer = null;
      if (!this.disposed) {
        this.connectPush();
      }
    }, delay);
  }

  reconnectNow(creds?: { apiBaseUrl?: string; wsUrl?: string; authToken?: string }): void {
    if (creds) {
      setRuntimeCoreCredentials(creds);
    }
    this.disposed = false;
    this.authRejected = false;
    this.reconnectAttempt = 0;
    this.helloGuard.clear();
    this.keepalive.stop();
    if (this.reconnectTimer !== null) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = null;
    }
    if (this.ws) {
      const prev = this.ws;
      this.ws = null;
      prev.onopen = null;
      prev.onmessage = null;
      prev.onclose = null;
      prev.onerror = null;
      try {
        prev.close();
      } catch {
        // Ignore close errors
      }
    }
    this.connectPush();
  }

  nudgeOnForeground(opts?: { forceProbe?: boolean }): void {
    if (this.disposed || typeof WebSocket === 'undefined') return;
    this.documentHidden = false;
    this.suspendedForBackground = false;
    this.keepalive.setDocumentHidden(false);
    if (!this.ws || this.ws.readyState === WebSocket.CLOSED || this.ws.readyState === WebSocket.CLOSING) {
      this.reconnectAttempt = 0;
      if (this.reconnectTimer !== null) { clearTimeout(this.reconnectTimer); this.reconnectTimer = null; }
      this.connectPush();
      return;
    }
    if (opts?.forceProbe && this.ws.readyState === WebSocket.OPEN && this.helloGuard.isAuthed()) {
      this.keepalive.probeNow(this.ws, WS_FOREGROUND_PROBE_TIMEOUT_MS);
    }
  }

  disconnectPush(): void {
    this.disposed = true;
    this.hasOpenedOnce = false;
    this.documentHidden = false;
    this.suspendedForBackground = false;
    this.helloGuard.clear();
    this.keepalive.stop();
    this.keepalive.setDocumentHidden(false);
    if (this.reconnectTimer !== null) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = null;
    }
    if (this.ws) {
      this.ws.close();
      this.ws = null;
    }
    this.emitConnState('offline');
  }
}

export const rpcClient = new BotFlowRpcClient();

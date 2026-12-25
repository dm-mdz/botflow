export const WS_KEEPALIVE_IDLE_MS = 25_000;
export const WS_PING_PROBE_TIMEOUT_MS = 3_000;
export const WS_FOREGROUND_PROBE_TIMEOUT_MS = 2_500;

export interface WsKeepaliveCallbacks {
  sendPing: (socket: WebSocket) => void;
  onTimeout: (socket: WebSocket) => void;
}

/** Chained-setTimeout WS liveness controller (0 setInterval, BF-684 FE-1). */
export class WsKeepaliveController {
  private activeSocket: WebSocket | null = null;
  private idleTimer: ReturnType<typeof setTimeout> | null = null;
  private probeTimer: ReturnType<typeof setTimeout> | null = null;
  private documentHidden = false;
  private readonly callbacks: WsKeepaliveCallbacks;

  constructor(callbacks: WsKeepaliveCallbacks) {
    this.callbacks = callbacks;
  }

  private clearIdleTimer(): void {
    if (this.idleTimer !== null) {
      clearTimeout(this.idleTimer);
      this.idleTimer = null;
    }
  }

  private clearProbeTimer(): void {
    if (this.probeTimer !== null) {
      clearTimeout(this.probeTimer);
      this.probeTimer = null;
    }
  }

  private scheduleIdleProbe(socket: WebSocket): void {
    this.clearIdleTimer();
    if (this.documentHidden || this.activeSocket !== socket || this.probeTimer !== null) return;
    this.idleTimer = setTimeout(() => {
      this.idleTimer = null;
      this.probeNow(socket, WS_PING_PROBE_TIMEOUT_MS);
    }, WS_KEEPALIVE_IDLE_MS);
  }

  start(socket: WebSocket): void {
    this.stop();
    this.activeSocket = socket;
    if (!this.documentHidden) this.scheduleIdleProbe(socket);
  }

  onFrameReceived(socket: WebSocket | null): void {
    if (!socket || this.activeSocket !== socket) return;
    this.clearProbeTimer();
    this.clearIdleTimer();
    if (!this.documentHidden) this.scheduleIdleProbe(socket);
  }

  probeNow(socket: WebSocket | null, timeoutMs = WS_PING_PROBE_TIMEOUT_MS): void {
    if (!socket || this.activeSocket !== socket) return;
    if (this.probeTimer !== null) return;
    this.clearIdleTimer();
    try {
      this.callbacks.sendPing(socket);
    } catch {
      this.stop();
      this.callbacks.onTimeout(socket);
      return;
    }
    this.probeTimer = setTimeout(() => {
      this.probeTimer = null;
      if (this.activeSocket !== socket) return;
      this.stop();
      this.callbacks.onTimeout(socket);
    }, timeoutMs);
  }

  setDocumentHidden(hidden: boolean): void {
    this.documentHidden = hidden;
    if (hidden) {
      this.clearIdleTimer();
      this.clearProbeTimer();
      return;
    }
    if (this.activeSocket && this.probeTimer === null) {
      this.scheduleIdleProbe(this.activeSocket);
    }
  }

  stop(): void {
    this.activeSocket = null;
    this.clearIdleTimer();
    this.clearProbeTimer();
  }
}

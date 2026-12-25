export const WS_HELLO_TIMEOUT_MS = 5_000;

export interface WsHelloGuard {
  startHandshake(socket: WebSocket, helloReqId: number, onTimeout: () => void): void;
  isCurrentHelloId(id: unknown): boolean;
  isAuthed(): boolean;
  markAuthed(onFirstAuth: () => void): boolean;
  markRejected(): void;
  clear(): void;
}

/**
 * Encapsulates per-WebSocket `dm.hello` authentication state and 5000ms handshake timeout
 * so `wsOpenListeners`, `hasOpenedOnce`, and `reconnectAttempt` reset only after auth succeeds.
 */
export function createWsHelloGuard(timeoutMs = WS_HELLO_TIMEOUT_MS): WsHelloGuard {
  let activeSocket: WebSocket | null = null;
  let helloId: number | null = null;
  let authed = false;
  let timer: ReturnType<typeof setTimeout> | null = null;

  const clearTimer = (): void => {
    if (timer !== null) {
      clearTimeout(timer);
      timer = null;
    }
  };

  return {
    startHandshake(socket, helloReqId, onTimeout) {
      clearTimer();
      activeSocket = socket;
      helloId = helloReqId;
      authed = false;
      timer = setTimeout(() => {
        timer = null;
        if (activeSocket !== socket || authed) return;
        helloId = null;
        onTimeout();
      }, timeoutMs);
    },

    isCurrentHelloId(id) {
      return helloId !== null && typeof id === 'number' && id === helloId;
    },

    isAuthed() {
      return authed;
    },

    markAuthed(onFirstAuth) {
      if (authed) return false;
      authed = true;
      clearTimer();
      onFirstAuth();
      return true;
    },

    markRejected() {
      clearTimer();
      authed = false;
      helloId = null;
    },

    clear() {
      clearTimer();
      activeSocket = null;
      helloId = null;
      authed = false;
    },
  };
}

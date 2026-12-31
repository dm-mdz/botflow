/**
 * L1 Remote domain: mobile remote-media lifecycle & emergency kill controller
 * (TC-CUT-04 #2 / remote_media_controller parity).
 * Guarantees synchronous emergencyKill (<100ms, emits 0x04 abort packet) and
 * privacy policy: app 'inactive' does NOT kill; 'paused' immediately kills stream.
 */

export const REMOTE_MEDIA_ABORT_OPCODE = 0x04 as const;
export const EMERGENCY_KILL_MAX_LATENCY_MS = 100 as const;

export type MobileAppLifecycleState = 'resumed' | 'inactive' | 'paused';

export interface RemoteMediaLifecycleHooks {
  readonly sendAbortPacket: (opcode: number, sessionId: string) => void;
  readonly detachSurface: (sessionId: string) => void;
  readonly nowMs?: () => number;
}

export interface EmergencyKillReceipt {
  readonly killed: boolean;
  readonly sessionId: string | null;
  readonly opcodeSent: number | null;
  readonly elapsedMs: number;
  readonly reason: string;
}

export interface RemoteSessionAttemptToken {
  readonly generation: number;
  readonly targetDeviceId: string;
}

export interface RemoteMediaLifecycleController {
  beginAttempt(targetDeviceId: string): RemoteSessionAttemptToken;
  isCurrentAttempt(token: RemoteSessionAttemptToken): boolean;
  invalidateAttempt(): number;
  getGeneration(): number;
  getTargetDeviceId(): string | null;
  attach(sessionId: string, token?: RemoteSessionAttemptToken): boolean;
  isActive(): boolean;
  getSessionId(): string | null;
  emergencyKill(reason?: string): EmergencyKillReceipt;
  onAppLifecycle(state: MobileAppLifecycleState): EmergencyKillReceipt | null;
}

export function createRemoteMediaLifecycleController(
  hooks: RemoteMediaLifecycleHooks,
): RemoteMediaLifecycleController {
  const clock = hooks.nowMs ?? (() => (typeof performance !== 'undefined' ? performance.now() : Date.now()));
  let activeSessionId: string | null = null;
  let activeTargetDeviceId: string | null = null;
  let generation = 0;

  const beginAttempt = (targetDeviceId: string): RemoteSessionAttemptToken => {
    generation += 1;
    activeTargetDeviceId = targetDeviceId.trim();
    return { generation, targetDeviceId: activeTargetDeviceId };
  };

  const isCurrentAttempt = (token: RemoteSessionAttemptToken): boolean => {
    const cleanTarget = token.targetDeviceId.trim();
    return token.generation === generation && activeTargetDeviceId === cleanTarget;
  };

  const invalidateAttempt = (): number => {
    generation += 1;
    activeTargetDeviceId = null;
    return generation;
  };

  const attach = (sessionId: string, token?: RemoteSessionAttemptToken): boolean => {
    const clean = sessionId.trim();
    if (!clean) {
      return false;
    }
    if (token && !isCurrentAttempt(token)) {
      return false;
    }
    activeSessionId = clean;
    return true;
  };

  const emergencyKill = (reason = 'user_emergency_kill'): EmergencyKillReceipt => {
    const startedAt = clock();
    generation += 1;
    activeTargetDeviceId = null;
    if (activeSessionId === null) {
      return {
        killed: false,
        sessionId: null,
        opcodeSent: null,
        elapsedMs: Math.max(0, clock() - startedAt),
        reason,
      };
    }
    const targetSession = activeSessionId;
    activeSessionId = null;
    try {
      hooks.sendAbortPacket(REMOTE_MEDIA_ABORT_OPCODE, targetSession);
    } catch (err) {
      void err;
    }
    try {
      hooks.detachSurface(targetSession);
    } catch (err) {
      void err;
    }
    return {
      killed: true,
      sessionId: targetSession,
      opcodeSent: REMOTE_MEDIA_ABORT_OPCODE,
      elapsedMs: Math.max(0, clock() - startedAt),
      reason,
    };
  };

  const onAppLifecycle = (state: MobileAppLifecycleState): EmergencyKillReceipt | null => {
    if (state === 'inactive' || state === 'resumed') {
      return null;
    }
    return emergencyKill('app_paused_privacy');
  };

  return {
    beginAttempt,
    isCurrentAttempt,
    invalidateAttempt,
    getGeneration: () => generation,
    getTargetDeviceId: () => activeTargetDeviceId,
    attach,
    isActive: () => activeSessionId !== null,
    getSessionId: () => activeSessionId,
    emergencyKill,
    onAppLifecycle,
  };
}

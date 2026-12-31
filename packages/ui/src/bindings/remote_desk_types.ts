import type { RemoteDisplayInfo, RemoteInputMode } from '@botflow/core/transport';
import { RpcError } from '../rpc/http_transport';

export interface MobileVaultGrantRecord {
  readonly grant_id: string;
  readonly bot_id: number;
  readonly bot_name: string;
  readonly ref_id: string;
  readonly scope: string;
  readonly usage_kind: string;
  readonly mode: string;
  readonly expires_ms?: number;
  readonly remaining_ms?: number;
  readonly expired?: boolean;
  readonly created_ms?: number;
  readonly revoked_ms?: number;
  readonly kind: 'vault_grant' | 'sec_grant';
}

export interface GrantVaultLease30mInput {
  readonly refId: string;
  readonly botId?: number;
  readonly usageKind?: string;
  readonly scopePattern?: string;
  readonly ttlSec?: number;
}

export interface GrantVaultLease30mResult {
  readonly ok: boolean;
  readonly grantId: string;
  readonly mode: string;
  readonly expiresMs: number;
  readonly leaseTtlSec: number;
}

export interface RemoteControlPolicyResult {
  readonly ok: boolean;
  readonly allow_desktop_takeover: boolean;
  readonly active_sessions: number;
  readonly disconnected: number;
  readonly error?: string;
}

export interface RemoteDeviceActiveSession {
  readonly session_id: string;
  readonly state: string;
  readonly viewer_device_id: string;
  readonly viewer_name: string;
  readonly input_mode: RemoteInputMode;
  readonly display_id: number;
  readonly width: number;
  readonly height: number;
  readonly fps: number;
  readonly audio_down: boolean;
  readonly audio_up: boolean;
}

export interface RemoteDevicePopoverSnapshot {
  readonly ok: boolean;
  readonly allowDesktopTakeover: boolean;
  readonly activeSessions: number;
  readonly displays: readonly RemoteDisplayInfo[];
  readonly activeSession: RemoteDeviceActiveSession | null;
  readonly sidecarAvailable: boolean;
  readonly sidecarState: string;
  readonly statusError?: string;
  readonly error?: string;
}

export function parseActiveRemoteSession(raw: unknown): RemoteDeviceActiveSession | null {
  if (!raw || typeof raw !== 'object') return null;
  const r = raw as Record<string, unknown>;
  const sid = String(r.session_id ?? '').trim();
  if (!sid) return null;
  const modeRaw = String(r.input_mode ?? 'shared_yield').trim();
  const input_mode: RemoteInputMode =
    modeRaw === 'view_only' || modeRaw === 'human_exclusive' || modeRaw === 'shared_yield'
      ? modeRaw
      : 'shared_yield';
  return {
    session_id: sid,
    state: String(r.state ?? 'streaming').trim(),
    viewer_device_id: String(r.viewer_device_id ?? '').trim(),
    viewer_name: String(r.viewer_name ?? '').trim(),
    input_mode,
    display_id: Number(r.display_id ?? 0) || 0,
    width: Number(r.width ?? 1920) || 1920,
    height: Number(r.height ?? 1080) || 1080,
    fps: Number(r.fps ?? 30) || 30,
    audio_down: r.audio_down !== false,
    audio_up: Boolean(r.audio_up),
  };
}

export interface RemoteActiveSessionTarget {
  readonly targetDeviceId: string;
  readonly afarSessionId: string | null;
}

export interface RemoteDisplaySetOpResult {
  readonly ok: boolean;
  readonly displayId?: number;
  readonly width?: number;
  readonly height?: number;
  readonly fps?: number;
  readonly error?: string;
}

export interface RemoteInputPolicyOpResult {
  readonly ok: boolean;
  readonly inputMode?: RemoteInputMode;
  readonly error?: string;
}

export interface RemoteOpBasicResult {
  readonly ok: boolean;
  readonly error?: string;
}

export interface CloseDeviceRemoteSessionInput {
  readonly targetDeviceId: string;
  readonly sessionId: string;
  readonly viewerDeviceId: string;
  readonly reason?: string;
}

export interface VaultGrantListRpcResponse {
  readonly grants?: Record<string, unknown>[];
  readonly items?: Record<string, unknown>[];
}

export function formatRemoteDeskError(err: unknown, fallback: string): string {
  if (err instanceof RpcError) return err.errorName || err.message || fallback;
  if (err instanceof Error && err.message) return err.message;
  return fallback;
}

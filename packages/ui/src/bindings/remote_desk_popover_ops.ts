import {
  DM_FRAME_F_SENSITIVE, type DevRemoteDisplaySetReq, type RemoteDeskBridge,
  type RemoteDeskRpcCallDescriptor, type RemoteDisplayInfo, type RemoteInputMode,
} from '@botflow/core/transport';
import { RPC_LINK_IDS, type RpcMethodName } from '@botflow/core/protocol';
import { rpcClient } from '../rpc/client';
import { isControlOnlyHost } from '../rpc/host_bridge';
import { buildRpcHttpRequest, executeHttpRpcTransport, RpcError, wipeBytes } from '../rpc/http_transport';
import {
  formatRemoteDeskError, parseActiveRemoteSession, type CloseDeviceRemoteSessionInput,
  type GrantVaultLease30mInput, type GrantVaultLease30mResult, type MobileVaultGrantRecord,
  type RemoteActiveSessionTarget, type RemoteControlPolicyResult, type RemoteDevicePopoverSnapshot,
  type RemoteDisplaySetOpResult, type RemoteInputPolicyOpResult, type RemoteOpBasicResult,
  type VaultGrantListRpcResponse,
} from './remote_desk_types';

let fallbackSeq = 900_000;
const num = (v: unknown, fb = 0): number => Number(v ?? fb) || fb;
const plainDesc = (method: string, linkId: number, params: Record<string, unknown>): RemoteDeskRpcCallDescriptor => ({
  method, linkId, params, sensitive: false, frameFlags: 0, endpoint: '/rpc', headers: {},
});
const okPolicy = (raw: Record<string, unknown> | null | undefined, allow: boolean): RemoteControlPolicyResult => ({
  ok: true, allow_desktop_takeover: allow, active_sessions: num(raw?.active_sessions), disconnected: num(raw?.disconnected),
});
const errPolicy = (allow: boolean, err: unknown, code: string): RemoteControlPolicyResult => ({
  ok: false, allow_desktop_takeover: allow, active_sessions: 0, disconnected: 0, error: formatRemoteDeskError(err, code),
});

export async function invokeRemoteDeskRpc<T = Record<string, unknown>>(desc: RemoteDeskRpcCallDescriptor): Promise<T> {
  const knownMethod = desc.method as RpcMethodName;
  if (Object.prototype.hasOwnProperty.call(RPC_LINK_IDS, knownMethod)) {
    return desc.sensitive ? rpcClient.callSensitive<T>(knownMethod, { ...desc.params }) : rpcClient.call<T>(knownMethod, { ...desc.params });
  }
  const req = buildRpcHttpRequest(++fallbackSeq, knownMethod, desc.linkId, desc.params, desc.sensitive ? DM_FRAME_F_SENSITIVE : 0, undefined, desc.sensitive);
  try {
    const resp = await executeHttpRpcTransport(req);
    if (!resp.ok) throw new RpcError(knownMethod, resp.error ?? { code: -1, name: 'RPC_FAILED', message: `RPC ${desc.method} failed` });
    return (resp.result ?? {}) as T;
  } finally {
    if (desc.sensitive) wipeBytes(req.bodyBytes);
  }
}

export interface RemoteDeskPopoverStoreAdapter {
  readonly bridge: RemoteDeskBridge;
  getAllowDesktopTakeover(): boolean;
  setAllowDesktopTakeover(v: boolean): void;
  setDisplays(displays: readonly RemoteDisplayInfo[]): void;
  setActiveDisplayMeta(displayId: number, fps: number): void;
  getActiveSessionTarget(): RemoteActiveSessionTarget;
  clearActiveSessionForTarget(targetDeviceId?: string, sessionId?: string): void;
  updateActiveAudioUp(sessionId: string, audioUp: boolean): void;
  applyInputModeUpdate(sessionId: string, mode: RemoteInputMode): void;
}

export async function refreshHostCapabilityOp(adapter: RemoteDeskPopoverStoreAdapter, targetDeviceId: string): Promise<boolean> {
  const [status, policy] = await Promise.all([
    adapter.bridge.getStatus({ target_device_id: targetDeviceId, include_displays: true }).catch(() => null),
    adapter.bridge.getRemoteControlPolicy(targetDeviceId).catch(() => null),
  ]);
  const allowed = Boolean(status?.allow_desktop_takeover ?? policy?.allow_desktop_takeover ?? false);
  adapter.setAllowDesktopTakeover(allowed);
  if (Array.isArray(status?.displays)) adapter.setDisplays(status.displays);
  return allowed;
}

export async function getRemoteControlPolicyOp(adapter: RemoteDeskPopoverStoreAdapter, targetDeviceId?: string): Promise<RemoteControlPolicyResult> {
  try {
    const raw = (await adapter.bridge.getRemoteControlPolicy(targetDeviceId)) as unknown as Record<string, unknown>;
    return okPolicy(raw, Boolean(raw?.allow_desktop_takeover));
  } catch (err) {
    return errPolicy(false, err, 'POLICY_GET_FAILED');
  }
}

export async function setRemoteControlPolicyOp(
  adapter: RemoteDeskPopoverStoreAdapter,
  allowDesktopTakeover: boolean,
  targetDeviceId?: string,
): Promise<RemoteControlPolicyResult> {
  if (isControlOnlyHost()) return errPolicy(adapter.getAllowDesktopTakeover(), null, 'MOBILE_POLICY_SET_FORBIDDEN');
  try {
    const raw = (await adapter.bridge.setRemoteControlPolicy({
      allow_desktop_takeover: allowDesktopTakeover,
      ...(targetDeviceId ? { target_device_id: targetDeviceId } : {}),
    })) as unknown as Record<string, unknown>;
    const allow = Boolean(raw?.allow_desktop_takeover ?? allowDesktopTakeover);
    adapter.setAllowDesktopTakeover(allow);
    if (!allow && targetDeviceId) adapter.clearActiveSessionForTarget(targetDeviceId);
    return okPolicy(raw, allow);
  } catch (err) {
    return errPolicy(adapter.getAllowDesktopTakeover(), err, 'POLICY_SET_FAILED');
  }
}

export async function disconnectAllRemoteControlOp(adapter: RemoteDeskPopoverStoreAdapter, targetDeviceId?: string): Promise<RemoteControlPolicyResult> {
  if (isControlOnlyHost()) {
    const active = adapter.getActiveSessionTarget();
    const target = targetDeviceId || active.targetDeviceId;
    const matchTarget = !targetDeviceId || !active.targetDeviceId || active.targetDeviceId === targetDeviceId;
    if (active.afarSessionId && matchTarget) {
      await adapter.bridge.closeSession({ target_device_id: target, session_id: active.afarSessionId, viewer_device_id: 'mobile_viewer', reason: 'mobile_disconnect' }).catch(() => undefined);
      adapter.clearActiveSessionForTarget(target, active.afarSessionId);
      return okPolicy({ active_sessions: 0, disconnected: 1 }, adapter.getAllowDesktopTakeover());
    }
    if (targetDeviceId) adapter.clearActiveSessionForTarget(targetDeviceId);
    return okPolicy({ active_sessions: 0, disconnected: 0 }, adapter.getAllowDesktopTakeover());
  }
  try {
    const raw = await adapter.bridge.callGuarded<Record<string, unknown>>('dev.remote_control.policy', 6412, {
      action: 'disconnect_all', ...(targetDeviceId ? { target_device_id: targetDeviceId } : {}),
    });
    if (targetDeviceId) adapter.clearActiveSessionForTarget(targetDeviceId);
    return okPolicy(raw, Boolean(raw?.allow_desktop_takeover ?? adapter.getAllowDesktopTakeover()));
  } catch (err) {
    return errPolicy(adapter.getAllowDesktopTakeover(), err, 'DISCONNECT_ALL_FAILED');
  }
}

/** Inspect real per-device Afar status (6440) + policy (6412); never fabricates activeSession on failure. */
export async function inspectDeviceRemoteDeskOp(adapter: RemoteDeskPopoverStoreAdapter, targetDeviceId: string): Promise<RemoteDevicePopoverSnapshot> {
  const [statusRes, policyRes] = await Promise.allSettled([
    adapter.bridge.getStatus({ target_device_id: targetDeviceId, include_displays: true }),
    adapter.bridge.getRemoteControlPolicy(targetDeviceId),
  ]);
  const status = statusRes.status === 'fulfilled' ? statusRes.value : null;
  const policyRaw = policyRes.status === 'fulfilled' ? (policyRes.value as unknown as Record<string, unknown>) : null;
  if (!status) {
    adapter.clearActiveSessionForTarget(targetDeviceId);
    adapter.setDisplays([]);
    const reason = statusRes.status === 'rejected' ? statusRes.reason : policyRes.status === 'rejected' ? policyRes.reason : null;
    const statusError = formatRemoteDeskError(reason, 'REMOTE_STATUS_FAILED');
    if (!policyRaw) {
      return { ok: false, allowDesktopTakeover: false, activeSessions: 0, displays: [], activeSession: null, sidecarAvailable: false, sidecarState: 'unknown', statusError, error: statusError };
    }
    const allow = Boolean(policyRaw.allow_desktop_takeover ?? false);
    adapter.setAllowDesktopTakeover(allow);
    return { ok: true, allowDesktopTakeover: allow, activeSessions: num(policyRaw.active_sessions), displays: [], activeSession: null, sidecarAvailable: false, sidecarState: 'unknown', statusError };
  }
  const allow = Boolean(policyRaw?.allow_desktop_takeover ?? status.allow_desktop_takeover ?? false);
  const displays = Array.isArray(status.displays) ? status.displays : [];
  const activeSession = parseActiveRemoteSession(status.active_session);
  adapter.setAllowDesktopTakeover(allow);
  adapter.setDisplays(displays);
  if (!activeSession) adapter.clearActiveSessionForTarget(targetDeviceId);
  return {
    ok: true, allowDesktopTakeover: allow, activeSessions: Math.max(num(policyRaw?.active_sessions), activeSession ? 1 : 0),
    displays, activeSession, sidecarAvailable: Boolean(status.sidecar_available), sidecarState: String(status.sidecar_state ?? 'stopped'),
  };
}

export async function applyDeviceDisplaySetOp(adapter: RemoteDeskPopoverStoreAdapter, req: DevRemoteDisplaySetReq): Promise<RemoteDisplaySetOpResult> {
  try {
    const resp = await adapter.bridge.setDisplay(req);
    const displayId = resp.display_id ?? req.display_id;
    const fps = resp.fps ?? req.fps;
    adapter.setActiveDisplayMeta(displayId, fps);
    return { ok: true, displayId, width: resp.width ?? req.max_width, height: resp.height ?? req.max_height, fps };
  } catch (err) {
    return { ok: false, error: formatRemoteDeskError(err, 'DISPLAY_SET_FAILED') };
  }
}

export async function applyActiveDisplayProfileOp(adapter: RemoteDeskPopoverStoreAdapter, opts: { displayId: number; maxWidth: number; maxHeight: number; fps: number; viewProfile: 'mini' | 'full' }): Promise<RemoteDisplaySetOpResult> {
  const { targetDeviceId, afarSessionId } = adapter.getActiveSessionTarget();
  if (!targetDeviceId || !afarSessionId) return { ok: false, error: 'NO_ACTIVE_SESSION' };
  return applyDeviceDisplaySetOp(adapter, { target_device_id: targetDeviceId, session_id: afarSessionId, display_id: opts.displayId, max_width: Math.max(0, Math.round(opts.maxWidth)), max_height: Math.max(0, Math.round(opts.maxHeight)), fps: Math.max(15, Math.min(120, Math.round(opts.fps))), chroma444: false, no_cursor: false, force_idr: true, view_profile: opts.viewProfile });
}

export async function applyDeviceInputPolicyOp(
  adapter: RemoteDeskPopoverStoreAdapter,
  req: { targetDeviceId: string; sessionId: string; inputMode: RemoteInputMode; audioDown?: boolean; audioUp?: boolean; releaseModifiers?: boolean },
): Promise<RemoteInputPolicyOpResult> {
  try {
    const audioUp = req.audioUp ?? false;
    adapter.updateActiveAudioUp(req.sessionId, audioUp);
    const resp = await adapter.bridge.setInputPolicy({
      target_device_id: req.targetDeviceId, session_id: req.sessionId, input_mode: req.inputMode,
      audio_down: req.audioDown ?? true, audio_up: audioUp,
      release_modifiers: req.inputMode === 'view_only' ? true : Boolean(req.releaseModifiers),
    });
    const appliedMode = resp.input_mode ?? req.inputMode;
    adapter.applyInputModeUpdate(req.sessionId, appliedMode);
    return { ok: true, inputMode: appliedMode };
  } catch (err) {
    return { ok: false, error: formatRemoteDeskError(err, 'INPUT_POLICY_FAILED') };
  }
}

export async function closeDeviceRemoteSessionOp(adapter: RemoteDeskPopoverStoreAdapter, req: CloseDeviceRemoteSessionInput): Promise<RemoteOpBasicResult> {
  try {
    await adapter.bridge.closeSession({ target_device_id: req.targetDeviceId, session_id: req.sessionId, viewer_device_id: req.viewerDeviceId, reason: req.reason ?? 'user_close' });
    adapter.clearActiveSessionForTarget(req.targetDeviceId, req.sessionId);
    return { ok: true };
  } catch (err) {
    return { ok: false, error: formatRemoteDeskError(err, 'SESSION_CLOSE_FAILED') };
  }
}

export async function refreshMobileVaultGrantsOp(
  invokeRpc: <T>(desc: RemoteDeskRpcCallDescriptor) => Promise<T>,
  lookupBotName: (botId: number) => string,
): Promise<readonly MobileVaultGrantRecord[]> {
  const res = await invokeRpc<VaultGrantListRpcResponse>(plainDesc('sec.vault.grant.list', 4620, {}));
  const raw = Array.isArray(res?.grants) ? res.grants : Array.isArray(res?.items) ? res.items : [];
  return raw.map((r, idx) => {
    const botId = num(r.bot_id);
    const name = typeof r.bot_name === 'string' ? r.bot_name.trim() : '';
    return {
      grant_id: String(r.grant_id ?? r.id ?? `grant_${idx}`).trim(), bot_id: botId,
      bot_name: name || (botId ? lookupBotName(botId) : '') || `Bot #${botId || idx}`,
      ref_id: String(r.ref_id ?? '').trim(), scope: String(r.scope_pattern ?? r.scope ?? '*').trim(),
      usage_kind: String(r.usage_kind ?? '*').trim(), mode: String(r.mode ?? 'lease').trim(),
      expires_ms: num(r.expires_ms), remaining_ms: num(r.remaining_ms), expired: Boolean(r.expired),
      created_ms: num(r.created_ms), revoked_ms: num(r.revoked_ms), kind: r.kind === 'sec_grant' ? 'sec_grant' : 'vault_grant',
    };
  });
}

export async function grantVaultLease30mOp(
  invokeRpc: <T>(desc: RemoteDeskRpcCallDescriptor) => Promise<T>,
  input: GrantVaultLease30mInput,
): Promise<GrantVaultLease30mResult> {
  const ttlSec = input.ttlSec && input.ttlSec > 0 ? Math.trunc(input.ttlSec) : 1800;
  const res = await invokeRpc<Record<string, unknown>>(
    plainDesc('sec.vault.grant.set', 4621, {
      ref_id: input.refId.trim(), usage_kind: input.usageKind?.trim() || '*', scope_pattern: input.scopePattern?.trim() || '*',
      mode: 'lease', ttl_sec: ttlSec,
      ...(typeof input.botId === 'number' && input.botId > 0 ? { bot_id: Math.trunc(input.botId) } : {}),
    }),
  );
  return {
    ok: res?.ok !== false, grantId: String(res?.grant_id ?? '').trim(),
    mode: String(res?.mode ?? 'lease').trim(), expiresMs: num(res?.expires_ms), leaseTtlSec: num(res?.lease_ttl_sec, ttlSec),
  };
}

export async function revokeMobileVaultGrantOp(
  invokeRpc: <T>(desc: RemoteDeskRpcCallDescriptor) => Promise<T>,
  grant: MobileVaultGrantRecord,
): Promise<void> {
  const isSec = grant.kind === 'sec_grant';
  const params = isSec ? { grant_id: grant.grant_id } : { grant_id: grant.grant_id, bot_id: grant.bot_id, ref_id: grant.ref_id };
  await invokeRpc(plainDesc(isSec ? 'sec.grant.revoke' : 'sec.vault.grant.revoke', isSec ? 4617 : 4622, params));
}

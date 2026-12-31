import type { BoundsRect, HostOpResult, NativeRemoteDeskHandle, NativeRemoteDeskOpenResult } from './host_bridge_types';
import {
  BF_AFAR_VIEWER_UNAVAILABLE, buildNativeRemoteDeskTicket, DM_FRAME_F_SENSITIVE,
  FORBIDDEN_CONTROL_ONLY_RPC_IDS, FORBIDDEN_CONTROL_ONLY_RPC_METHODS, normalizeBareHostAddrs,
  REMOTE_DESK_RPC_IDS, REMOTE_TICKET_DEFAULT_TTL_MS, REMOTE_TICKET_MAX_TTL_MS,
  REMOTE_TICKET_MIN_TTL_MS, SENSITIVE_FRAME_FLAGS_HEADER, SENSITIVE_FRAME_FLAGS_VALUE,
  SENSITIVE_RPC_ENDPOINT, type AfarPresentationMode, type DevRemoteControlPolicyResp,
  type DevRemoteDisplaySetReq, type DevRemoteDisplaySetResp, type DevRemoteInputPolicyReq,
  type DevRemoteInputPolicyResp, type DevRemoteSessionCloseReq, type DevRemoteSessionCloseResp,
  type DevRemoteSessionOpenReq, type DevRemoteSessionOpenResp, type DevRemoteStatusReq,
  type DevRemoteStatusResp, type RemoteInputMode, type RemoteViewProfile,
  type SanitizedRemoteSessionOpen,
} from './remote_desk_types';

export interface RemoteDeskRpcCallDescriptor {
  readonly method: string;
  readonly linkId: number;
  readonly params: Record<string, unknown>;
  readonly sensitive: boolean;
  readonly frameFlags: number;
  readonly endpoint: '/rpc' | '/rpc/sensitive';
  readonly headers: Record<string, string>;
}

export type RemoteDeskRpcInvoker = <T = Record<string, unknown>>(req: RemoteDeskRpcCallDescriptor) => Promise<T>;

type NativeRemoteDeskHandleExt = NativeRemoteDeskHandle & {
  setPresentationMode?(mode: AfarPresentationMode): Promise<HostOpResult>;
};

export interface RemoteDeskBridgeOptions {
  readonly invokeRpc: RemoteDeskRpcInvoker;
  readonly isControlOnly: () => boolean;
  readonly getNativeHandle?: () => NativeRemoteDeskHandleExt | undefined;
  readonly convertHostTsToLocalMs?: (hostTsMs: number) => number;
  readonly getHostClockOffsetMs?: () => number;
  readonly nowMs?: () => number;
}

export function calibrateRemoteTicketTiming(
  rawExpiresAtMs: number,
  opts?: Pick<RemoteDeskBridgeOptions, 'convertHostTsToLocalMs' | 'getHostClockOffsetMs' | 'nowMs'>,
): { ticketExpiresAtMs: number; ticketTtlMs: number } {
  const localNow = opts?.nowMs ? opts.nowMs() : Date.now();
  let rawTtl: number = REMOTE_TICKET_DEFAULT_TTL_MS;
  if (Number.isFinite(rawExpiresAtMs) && rawExpiresAtMs > 0) {
    if (opts?.convertHostTsToLocalMs) {
      const calExp = opts.convertHostTsToLocalMs(rawExpiresAtMs);
      rawTtl = Number.isFinite(calExp) && calExp > 0 ? Math.round(calExp - localNow) : Math.round(rawExpiresAtMs - localNow);
    } else {
      const offset = opts?.getHostClockOffsetMs ? opts.getHostClockOffsetMs() : 0;
      const estimatedHostNow = localNow + (Number.isFinite(offset) ? offset : 0);
      rawTtl = Math.round(rawExpiresAtMs - estimatedHostNow);
    }
  }
  const ticketTtlMs = Math.max(REMOTE_TICKET_MIN_TTL_MS, Math.min(REMOTE_TICKET_MAX_TTL_MS, rawTtl));
  return { ticketExpiresAtMs: localNow + ticketTtlMs, ticketTtlMs };
}

export interface SwitchPresentationModeReq {
  readonly target_device_id: string;
  readonly session_id: string;
  readonly presentation: AfarPresentationMode;
  readonly display_id: number;
  readonly max_width: number;
  readonly max_height: number;
  readonly fps?: number;
  readonly chroma444?: boolean;
  readonly no_cursor?: boolean;
  readonly input_mode?: RemoteInputMode;
  readonly audio_down?: boolean;
  readonly audio_up?: boolean;
  readonly clipboard_sync?: boolean;
  readonly rect?: BoundsRect;
}

export interface SwitchPresentationModeResult {
  readonly ok: boolean;
  readonly session_id: string;
  readonly presentation: AfarPresentationMode;
  readonly view_profile: RemoteViewProfile;
  readonly error?: string;
  readonly errorCode?: string;
  readonly display?: DevRemoteDisplaySetResp;
  readonly input?: DevRemoteInputPolicyResp;
}

export function assertControlOnlyRpcAllowed(isControlOnly: boolean, linkId: number, method: string): void {
  if (!isControlOnly) return;
  if (FORBIDDEN_CONTROL_ONLY_RPC_IDS.has(linkId) || FORBIDDEN_CONTROL_ONLY_RPC_METHODS.has(method)) {
    throw new Error(`CONTROL_ONLY_RPC_FORBIDDEN:${linkId}:${method}`);
  }
}

export function sanitizeRemoteSessionOpenResp(resp: DevRemoteSessionOpenResp): SanitizedRemoteSessionOpen {
  const { master_key_b64: _dropped, ...safe } = resp;
  void _dropped;
  return { ...safe, host_addrs: normalizeBareHostAddrs(safe.host_addrs) };
}

function emptyFailedSession(targetDeviceId: string, req: DevRemoteSessionOpenReq): SanitizedRemoteSessionOpen {
  return {
    ok: false,
    session_id: '',
    host_device_id: targetDeviceId,
    host_os: '',
    protocol: 'af_direct_proto_v6',
    cipher: 'chacha20-poly1305',
    hkdf: 'hkdf-sha256',
    ticket_expires_at_ms: 0,
    host_addrs: [],
    video_port: 0,
    input_port: 0,
    audio_port: 0,
    audio_down: false,
    audio_up_available: false,
    display_id: req.display_id,
    width: req.max_width,
    height: req.max_height,
    fps: req.fps,
    chroma444: req.chroma444,
    no_cursor: req.no_cursor,
    input_mode: req.input_mode,
    displays: [],
    view_profile: req.view_profile ?? 'mini',
    clipboard_sync: req.clipboard_sync ?? false,
  };
}

export class RemoteDeskBridge {
  private readonly invokeRpc: RemoteDeskRpcInvoker;
  private readonly isControlOnly: () => boolean;
  private readonly getNativeHandle: () => NativeRemoteDeskHandleExt | undefined;
  private readonly convertHostTsToLocalMs?: (hostTsMs: number) => number;
  private readonly getHostClockOffsetMs?: () => number;
  private readonly nowMs?: () => number;

  constructor(opts: RemoteDeskBridgeOptions) {
    this.invokeRpc = opts.invokeRpc;
    this.isControlOnly = opts.isControlOnly;
    this.getNativeHandle = opts.getNativeHandle ?? (() => undefined);
    this.convertHostTsToLocalMs = opts.convertHostTsToLocalMs;
    this.getHostClockOffsetMs = opts.getHostClockOffsetMs;
    this.nowMs = opts.nowMs;
  }

  private async callRpc<T>(
    method: string,
    linkId: number,
    params: Record<string, unknown>,
    sensitive = false,
  ): Promise<T> {
    assertControlOnlyRpcAllowed(this.isControlOnly(), linkId, method);
    const headers: Record<string, string> = sensitive
      ? { [SENSITIVE_FRAME_FLAGS_HEADER]: SENSITIVE_FRAME_FLAGS_VALUE }
      : {};
    return this.invokeRpc<T>({
      method,
      linkId,
      params,
      sensitive,
      frameFlags: sensitive ? DM_FRAME_F_SENSITIVE : 0,
      endpoint: sensitive ? SENSITIVE_RPC_ENDPOINT : '/rpc',
      headers,
    });
  }

  /** 6412 dev.remote_control.policy — strictly read-only on MOBILE/control-only */
  async getRemoteControlPolicy(targetDeviceId?: string): Promise<DevRemoteControlPolicyResp> {
    return this.callRpc<DevRemoteControlPolicyResp>(
      'dev.remote_control.policy',
      REMOTE_DESK_RPC_IDS.DEV_REMOTE_CONTROL_POLICY,
      { action: 'get', ...(targetDeviceId ? { target_device_id: targetDeviceId } : {}) },
      false,
    );
  }

  async setRemoteControlPolicy(params: Record<string, unknown>): Promise<DevRemoteControlPolicyResp> {
    if (this.isControlOnly()) throw new Error('MOBILE_POLICY_SET_FORBIDDEN');
    return this.callRpc<DevRemoteControlPolicyResp>(
      'dev.remote_control.policy',
      REMOTE_DESK_RPC_IDS.DEV_REMOTE_CONTROL_POLICY,
      { ...params, action: 'set' },
      false,
    );
  }

  /** 6440 dev.remote.status (supports optional request_permissions action) */
  async getStatus(req: DevRemoteStatusReq): Promise<DevRemoteStatusResp> {
    return this.callRpc<DevRemoteStatusResp>(
      'dev.remote.status',
      REMOTE_DESK_RPC_IDS.DEV_REMOTE_STATUS,
      {
        target_device_id: req.target_device_id,
        include_displays: req.include_displays,
        ...(req.request_permissions ? { request_permissions: true } : {}),
        ...(req.permission ? { permission: req.permission } : {}),
      },
      false,
    );
  }

  /**
   * 6436 dev.remote.session.open (DM_FRAME_F_SENSITIVE 0x04 / /rpc/sensitive).
   * Fail-closed with BF_AFAR_VIEWER_UNAVAILABLE when native viewer is absent (0 CUA canvas fallback).
   */
  async openSessionAndAttach(
    req: DevRemoteSessionOpenReq,
    rect: BoundsRect,
    opts?: {
      readonly hostName?: string;
      readonly presentation?: AfarPresentationMode;
      readonly skipClipboardSync?: boolean;
      readonly locale?: string;
    },
  ): Promise<{ session: SanitizedRemoteSessionOpen; nativeResult: NativeRemoteDeskOpenResult }> {
    const handle = this.getNativeHandle();
    if (!handle) {
      return {
        session: emptyFailedSession(req.target_device_id, req),
        nativeResult: { ok: false, error: BF_AFAR_VIEWER_UNAVAILABLE, errorCode: BF_AFAR_VIEWER_UNAVAILABLE },
      };
    }
    const wireReq: Record<string, unknown> = {
      ...req,
      no_cursor: req.no_cursor ?? true,
      view_profile: req.view_profile ?? 'mini',
      clipboard_sync: req.clipboard_sync ?? false,
    };
    const rawResp = await this.callRpc<DevRemoteSessionOpenResp>(
      'dev.remote.session.open',
      REMOTE_DESK_RPC_IDS.DEV_REMOTE_SESSION_OPEN,
      wireReq,
      true,
    );
    const mutableRef = rawResp as unknown as Record<string, unknown>;
    let keyBuf = typeof rawResp.master_key_b64 === 'string' ? rawResp.master_key_b64 : '';
    const sanitized = sanitizeRemoteSessionOpenResp(rawResp);
    try {
      const timing = calibrateRemoteTicketTiming(sanitized.ticket_expires_at_ms, {
        convertHostTsToLocalMs: this.convertHostTsToLocalMs,
        getHostClockOffsetMs: this.getHostClockOffsetMs,
        nowMs: this.nowMs,
      });
      const ticket = buildNativeRemoteDeskTicket({
        sanitized,
        masterKeyB64: keyBuf,
        req,
        timing,
        hostName: opts?.hostName,
        presentation: opts?.presentation,
        skipClipboardSync: opts?.skipClipboardSync,
        locale: opts?.locale,
      });
      const nativeResult = await handle.openSession(ticket, rect);
      return { session: sanitized, nativeResult };
    } finally {
      keyBuf = '';
      if ('master_key_b64' in mutableRef) {
        mutableRef.master_key_b64 = '';
        delete mutableRef.master_key_b64;
      }
    }
  }

  /** 6437 dev.remote.session.close (always sends viewer_device_id) */
  async closeSession(req: DevRemoteSessionCloseReq): Promise<DevRemoteSessionCloseResp> {
    const handle = this.getNativeHandle();
    if (handle) {
      await handle.sendReleaseAll().catch(() => undefined);
      await handle.closeSession(req.reason).catch(() => undefined);
    }
    return this.callRpc<DevRemoteSessionCloseResp>(
      'dev.remote.session.close',
      REMOTE_DESK_RPC_IDS.DEV_REMOTE_SESSION_CLOSE,
      { target_device_id: req.target_device_id, session_id: req.session_id, viewer_device_id: req.viewer_device_id, reason: req.reason },
      false,
    );
  }

  /** 6438 dev.remote.display.set (supports additive view_profile & force_idr) */
  async setDisplay(req: DevRemoteDisplaySetReq): Promise<DevRemoteDisplaySetResp> {
    return this.callRpc<DevRemoteDisplaySetResp>(
      'dev.remote.display.set',
      REMOTE_DESK_RPC_IDS.DEV_REMOTE_DISPLAY_SET,
      { ...req },
      false,
    );
  }

  /** 6439 dev.remote.input.policy (supports additive clipboard_sync) */
  async setInputPolicy(req: DevRemoteInputPolicyReq): Promise<DevRemoteInputPolicyResp> {
    const releaseModifiers = req.input_mode === 'view_only' ? true : req.release_modifiers;
    const handle = this.getNativeHandle();
    if (handle) {
      if (releaseModifiers) await handle.sendReleaseAll().catch(() => undefined);
      await handle.setInputMode(req.input_mode).catch(() => undefined);
      await handle.setAudio({ audioDown: req.audio_down, audioUp: req.audio_up }).catch(() => undefined);
    }
    return this.callRpc<DevRemoteInputPolicyResp>(
      'dev.remote.input.policy',
      REMOTE_DESK_RPC_IDS.DEV_REMOTE_INPUT_POLICY,
      {
        target_device_id: req.target_device_id,
        session_id: req.session_id,
        input_mode: req.input_mode,
        audio_down: req.audio_down,
        audio_up: req.audio_up,
        release_modifiers: releaseModifiers,
        ...(req.clipboard_sync !== undefined ? { clipboard_sync: req.clipboard_sync } : {}),
      },
      false,
    );
  }

  /** BF-823: Switch mini_centered <-> fullscreen keeping identical session_id via 6438(force_idr) + 6439. */
  async switchPresentationMode(req: SwitchPresentationModeReq): Promise<SwitchPresentationModeResult> {
    const viewProfile: RemoteViewProfile = req.presentation === 'fullscreen' ? 'full' : 'mini';
    const prevPres: AfarPresentationMode = req.presentation === 'fullscreen' ? 'mini_centered' : 'fullscreen';
    const handle = this.getNativeHandle();
    if (!handle) {
      return { ok: false, session_id: req.session_id, presentation: req.presentation, view_profile: viewProfile, error: BF_AFAR_VIEWER_UNAVAILABLE, errorCode: BF_AFAR_VIEWER_UNAVAILABLE };
    }
    let switchedNative = false;
    if (typeof handle.setPresentationMode === 'function') {
      const presRes = await handle.setPresentationMode(req.presentation);
      if (!presRes.ok) {
        return { ok: false, session_id: req.session_id, presentation: req.presentation, view_profile: viewProfile, error: presRes.error ?? BF_AFAR_VIEWER_UNAVAILABLE, errorCode: presRes.errorCode ?? BF_AFAR_VIEWER_UNAVAILABLE };
      }
      switchedNative = true;
    }
    if (req.rect) await handle.updateBounds(req.rect).catch(() => undefined);
    try {
      const display = await this.setDisplay({
        target_device_id: req.target_device_id,
        session_id: req.session_id,
        display_id: req.display_id,
        max_width: req.max_width,
        max_height: req.max_height,
        fps: req.fps ?? (viewProfile === 'full' ? 60 : 30),
        chroma444: req.chroma444 ?? false,
        no_cursor: req.no_cursor ?? false,
        force_idr: true,
        view_profile: viewProfile,
      });
      const input = await this.setInputPolicy({
        target_device_id: req.target_device_id,
        session_id: req.session_id,
        input_mode: req.input_mode ?? (viewProfile === 'full' ? 'human_exclusive' : 'shared_yield'),
        audio_down: req.audio_down ?? (viewProfile === 'full'),
        audio_up: req.audio_up ?? false,
        release_modifiers: false,
        clipboard_sync: req.clipboard_sync ?? false,
      });
      const ok = Boolean(display.ok && input.ok);
      if (!ok && switchedNative) await handle.setPresentationMode?.(prevPres).catch(() => undefined);
      return { ok, session_id: req.session_id, presentation: req.presentation, view_profile: viewProfile, display, input };
    } catch (err) {
      if (switchedNative) await handle.setPresentationMode?.(prevPres).catch(() => undefined);
      return { ok: false, session_id: req.session_id, presentation: req.presentation, view_profile: viewProfile, error: err instanceof Error ? err.message : 'SWITCH_PRESENTATION_FAILED' };
    }
  }

  /** Helper exposing guarded generic call for Track B 5650/5656/5657 isolated-browser CAPTCHA hand-back */
  async callGuarded<T>(method: string, linkId: number, params: Record<string, unknown>): Promise<T> {
    return this.callRpc<T>(method, linkId, params, false);
  }
}

import {
  BF_AFAR_VIEWER_UNAVAILABLE, type AfarPresentationMode, type CuaBorderStatePush,
  type CuaBorderStateValue, type NativeRemoteDeskMetrics, type RemoteDeskPushState,
  type RemoteDeskStatePush, type RemoteInputMode, type RemoteTransportMode, type RemoteViewProfile,
} from '../../transport';

export const MOBILE_CDP_MAX_FPS = 5 as const;
export const MOBILE_CDP_MIN_FRAME_INTERVAL_MS = 200 as const;
export const MOBILE_CDP_MAX_FRAME_BYTES = 65_536 as const;
export const MOBILE_CDP_DEFAULT_QUALITY = 55 as const;
export const MOBILE_CDP_FALLBACK_QUALITY = 40 as const;

/** Strictly Afar_C (6436..6440) + Track B isolated-browser CAPTCHA (5650/5656/5657). Zero CUA web-canvas track. */
export type MobileTakeoverTransport = 'idle' | 'cdp_throttled' | 'escalating_afar' | 'afar_hevc' | 'handing_back';

export interface MobileTakeoverSessionState {
  readonly transport: MobileTakeoverTransport;
  readonly projId: number;
  readonly tabId: string;
  readonly todoId: string;
  readonly peerId: string;
  readonly targetDeviceId: string;
  readonly hostDeviceName: string;
  readonly reason: string;
  readonly cdpFrameDataUrl: string | null;
  readonly cdpQuality: number;
  readonly lastFrameAtMs: number;
  readonly minFrameIntervalMs: typeof MOBILE_CDP_MIN_FRAME_INTERVAL_MS;
  readonly maxFrameBytes: typeof MOBILE_CDP_MAX_FRAME_BYTES;
  readonly afarSessionId: string | null;
  readonly afarState: RemoteDeskPushState | null;
  readonly presentation: AfarPresentationMode;
  readonly viewProfile: RemoteViewProfile;
  readonly clipboardSync: boolean;
  readonly transportMode: RemoteTransportMode | null;
  readonly metrics: NativeRemoteDeskMetrics | null;
  readonly inputMode: RemoteInputMode;
  readonly cuaBorderState: CuaBorderStateValue | null;
  readonly cuaAutoExited: boolean;
  readonly cuaReason: string | null;
  readonly cuaRetryDelayMs: number;
  readonly cuaNextRetryAtMs: number;
  readonly errorCode: string | null;
}

export function createIdleMobileTakeoverState(): MobileTakeoverSessionState {
  return {
    transport: 'idle', projId: 0, tabId: '', todoId: '', peerId: '', targetDeviceId: '', hostDeviceName: '',
    reason: '', cdpFrameDataUrl: null, cdpQuality: MOBILE_CDP_DEFAULT_QUALITY, lastFrameAtMs: 0,
    minFrameIntervalMs: MOBILE_CDP_MIN_FRAME_INTERVAL_MS, maxFrameBytes: MOBILE_CDP_MAX_FRAME_BYTES,
    afarSessionId: null, afarState: null, presentation: 'mini_centered', viewProfile: 'mini',
    clipboardSync: false, transportMode: null, metrics: null, inputMode: 'human_exclusive',
    cuaBorderState: null, cuaAutoExited: false, cuaReason: null, cuaRetryDelayMs: 0, cuaNextRetryAtMs: 0, errorCode: null,
  };
}

/** R-2 alignment: live bf_svc_sec.c emits kind="takeover"; forward-compatible with "browser_takeover". */
export function isTakeoverTodoKind(rawKind: unknown): boolean {
  const s = String(rawKind ?? '').trim().toLowerCase();
  return s === 'takeover' || s === 'browser_takeover';
}

export interface MobileCdpScreenshotReq {
  readonly proj_id: number;
  readonly peer_id: string;
  readonly tab_id: string;
  readonly method: 'Page.captureScreenshot';
  readonly params: {
    readonly format: 'jpeg';
    readonly quality: number;
    readonly fromSurface: true;
    readonly max_fps: typeof MOBILE_CDP_MAX_FPS;
    readonly max_bytes: typeof MOBILE_CDP_MAX_FRAME_BYTES;
  };
}

/** Track B isolated-browser CAPTCHA preview (5650): uses peer_id + max_fps:5 + max_bytes:65536. */
export function buildMobileCdpScreenshotReq(
  projId: number,
  peerId: string,
  tabId: string,
  quality: number = MOBILE_CDP_DEFAULT_QUALITY,
): MobileCdpScreenshotReq {
  return {
    proj_id: projId,
    peer_id: peerId,
    tab_id: tabId,
    method: 'Page.captureScreenshot',
    params: {
      format: 'jpeg',
      quality: Math.max(20, Math.min(80, Math.round(quality))),
      fromSurface: true,
      max_fps: MOBILE_CDP_MAX_FPS,
      max_bytes: MOBILE_CDP_MAX_FRAME_BYTES,
    },
  };
}

export function canDispatchCdpFrame(lastFrameAtMs: number, nowMs: number): boolean {
  return lastFrameAtMs <= 0 || nowMs - lastFrameAtMs >= MOBILE_CDP_MIN_FRAME_INTERVAL_MS;
}

export interface AtomicTakeoverHandBackReq {
  readonly proj_id: number;
  readonly tab_id: string;
  readonly todo_id: string;
  readonly action: 'hand_back';
  readonly note?: string;
  readonly origin: string;
  readonly is_human: true;
}

/** Single atomic 5657 tool.browser.takeover.resolve payload (Track B isolated-browser CAPTCHA hand-back). */
export function buildAtomicHandBackReq(input: {
  readonly projId: number;
  readonly tabId: string;
  readonly todoId: string;
  readonly note?: string;
  readonly origin?: string;
}): AtomicTakeoverHandBackReq {
  const cleanTodoId = String(input.todoId).trim();
  if (!cleanTodoId) throw new Error('TAKEOVER_TODO_ID_REQUIRED');
  return {
    proj_id: input.projId,
    tab_id: input.tabId,
    todo_id: cleanTodoId,
    action: 'hand_back',
    ...(input.note ? { note: input.note } : {}),
    origin: input.origin?.trim() || 'mobile_takeover_hud',
    is_human: true,
  };
}

export type MobileTakeoverAction =
  | { readonly type: 'start_cdp'; readonly projId: number; readonly tabId: string; readonly todoId: string; readonly peerId: string; readonly hostDeviceName: string; readonly reason: string }
  | { readonly type: 'start_afar_standalone'; readonly targetDeviceId: string; readonly hostDeviceName: string; readonly presentation?: AfarPresentationMode }
  | { readonly type: 'cdp_frame'; readonly dataUrl: string; readonly atMs: number }
  | { readonly type: 'cdp_overflow' }
  | { readonly type: 'escalate_afar_begin'; readonly presentation?: AfarPresentationMode }
  | { readonly type: 'afar_opened'; readonly sessionId: string; readonly inputMode: RemoteInputMode; readonly presentation?: AfarPresentationMode; readonly viewProfile?: RemoteViewProfile; readonly clipboardSync?: boolean; readonly transportMode?: RemoteTransportMode; readonly cuaBorderState?: CuaBorderStateValue }
  | { readonly type: 'set_presentation'; readonly presentation: AfarPresentationMode }
  | { readonly type: 'clipboard_sync_updated'; readonly clipboardSync: boolean }
  | { readonly type: 'afar_metrics'; readonly metrics: NativeRemoteDeskMetrics }
  | { readonly type: 'viewer_unavailable'; readonly reason?: string }
  | { readonly type: 'remote_desk_push'; readonly push: RemoteDeskStatePush }
  | { readonly type: 'cua_border_push'; readonly push: CuaBorderStatePush }
  | { readonly type: 'input_mode_updated'; readonly inputMode: RemoteInputMode }
  | { readonly type: 'hand_back_begin' }
  | { readonly type: 'error'; readonly code: string }
  | { readonly type: 'reset' };

export function reduceMobileTakeoverState(
  state: MobileTakeoverSessionState,
  action: MobileTakeoverAction,
): MobileTakeoverSessionState {
  switch (action.type) {
    case 'start_cdp':
      return {
        ...createIdleMobileTakeoverState(),
        transport: 'cdp_throttled', projId: action.projId, tabId: action.tabId, todoId: action.todoId,
        peerId: action.peerId, targetDeviceId: action.peerId, hostDeviceName: action.hostDeviceName, reason: action.reason,
      };
    case 'start_afar_standalone': {
      const presentation = action.presentation ?? 'mini_centered';
      return {
        ...createIdleMobileTakeoverState(),
        transport: 'escalating_afar', peerId: action.targetDeviceId, targetDeviceId: action.targetDeviceId,
        hostDeviceName: action.hostDeviceName, presentation, viewProfile: presentation === 'fullscreen' ? 'full' : 'mini',
      };
    }
    case 'cdp_frame':
      return state.transport !== 'cdp_throttled'
        ? state
        : { ...state, cdpFrameDataUrl: action.dataUrl, lastFrameAtMs: action.atMs, errorCode: null };
    case 'cdp_overflow':
      return { ...state, cdpQuality: MOBILE_CDP_FALLBACK_QUALITY };
    case 'escalate_afar_begin': {
      const presentation = action.presentation ?? state.presentation;
      return { ...state, transport: 'escalating_afar', presentation, viewProfile: presentation === 'fullscreen' ? 'full' : 'mini', cdpFrameDataUrl: null, errorCode: null };
    }
    case 'afar_opened': {
      const presentation = action.presentation ?? state.presentation;
      return {
        ...state,
        transport: 'afar_hevc', afarSessionId: action.sessionId, afarState: 'wait_handshake', presentation,
        viewProfile: action.viewProfile ?? (presentation === 'fullscreen' ? 'full' : 'mini'),
        clipboardSync: action.clipboardSync ?? state.clipboardSync,
        transportMode: action.transportMode ?? state.transportMode,
        inputMode: action.inputMode,
        cuaBorderState: action.cuaBorderState ?? state.cuaBorderState,
        errorCode: null,
      };
    }
    case 'set_presentation':
      return { ...state, presentation: action.presentation, viewProfile: action.presentation === 'fullscreen' ? 'full' : 'mini' };
    case 'clipboard_sync_updated':
      return { ...state, clipboardSync: action.clipboardSync };
    case 'afar_metrics':
      return { ...state, metrics: action.metrics };
    case 'viewer_unavailable':
      return { ...state, transport: state.todoId ? 'cdp_throttled' : 'idle', afarSessionId: null, afarState: null, metrics: null, errorCode: BF_AFAR_VIEWER_UNAVAILABLE };
    case 'remote_desk_push': {
      const p = action.push;
      if (state.afarSessionId && p.session_id && p.session_id !== state.afarSessionId) return state;
      if (p.state === 'closed' && state.afarSessionId === null && (state.afarState === 'crashed' || Boolean(state.errorCode))) return state;
      if (p.state === 'disconnected_by_policy' || p.state === 'crashed' || p.state === 'closed') {
        return { ...state, transport: state.todoId ? 'cdp_throttled' : 'idle', afarSessionId: null, afarState: p.state, metrics: null, errorCode: p.state === 'closed' ? null : p.state };
      }
      return { ...state, afarState: p.state, ...(p.input_mode ? { inputMode: p.input_mode } : {}) };
    }
    case 'cua_border_push': {
      const p = action.push;
      return { ...state, cuaBorderState: p.cua_border_state, cuaAutoExited: p.auto_exited, cuaReason: p.reason || null, cuaRetryDelayMs: p.retry_delay_ms, cuaNextRetryAtMs: p.next_retry_at_ms };
    }
    case 'input_mode_updated':
      return { ...state, inputMode: action.inputMode };
    case 'hand_back_begin':
      return { ...state, transport: 'handing_back', cdpFrameDataUrl: null };
    case 'error':
      return { ...state, errorCode: action.code };
    case 'reset':
      return createIdleMobileTakeoverState();
  }
}

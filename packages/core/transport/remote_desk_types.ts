import type { NativeRemoteDeskTicket, NativeRemoteInputMode, RemoteDeskCapabilities } from './host_bridge_types';

export const DM_FRAME_F_SENSITIVE = 0x04 as const;
export const SENSITIVE_RPC_ENDPOINT = '/rpc/sensitive' as const;
export const SENSITIVE_FRAME_FLAGS_HEADER = 'X-BF-Frame-Flags' as const;
export const SENSITIVE_FRAME_FLAGS_VALUE = '4' as const;
export const BF_AFAR_VIEWER_UNAVAILABLE = 'BF_AFAR_VIEWER_UNAVAILABLE' as const;
export const REMOTE_TICKET_MIN_TTL_MS = 1_000 as const;
export const REMOTE_TICKET_MAX_TTL_MS = 60_000 as const;
export const REMOTE_TICKET_DEFAULT_TTL_MS = 30_000 as const;

export const REMOTE_DESK_RPC_IDS = Object.freeze({
  DEV_REMOTE_CONTROL_POLICY: 6412, DEV_REMOTE_SESSION_OPEN: 6436, DEV_REMOTE_SESSION_CLOSE: 6437,
  DEV_REMOTE_DISPLAY_SET: 6438, DEV_REMOTE_INPUT_POLICY: 6439, DEV_REMOTE_STATUS: 6440,
} as const);
export const BROWSER_TAKEOVER_RPC_IDS = Object.freeze({
  TOOL_BROWSER_CDP: 5650, TOOL_BROWSER_ACT: 5656, TOOL_BROWSER_TAKEOVER_RESOLVE: 5657,
} as const);
export const FORBIDDEN_CONTROL_ONLY_RPC_IDS = new Set<number>([5652, 5665]);
export const FORBIDDEN_CONTROL_ONLY_RPC_METHODS = new Set<string>(['tool.browser.autofill', 'tool.cu.lease.release']);

export type RemoteViewerFormFactor = 'phone' | 'tablet' | 'desktop';
export type RemoteInputMode = NativeRemoteInputMode;
export type RemoteViewProfile = 'mini' | 'full';
export type AfarPresentationMode = 'mini_centered' | 'fullscreen';
export type RemoteTransportMode = 'direct_udp' | 'hybrid';
export type RemoteDisplayRotation = 0 | 90 | 180 | 270;
export type RemoteDeskPushState =
  | 'starting' | 'wait_handshake' | 'streaming' | 'input_policy_changed'
  | 'closed' | 'disconnected_by_policy' | 'crashed';
export type CuaBorderStateValue = 'active' | 'paused_human' | 'none';
export type CuaControlMode = 'foreground' | 'background';
export type RemoteDeskPermHint =
  | ''
  | 'macos_accessibility_required'
  | 'macos_screen_capture_required'
  | 'screen_locked';
export type RemoteDeskPermRequestKind = 'accessibility' | 'screen_capture' | 'both';

export interface RemoteRelayInfo { readonly kind: 'sync_chan4'; readonly peer_id: string; readonly max_kbps: number; }

export interface RemoteDisplayInfo {
  readonly display_id: number;
  readonly name: string;
  readonly width: number;
  readonly height: number;
  readonly is_primary: boolean;
  readonly scale?: number;
  readonly origin_x?: number;
  readonly origin_y?: number;
  readonly dpi?: number;
  readonly refresh_hz?: number;
  readonly rotation?: RemoteDisplayRotation;
  readonly is_virtual?: boolean;
}

const IPV4_PORT_RE = /^(\d{1,3}(?:\.\d{1,3}){3}):\d+$/;
const BRACKET_IPV6_RE = /^\[([^\]]+)\](?::\d+)?$/;
const isLoopbackAddr = (ip: string): boolean => ip === '::1' || ip === 'localhost' || ip.startsWith('127.');

/** Strip :port from host_addrs entries (bare-IP contract) and deprioritize loopback. */
export function normalizeBareHostAddrs(raw?: readonly string[] | null): string[] {
  if (!Array.isArray(raw) || raw.length === 0) return [];
  const seen = new Set<string>();
  const nonLoop: string[] = [];
  const loop: string[] = [];
  for (const item of raw) {
    const trimmed = typeof item === 'string' ? item.trim() : '';
    if (!trimmed) continue;
    const bare = (BRACKET_IPV6_RE.exec(trimmed)?.[1] ?? IPV4_PORT_RE.exec(trimmed)?.[1] ?? trimmed).trim();
    if (!bare || seen.has(bare)) continue;
    seen.add(bare);
    (isLoopbackAddr(bare.toLowerCase()) ? loop : nonLoop).push(bare);
  }
  return nonLoop.length > 0 ? nonLoop : loop;
}

/** 6436 dev.remote.session.open (DM_IFACE_MUTATE | DM_IFACE_SENSITIVE 0x04) */
export interface DevRemoteSessionOpenReq {
  readonly target_device_id: string;
  readonly viewer_device_id: string;
  readonly viewer_name: string;
  readonly viewer_form_factor: RemoteViewerFormFactor;
  readonly display_id: number;
  readonly max_width: number;
  readonly max_height: number;
  readonly fps: number;
  readonly chroma444: boolean;
  readonly no_cursor: boolean;
  readonly audio_down: boolean;
  readonly audio_up: boolean;
  readonly input_mode: RemoteInputMode;
  readonly force_takeover: boolean;
  readonly view_profile?: RemoteViewProfile;
  readonly clipboard_sync?: boolean;
  readonly virtual_display?: boolean;
  readonly screen_w?: number;
  readonly screen_h?: number;
  readonly scale?: number;
}

export interface DevRemoteSessionOpenResp {
  readonly ok: boolean;
  readonly session_id: string;
  readonly host_device_id: string;
  readonly host_os: string;
  readonly protocol: 'af_direct_proto_v6';
  readonly cipher: 'chacha20-poly1305';
  readonly hkdf: 'hkdf-sha256';
  readonly master_key_b64: string;
  readonly ticket_expires_at_ms: number;
  readonly host_addrs: readonly string[];
  readonly video_port: number;
  readonly input_port: number;
  readonly audio_port: number;
  readonly audio_down: boolean;
  readonly audio_up_available: boolean;
  readonly audio_err?: string;
  readonly display_id: number;
  readonly width: number;
  readonly height: number;
  readonly fps: number;
  readonly chroma444: boolean;
  readonly no_cursor: boolean;
  readonly input_mode: RemoteInputMode;
  readonly displays: readonly RemoteDisplayInfo[];
  readonly view_profile?: RemoteViewProfile;
  readonly clipboard_sync?: boolean;
  readonly transport_mode?: RemoteTransportMode;
  readonly relay?: RemoteRelayInfo;
  readonly cua_border_state?: CuaBorderStateValue;
  readonly capabilities?: RemoteDeskCapabilities;
  readonly perm_ax?: boolean;
  readonly perm_sc?: boolean;
  readonly perm_hint?: RemoteDeskPermHint;
}

/** Sanitized metadata returned to FE stores — strictly zero master_key_b64 */
export type SanitizedRemoteSessionOpen = Omit<DevRemoteSessionOpenResp, 'master_key_b64'>;

/** 6437 dev.remote.session.close */
export interface DevRemoteSessionCloseReq {
  readonly target_device_id: string;
  readonly session_id: string;
  readonly viewer_device_id: string;
  readonly reason: string;
}
export interface DevRemoteSessionCloseResp {
  readonly ok: boolean;
  readonly closed: boolean;
  readonly session_id: string;
  readonly duration_ms?: number;
  readonly cua_takeover_paused?: boolean;
}

/** 6438 dev.remote.display.set */
export interface DevRemoteDisplaySetReq {
  readonly target_device_id: string;
  readonly session_id: string;
  readonly display_id: number;
  readonly max_width: number;
  readonly max_height: number;
  readonly fps: number;
  readonly chroma444: boolean;
  readonly no_cursor: boolean;
  readonly force_idr: boolean;
  readonly view_profile?: RemoteViewProfile;
}
export interface DevRemoteDisplaySetResp {
  readonly ok: boolean;
  readonly session_id: string;
  readonly display_id: number;
  readonly width: number;
  readonly height: number;
  readonly fps: number;
  readonly chroma444: boolean;
  readonly no_cursor: boolean;
  readonly revision: number;
  readonly view_profile?: RemoteViewProfile;
}

/** 6439 dev.remote.input.policy */
export interface DevRemoteInputPolicyReq {
  readonly target_device_id: string;
  readonly session_id: string;
  readonly input_mode: RemoteInputMode;
  readonly audio_down: boolean;
  readonly audio_up: boolean;
  readonly release_modifiers: boolean;
  readonly clipboard_sync?: boolean;
}
export interface DevRemoteInputPolicyResp {
  readonly ok: boolean;
  readonly session_id: string;
  readonly input_mode: RemoteInputMode;
  readonly audio_down: boolean;
  readonly audio_up: boolean;
  readonly clipboard_sync?: boolean;
  readonly cua_takeover_paused?: boolean;
  readonly cua_border_state?: CuaBorderStateValue;
}

/** 6440 dev.remote.status */
export interface DevRemoteStatusReq {
  readonly target_device_id: string;
  readonly include_displays: boolean;
  readonly request_permissions?: boolean;
  readonly permission?: RemoteDeskPermRequestKind;
}
export interface DevRemoteStatusResp {
  readonly ok: boolean;
  readonly host_device_id: string;
  readonly host_os?: string;
  readonly allow_desktop_takeover: boolean;
  readonly sidecar_available?: boolean;
  readonly sidecar_state?: string;
  readonly transport_mode?: RemoteTransportMode;
  readonly displays?: readonly RemoteDisplayInfo[];
  readonly active_session?: Record<string, unknown> | null;
  readonly capabilities?: RemoteDeskCapabilities;
  readonly perm_ax?: boolean;
  readonly perm_sc?: boolean;
  readonly perm_hint?: RemoteDeskPermHint;
  readonly audio_up_available?: boolean;
  readonly audio_err?: string;
  readonly chroma444?: boolean;
  readonly no_cursor?: boolean;
}

/** 6412 dev.remote_control.policy (MOBILE read-only) */
export interface DevRemoteControlPolicyResp {
  readonly ok?: boolean;
  readonly allow_desktop_takeover: boolean;
  readonly allow_file_ops?: boolean;
  readonly allow_cmd_exec?: boolean;
}

/** TOPIC_TOOL_STATE (topic=11) self-describing push payloads */
export interface RemoteDeskStatePush {
  readonly kind: 'remote_desk_state';
  readonly host_device_id: string;
  readonly session_id: string;
  readonly state: RemoteDeskPushState;
  readonly viewer_device_id: string;
  readonly viewer_name: string;
  readonly input_mode?: RemoteInputMode;
  readonly reason?: string;
  readonly ts_ms: number;
}
export interface CuaBorderStatePush {
  readonly kind: 'cua_border_state';
  readonly cua_border_state: CuaBorderStateValue;
  readonly control_mode: CuaControlMode;
  readonly proj_id: number;
  readonly bot_id: number;
  readonly preempt_count: number;
  readonly retry_base_sec: number;
  readonly retry_delay_ms: number;
  readonly next_retry_at_ms: number;
  readonly auto_exited: boolean;
  readonly reason: string;
}

export interface RemoteDeskHostCapsState {
  readonly capabilities: RemoteDeskCapabilities;
  readonly permHint: RemoteDeskPermHint;
  readonly axBlocked: boolean;
  readonly scBlocked: boolean;
  readonly screenLocked: boolean;
  readonly isMacHost: boolean;
  readonly hostOs: string;
  readonly audioUpAvailable: boolean;
  readonly nativeTouch: boolean;
  readonly supportsVirtualDisplay: boolean;
}

export interface RemoteDeskPermBannerVm {
  readonly visible: boolean;
  readonly textZh: string;
  readonly textEn: string;
  readonly permission?: RemoteDeskPermRequestKind;
}

export function isMacRemoteOs(hostOs?: string): boolean {
  const s = String(hostOs ?? '').trim().toLowerCase();
  return s.includes('mac') || s.includes('darwin');
}

export function extractRemoteDeskCapabilities(
  raw?: {
    readonly capabilities?: RemoteDeskCapabilities;
    readonly perm_ax?: boolean;
    readonly perm_sc?: boolean;
    readonly perm_hint?: string;
    readonly host_os?: string;
    readonly audio_up_available?: boolean;
  } | null,
): RemoteDeskHostCapsState {
  const c = raw?.capabilities ?? {};
  const hostOs = String(c.host_os ?? raw?.host_os ?? '').trim();
  const isMac = hostOs ? isMacRemoteOs(hostOs) : false;
  const axTrusted = typeof c.ax_trusted === 'boolean' ? c.ax_trusted : typeof raw?.perm_ax === 'boolean' ? raw.perm_ax : undefined;
  const scTrusted = typeof c.screen_capture === 'boolean' ? c.screen_capture : typeof raw?.perm_sc === 'boolean' ? raw.perm_sc : undefined;
  const screenLocked = Boolean(c.screen_locked);
  const rawHint = String(raw?.perm_hint ?? '').trim();
  let permHint: RemoteDeskPermHint =
    rawHint === 'macos_accessibility_required' || rawHint === 'macos_screen_capture_required' || rawHint === 'screen_locked'
      ? rawHint
      : '';
  if (!permHint) {
    if (axTrusted === false) permHint = 'macos_accessibility_required';
    else if (scTrusted === false) permHint = 'macos_screen_capture_required';
    else if (screenLocked) permHint = 'screen_locked';
  }
  const audioUpAvailable = Boolean(c.audio_up_available ?? raw?.audio_up_available ?? false);
  const nativeTouch = typeof c.native_touch === 'boolean' ? c.native_touch : false;
  const supportsVirtualDisplay = typeof c.virtual_display === 'boolean' ? c.virtual_display : isMac;
  return {
    capabilities: {
      ...(axTrusted !== undefined ? { ax_trusted: axTrusted } : {}),
      ...(scTrusted !== undefined ? { screen_capture: scTrusted } : {}),
      ...(c.screen_locked !== undefined ? { screen_locked: c.screen_locked } : {}),
      native_touch: nativeTouch,
      virtual_display: supportsVirtualDisplay,
      audio_up_available: audioUpAvailable,
      ...(hostOs ? { host_os: hostOs } : {}),
      ...(typeof c.elevated === 'boolean' ? { elevated: c.elevated } : {}),
    },
    permHint,
    axBlocked: axTrusted === false || permHint === 'macos_accessibility_required',
    scBlocked: scTrusted === false || permHint === 'macos_screen_capture_required',
    screenLocked,
    isMacHost: isMac,
    hostOs,
    audioUpAvailable,
    nativeTouch,
    supportsVirtualDisplay,
  };
}

export function resolveRemotePermBanner(caps?: RemoteDeskHostCapsState | null): RemoteDeskPermBannerVm | null {
  if (!caps) return null;
  if (caps.axBlocked) {
    return {
      visible: true,
      permission: 'accessibility',
      textZh: '宿主机未授予 macOS「辅助功能」权限，当前无法远程操控鼠标键盘，请在宿主机开启后重试',
      textEn: 'Host lacks macOS Accessibility permission — remote mouse/keyboard input is blocked. Enable it on the host and retry.',
    };
  }
  if (caps.scBlocked) {
    return {
      visible: true,
      permission: 'screen_capture',
      textZh: '宿主机未授予 macOS「屏幕录制」权限，无法采集画面，请在宿主机系统设置中授权',
      textEn: 'Host lacks macOS Screen Recording permission — capture is blocked. Grant permission in host System Settings.',
    };
  }
  if (caps.screenLocked) {
    return {
      visible: true,
      textZh: '宿主机当前处于锁屏状态，请解锁后再进行完整操控',
      textEn: 'Host screen is currently locked — unlock the host for full remote control.',
    };
  }
  return null;
}

export function resolveDefaultRemoteOpenParams(opts: {
  readonly presentation?: AfarPresentationMode;
  readonly isModalNativeHost?: boolean;
  readonly viewerFormFactor?: RemoteViewerFormFactor;
  readonly displays: readonly RemoteDisplayInfo[];
  readonly screenWidth?: number;
  readonly screenHeight?: number;
}): {
  readonly presentation: AfarPresentationMode;
  readonly viewProfile: RemoteViewProfile;
  readonly displayId: number;
  readonly maxWidth: number;
  readonly maxHeight: number;
  readonly fps: number;
  readonly noCursor: boolean;
} {
  const presentation: AfarPresentationMode = opts.presentation ?? (opts.isModalNativeHost ? 'fullscreen' : 'mini_centered');
  const isFull = presentation === 'fullscreen';
  const primary = opts.displays.find((d) => d.is_primary) ?? opts.displays[0];
  const displayId = primary?.display_id ?? 0;
  if (!isFull) {
    return { presentation, viewProfile: 'mini', displayId, maxWidth: 1280, maxHeight: 720, fps: 30, noCursor: true };
  }
  const scrW = typeof opts.screenWidth === 'number' && opts.screenWidth >= 640 ? Math.round(opts.screenWidth) : 0;
  const scrH = typeof opts.screenHeight === 'number' && opts.screenHeight >= 480 ? Math.round(opts.screenHeight) : 0;
  const maxWidth = primary && primary.width > 0 ? primary.width : scrW || 2560;
  const maxHeight = primary && primary.height > 0 ? primary.height : scrH || 1440;
  const fps = primary?.refresh_hz && primary.refresh_hz >= 120 ? 120 : 60;
  return { presentation, viewProfile: 'full', displayId, maxWidth, maxHeight, fps, noCursor: true };
}

export function buildNativeRemoteDeskTicket(opts: {
  readonly sanitized: SanitizedRemoteSessionOpen;
  readonly masterKeyB64: string;
  readonly req: DevRemoteSessionOpenReq;
  readonly timing: { readonly ticketExpiresAtMs: number; readonly ticketTtlMs: number };
  readonly hostName?: string;
  readonly presentation?: AfarPresentationMode;
  readonly skipClipboardSync?: boolean;
  readonly locale?: string;
}): NativeRemoteDeskTicket {
  const { sanitized, req, timing } = opts;
  const caps = extractRemoteDeskCapabilities(sanitized);
  const viewProfile: RemoteViewProfile = sanitized.view_profile ?? req.view_profile ?? (opts.presentation === 'fullscreen' ? 'full' : 'mini');
  const presentation: AfarPresentationMode = opts.presentation ?? (viewProfile === 'full' ? 'fullscreen' : 'mini_centered');
  const hostName = (opts.hostName ?? '').trim() || sanitized.host_device_id || req.target_device_id;
  const locale = (opts.locale ?? '').trim();
  const useChineseUI = locale ? !locale.toLowerCase().startsWith('en') : undefined;
  const transportMode = sanitized.transport_mode ?? 'direct_udp';
  return {
    sessionId: sanitized.session_id,
    protocol: sanitized.protocol,
    masterKeyB64: opts.masterKeyB64,
    ticketExpiresAtMs: timing.ticketExpiresAtMs,
    ticketTtlMs: timing.ticketTtlMs,
    hostAddrs: sanitized.host_addrs,
    videoPort: sanitized.video_port,
    inputPort: sanitized.input_port,
    audioPort: sanitized.audio_port,
    width: sanitized.width,
    height: sanitized.height,
    fps: sanitized.fps,
    audioDown: sanitized.audio_down,
    audioUp: Boolean(req.audio_up && caps.audioUpAvailable),
    audioUpAvailable: caps.audioUpAvailable,
    inputMode: sanitized.input_mode,
    hostOs: caps.hostOs,
    hostDeviceId: sanitized.host_device_id,
    hostName,
    deviceName: hostName,
    displayId: sanitized.display_id,
    displays: sanitized.displays as unknown as readonly Record<string, unknown>[],
    chroma444: Boolean(sanitized.chroma444),
    noCursor: Boolean(sanitized.no_cursor ?? req.no_cursor ?? true),
    nativeTouch: caps.nativeTouch,
    supportsVirtualDisplay: caps.supportsVirtualDisplay,
    capabilities: caps.capabilities,
    viewProfile,
    presentation,
    clipboardSync: Boolean(sanitized.clipboard_sync ?? req.clipboard_sync),
    skipClipboardSync: Boolean(opts.skipClipboardSync),
    transportMode,
    hybridRelay: transportMode === 'hybrid' || Boolean(sanitized.relay),
    ...(sanitized.relay ? { relay: sanitized.relay as unknown as Record<string, unknown> } : {}),
    ...(locale ? { locale } : {}),
    ...(useChineseUI !== undefined ? { useChineseUI } : {}),
  };
}

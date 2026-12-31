import { util } from '@kit.ArkTS';
import h264Napi, { AfarMobCallbacks, AfarMobMetricsSnapshot, AfarMobTicketInput } from 'libh264_ohos_napi.so';
import { OhosAudioArbitrator } from './OhosAudioArbitrator';
import { OhosPresentationMode, OhosUnifiedVideoStage } from './OhosUnifiedVideoStage';

export type OhosTouchMode = 'direct_mouse' | 'native_touch' | 'trackpad';
export type OhosOrientationMode = 'auto' | 'landscape' | 'portrait';

export interface OhosDisplayInfo {
  displayId: number;
  name: string;
  width: number;
  height: number;
  isPrimary: boolean;
}

export interface OhosRemoteDeskMetrics {
  connectedAddr: string;
  decodeFps: number;
  rttMs: number;
  packetLossPct: number;
  audioActive: boolean;
}

export interface OhosRemoteDeskFatal {
  code: string;
  message: string;
}

export interface OhosRemoteOpResult {
  ok: boolean;
  error?: string;
}

export interface OhosGestureUiHooks {
  onState?: (state: string, reason?: string) => void;
  onVideoSize?: (w: number, h: number) => void;
  onSecInput?: (active: boolean) => void;
  onRelayTx?: (ch: number, flags: number, datagram: Uint8Array) => void;
  onHoldRing?: (phase: number, xPt: number, yPt: number, progress: number) => void;
  onHaptic?: (style: number) => void;
  onCursorMoved?: (nx: number, ny: number) => void;
}

const VALID_INPUT_MODES: Array<string> = ['shared_yield', 'human_exclusive', 'view_only'];
const VALID_PRESENTATION_MODES: Array<string> = ['mini_centered', 'fullscreen'];
const VALID_TOUCH_MODES: Array<string> = ['direct_mouse', 'native_touch', 'trackpad'];
const HEX16_RE: RegExp = /^[0-9a-fA-F]{16}$/;
const IPV4_RE: RegExp = /^(?:\d{1,3}\.){3}\d{1,3}$/;
const AF_MOB_ST_STREAMING: number = 2;
const AF_MOB_ST_CLOSED: number = 4;
const TICKET_TTL_MIN_MS: number = 1000;
const TICKET_TTL_MAX_MS: number = 60000;
const TICKET_TTL_MAX_SKEW_MS: number = 300000;
const TICKET_TTL_DEFAULT_MS: number = 20000;

export function normalizeAfarHostAddr(raw: string): string {
  const s = raw.trim();
  if (s.length === 0) return '';
  if (s.startsWith('[')) {
    const end = s.indexOf(']');
    return end > 1 ? s.substring(1, end).trim() : '';
  }
  const firstColon = s.indexOf(':');
  const lastColon = s.lastIndexOf(':');
  if (firstColon > 0 && firstColon === lastColon) {
    return s.substring(0, firstColon).trim();
  }
  return s;
}

function rankHostCandidate(addr: string): number {
  if (IPV4_RE.test(addr)) return addr.startsWith('127.') ? 1 : 0;
  return 2;
}

function mapInputModeToNative(mode: string): number {
  if (mode === 'shared_yield') return 0;
  if (mode === 'view_only') return 2;
  return 1;
}

function mapTouchModeToNative(mode: OhosTouchMode): number {
  if (mode === 'native_touch') return 1;
  if (mode === 'trackpad') return 2;
  return 0;
}

export function resolveOhosIsMacHost(hostOsRaw: string): boolean {
  const low = hostOsRaw.trim().toLowerCase();
  if (low.length === 0) return true;
  return low.includes('mac') || low.includes('darwin');
}

export function resolveOhosDefaultTouchMode(isMacHost: boolean, explicitNativeTouch: boolean | null): OhosTouchMode {
  if (explicitNativeTouch === true) return 'native_touch';
  if (explicitNativeTouch === false) return 'direct_mouse';
  return isMacHost ? 'direct_mouse' : 'native_touch';
}

export function resolveOhosHandshakeTtlMs(
  expiresAtMs: number,
  explicitTtlMs: number | null,
  nowMs: number = Date.now(),
): number {
  if (explicitTtlMs !== null) {
    if (!Number.isFinite(explicitTtlMs) || explicitTtlMs <= 0 || explicitTtlMs > TICKET_TTL_MAX_SKEW_MS) {
      return 0;
    }
    return Math.min(Math.max(Math.floor(explicitTtlMs), TICKET_TTL_MIN_MS), TICKET_TTL_MAX_MS);
  }
  if (Number.isFinite(expiresAtMs) && expiresAtMs > 0) {
    const remaining = Math.floor(expiresAtMs - nowMs);
    return Math.min(Math.max(remaining, 1), TICKET_TTL_MAX_MS);
  }
  return TICKET_TTL_DEFAULT_MS;
}

function mapKeyTokenToHid(token: string): number {
  const k = token.trim().toLowerCase();
  if (k.length === 1 && k >= 'a' && k <= 'z') return 0x04 + (k.charCodeAt(0) - 97);
  if (k === '0') return 0x27;
  if (k.length === 1 && k >= '1' && k <= '9') return 0x1e + (k.charCodeAt(0) - 49);
  if (k === 'enter' || k === 'return') return 0x28;
  if (k === 'esc' || k === 'escape') return 0x29;
  if (k === 'backspace' || k === 'bksp') return 0x2a;
  if (k === 'tab') return 0x2b;
  if (k === 'space' || k === ' ') return 0x2c;
  if (k === 'delete' || k === 'del') return 0x4c;
  if (k === 'arrowright' || k === 'right') return 0x4f;
  if (k === 'arrowleft' || k === 'left') return 0x50;
  if (k === 'arrowdown' || k === 'down') return 0x51;
  if (k === 'arrowup' || k === 'up') return 0x52;
  if (k === 'ctrl' || k === 'control') return 0xe0;
  if (k === 'shift') return 0xe1;
  if (k === 'alt' || k === 'option') return 0xe2;
  if (k === 'cmd' || k === 'meta' || k === 'gui' || k === 'command') return 0xe3;
  return 0;
}

/**
 * BF-1071 + BF-1077 + BF-1121: HarmonyOS Remote Desk bridge over `OhosUnifiedVideoStage`,
 * pure-C11 `third/afar-client` (`libafar_mobile_core.a`), and shared `af_mob_gesture.c`.
 */
export class OhosRemoteDeskBridge {
  private audioArbitrator: OhosAudioArbitrator;
  private stopMicFn: () => Promise<void>;
  private stage: OhosUnifiedVideoStage | null = null;
  private active: boolean = false;
  private suspended: boolean = false;
  private localClosing: boolean = false;
  private sessionGen: number = 0;
  private surfaceId: string = '';
  private sessionId: string = '';
  private connectedAddr: string = '';
  private inputMode: string = 'human_exclusive';
  private presentationMode: OhosPresentationMode = 'mini_centered';
  private touchMode: OhosTouchMode = 'direct_mouse';
  private isMacHost: boolean = true;
  private audioDown: boolean = true;
  private audioUp: boolean = false;
  private audioUpAvailable: boolean = false;
  private clipboardSync: boolean = false;
  private displays: Array<OhosDisplayInfo> = [];
  private activeDisplayId: number = 0;
  private activeFps: number = 60;
  private handshakeCompleted: boolean = false;
  private streamingNotified: boolean = false;
  private handshakeDeadlineMs: number = 0;
  private watchdogTimer: number = -1;
  private gestureTickTimer: number = -1;
  private onMetricsCb: ((m: OhosRemoteDeskMetrics) => void) | null = null;
  private onFatalCb: ((f: OhosRemoteDeskFatal) => void) | null = null;
  private hooks: OhosGestureUiHooks = {};

  constructor(
    audioArbitrator: OhosAudioArbitrator,
    stopMicFn: () => Promise<void>,
    stage?: OhosUnifiedVideoStage,
  ) {
    this.audioArbitrator = audioArbitrator;
    this.stopMicFn = stopMicFn;
    this.stage = stage ?? null;
  }

  setAuxCallbacks(
    onVideoSize: (w: number, h: number) => void,
    onSecInput: (active: boolean) => void,
  ): void {
    this.hooks.onVideoSize = onVideoSize;
    this.hooks.onSecInput = onSecInput;
  }

  setUiHooks(hooks: OhosGestureUiHooks): void {
    this.hooks = hooks;
  }

  bindSurfaceId(surfaceId: string): void {
    this.surfaceId = surfaceId;
    if (surfaceId.length > 0) {
      try { h264Napi.afarBindSurface(surfaceId); } catch (_err) {}
      if (this.active) this.reqIdr();
    }
  }

  unbindSurfaceId(): void {
    this.surfaceId = '';
    try { h264Napi.afarUnbindSurface(); } catch (_err) {}
  }

  isActive(): boolean { return this.active; }
  isSuspended(): boolean { return this.suspended; }
  isHandshakeCompleted(): boolean { return this.handshakeCompleted; }
  getPresentationMode(): string { return this.presentationMode; }
  getConnectedAddr(): string { return this.connectedAddr; }
  getIsMacHost(): boolean { return this.isMacHost; }
  getTouchMode(): OhosTouchMode { return this.touchMode; }
  getAudioDown(): boolean { return this.audioDown; }
  getAudioUp(): boolean { return this.audioUp; }
  getAudioUpAvailable(): boolean { return this.audioUpAvailable; }
  getDisplays(): Array<OhosDisplayInfo> { return this.displays; }
  getActiveDisplayId(): number { return this.activeDisplayId; }
  getActiveFps(): number { return this.activeFps; }

  async openSession(
    ticket: Record<string, Object>,
    onMetrics: (m: OhosRemoteDeskMetrics) => void,
    onFatal: (f: OhosRemoteDeskFatal) => void,
  ): Promise<OhosRemoteOpResult> {
    const sid = String(ticket['sessionId'] ?? ticket['session_id'] ?? '').trim();
    const masterKeyB64 = String(ticket['masterKeyB64'] ?? ticket['master_key_b64'] ?? '').trim();
    const videoPort = Number(ticket['videoPort'] ?? ticket['video_port'] ?? 0);
    const inputPort = Number(ticket['inputPort'] ?? ticket['input_port'] ?? 0);
    const audioPort = Number(ticket['audioPort'] ?? ticket['audio_port'] ?? 0);
    const expiresAtMs = Number(ticket['ticketExpiresAtMs'] ?? ticket['ticket_expires_at_ms'] ?? 0);
    const hasExplicitTtl = ticket['ticketTtlMs'] !== undefined || ticket['ticket_ttl_ms'] !== undefined;
    const explicitTtlMs: number | null = hasExplicitTtl
      ? Number(ticket['ticketTtlMs'] ?? ticket['ticket_ttl_ms'] ?? 0)
      : null;
    const initW = Number(ticket['maxWidth'] ?? ticket['max_width'] ?? ticket['width'] ?? ticket['initWidth'] ?? 1920);
    const initH = Number(ticket['maxHeight'] ?? ticket['max_height'] ?? ticket['height'] ?? ticket['initHeight'] ?? 1080);
    const initFps = Number(ticket['fps'] ?? ticket['initFps'] ?? 60);
    const chroma444 = Boolean(ticket['chroma444'] ?? false);
    const transportMode = String(ticket['transportMode'] ?? ticket['transport_mode'] ?? 'direct_udp').trim().toLowerCase();
    const hybridRelay = Boolean(
      ticket['hybridRelay'] ?? ticket['hybrid_relay'] ?? (transportMode === 'hybrid' || ticket['relay'] !== undefined),
    );
    const hostOs = String(ticket['hostOs'] ?? ticket['host_os'] ?? '').trim();
    const isMac = resolveOhosIsMacHost(hostOs);
    const hasNativeTouch = ticket['nativeTouch'] !== undefined || ticket['native_touch'] !== undefined;
    const explicitNt: boolean | null = hasNativeTouch ? Boolean(ticket['nativeTouch'] ?? ticket['native_touch']) : null;
    const defaultTouchMode = resolveOhosDefaultTouchMode(isMac, explicitNt);
    const viewProfile = String(ticket['viewProfile'] ?? ticket['view_profile'] ?? 'mini').trim();
    const rawMode = String(ticket['inputMode'] ?? ticket['input_mode'] ?? 'human_exclusive').trim();
    const resolvedInputMode = VALID_INPUT_MODES.includes(rawMode) ? rawMode : 'human_exclusive';

    const rawHosts = ticket['hostAddrs'] ?? ticket['host_addrs'];
    const hosts: Array<string> = [];
    if (Array.isArray(rawHosts)) {
      const arr = rawHosts as Array<Object>;
      for (let i = 0; i < arr.length; i += 1) {
        const normalized = normalizeAfarHostAddr(String(arr[i] ?? ''));
        if (normalized.length > 0 && !hosts.includes(normalized)) hosts.push(normalized);
      }
    }
    hosts.sort((a: string, b: string) => rankHostCandidate(a) - rankHostCandidate(b));

    const handshakeTtlMs = resolveOhosHandshakeTtlMs(expiresAtMs, explicitTtlMs);
    if (handshakeTtlMs <= 0) return { ok: false, error: 'TICKET_EXPIRED' };
    if (!HEX16_RE.test(sid)) return { ok: false, error: 'AF_MOB_ERR_ARG: invalid 16-hex sessionId' };
    if (!hybridRelay && hosts.length === 0) return { ok: false, error: 'AF_MOB_ERR_ARG: empty hostAddrs' };
    if (!Number.isFinite(videoPort) || videoPort < 0 || videoPort > 65535 ||
      !Number.isFinite(inputPort) || inputPort < 0 || inputPort > 65535 ||
      (!hybridRelay && (videoPort === 0 || inputPort === 0))) {
      return { ok: false, error: 'AF_MOB_ERR_ARG: invalid video/input UDP ports' };
    }
    let masterKeyBytes: Uint8Array;
    try {
      const b64 = new util.Base64Helper();
      masterKeyBytes = b64.decodeSync(masterKeyB64);
    } catch (_err) {
      return { ok: false, error: 'AF_MOB_ERR_ARG: invalid base64 masterKey' };
    }
    if (masterKeyBytes.byteLength !== 32) {
      masterKeyBytes.fill(0);
      return { ok: false, error: 'AF_MOB_ERR_ARG: masterKey must be 32 bytes' };
    }

    await this.closeSession('superseded');
    const myGen = ++this.sessionGen;
    this.localClosing = false;
    this.suspended = false;

    const audioDown = ticket['audioDown'] !== false && ticket['audio_down'] !== false;
    const audioUp = Boolean(ticket['audioUp'] ?? ticket['audio_up'] ?? false);
    const audioUpAvail = Boolean(ticket['audioUpAvailable'] ?? ticket['audio_up_available'] ?? (audioPort > 0));
    if (audioDown || audioUp) {
      await this.audioArbitrator.acquireAfarAudio(audioDown, audioUp, this.stopMicFn);
      if (myGen !== this.sessionGen) {
        masterKeyBytes.fill(0);
        this.audioArbitrator.release('afar_audio');
        return { ok: false, error: 'AF_MOB_ERR_STATE: superseded during audio acquire' };
      }
    }

    this.sessionId = sid;
    this.connectedAddr = hosts.length > 0 ? hosts[0] : 'relay';
    this.inputMode = resolvedInputMode;
    this.presentationMode = viewProfile === 'full' ? 'fullscreen' : 'mini_centered';
    this.isMacHost = isMac;
    this.touchMode = defaultTouchMode;
    this.audioDown = audioDown;
    this.audioUp = audioUp;
    this.audioUpAvailable = audioUpAvail && audioPort > 0;
    this.activeDisplayId = Number(ticket['displayId'] ?? ticket['display_id'] ?? 0) || 0;
    this.activeFps = initFps > 0 ? Math.floor(initFps) : 60;
    this.displays = this.parseDisplays(ticket['displays']);
    const clipFlag = Boolean(ticket['clipboardSync'] ?? ticket['clipboard_sync'] ?? false);
    const skipClip = Boolean(ticket['skipClipboardSync'] ?? ticket['skip_clipboard_sync'] ?? false);
    this.clipboardSync = clipFlag && !skipClip;
    this.handshakeCompleted = false;
    this.streamingNotified = false;
    this.handshakeDeadlineMs = Date.now() + handshakeTtlMs;
    this.onMetricsCb = onMetrics;
    this.onFatalCb = onFatal;

    const sidSurface = this.surfaceId.length > 0 ? this.surfaceId : (this.stage?.getSurfaceId() ?? '');
    if (sidSurface.length > 0) {
      try { h264Napi.afarBindSurface(sidSurface); } catch (_err) {}
    }

    const nativeTicket: AfarMobTicketInput = {
      sessionId: sid,
      masterKey: masterKeyBytes,
      hostAddrs: hosts,
      videoPort: Math.floor(videoPort),
      inputPort: Math.floor(inputPort),
      audioPort: (Number.isFinite(audioPort) && audioPort > 0 && audioPort <= 65535) ? Math.floor(audioPort) : 0,
      initWidth: initW > 0 ? Math.floor(initW) : 1920,
      initHeight: initH > 0 ? Math.floor(initH) : 1080,
      initFps: this.activeFps,
      chroma444: chroma444,
      audioDown: audioDown,
      audioUp: audioUp,
      hybridRelay: hybridRelay,
      inputMode: mapInputModeToNative(resolvedInputMode),
      isMacHost: isMac,
      touchMode: mapTouchModeToNative(defaultTouchMode),
    };

    const notifyStreamingOnce = (reason?: string): void => {
      this.handshakeCompleted = true;
      if (!this.streamingNotified) {
        this.streamingNotified = true;
        this.hooks.onState?.('streaming', reason);
      }
    };

    const nativeCbs: AfarMobCallbacks = {
      onState: (state: number, errCode: number, reason: string) => {
        if (myGen !== this.sessionGen) return;
        if (state === AF_MOB_ST_STREAMING) {
          notifyStreamingOnce(reason.length > 0 ? reason : undefined);
        } else if (state === AF_MOB_ST_CLOSED) {
          if (this.localClosing || !this.active) return;
          const fatalCb = this.onFatalCb;
          void this.closeSession(reason.length > 0 ? reason : 'remote_closed').then(() => {
            if (fatalCb !== null) {
              fatalCb({
                code: errCode !== 0 ? `AF_MOB_ERR_${errCode}` : 'REMOTE_SESSION_CLOSED',
                message: reason.length > 0 ? reason : 'Remote desktop session closed',
              });
            }
          });
        }
      },
      onMetrics: (m: AfarMobMetricsSnapshot) => {
        if (myGen !== this.sessionGen || !this.active) return;
        if (m.vidFramesOk > 0 || m.fps > 0) notifyStreamingOnce('metrics');
        if (this.onMetricsCb !== null) {
          const realAudio = m.audioDownActive !== undefined || m.audioUpActive !== undefined
            ? Boolean(m.audioDownActive || m.audioUpActive)
            : (this.audioDown || this.audioUp);
          this.onMetricsCb({
            connectedAddr: this.connectedAddr,
            decodeFps: m.fps,
            rttMs: m.rttMs,
            packetLossPct: Math.round((m.lossPermille / 10) * 10) / 10,
            audioActive: realAudio,
          });
        }
      },
      onVideoSizeChanged: (w: number, h: number) => {
        if (myGen !== this.sessionGen || !this.active) return;
        if (w > 1 && h > 1) {
          this.stage?.setVideoSize(w, h);
          this.hooks.onVideoSize?.(w, h);
        }
      },
      onSecInput: (secActive: boolean) => {
        if (myGen !== this.sessionGen || !this.active) return;
        this.hooks.onSecInput?.(secActive);
      },
      onRelayTx: (ch: number, flags: number, datagram: Uint8Array) => {
        if (myGen !== this.sessionGen || !this.active) return;
        this.hooks.onRelayTx?.(ch, flags, datagram);
      },
      onHoldRing: (phase: number, xPt: number, yPt: number, progress: number) => {
        if (myGen !== this.sessionGen || !this.active) return;
        this.hooks.onHoldRing?.(phase, xPt, yPt, progress);
      },
      onHaptic: (style: number) => {
        if (myGen !== this.sessionGen || !this.active) return;
        this.hooks.onHaptic?.(style);
      },
      onCursorMoved: (nx: number, ny: number) => {
        if (myGen !== this.sessionGen || !this.active) return;
        this.hooks.onCursorMoved?.(nx, ny);
      },
    };

    let openOk = false;
    let openErr = '';
    try {
      const res = h264Napi.afarOpen(nativeTicket, nativeCbs);
      openOk = Boolean(res?.ok);
      openErr = String(res?.error ?? '');
    } catch (_err) {
      openOk = false;
      openErr = 'AF_MOB_ERR_SYS: afarOpen threw';
    } finally {
      masterKeyBytes.fill(0);
    }

    if (!openOk || myGen !== this.sessionGen) {
      await this.closeSession('open_failed');
      return { ok: false, error: openErr.length > 0 ? openErr : 'afarOpen failed' };
    }

    this.active = true;
    this.stage?.setVideoSize(nativeTicket.initWidth ?? 1920, nativeTicket.initHeight ?? 1080);
    this.stage?.activate('afar', this.presentationMode);
    this.startWatchdog(myGen);
    return { ok: true };
  }

  private parseDisplays(raw: Object | undefined): Array<OhosDisplayInfo> {
    const out: Array<OhosDisplayInfo> = [];
    if (!Array.isArray(raw)) return out;
    const list = raw as Array<Record<string, Object>>;
    for (let i = 0; i < list.length; i += 1) {
      const d = list[i];
      if (!d) continue;
      out.push({
        displayId: Number(d['display_id'] ?? d['displayId'] ?? i) || 0,
        name: String(d['name'] ?? '').trim(),
        width: Number(d['width'] ?? 1920) || 1920,
        height: Number(d['height'] ?? 1080) || 1080,
        isPrimary: Boolean(d['is_primary'] ?? d['isPrimary'] ?? false),
      });
    }
    return out;
  }

  private startWatchdog(gen: number): void {
    this.clearWatchdog();
    this.watchdogTimer = setInterval(() => {
      if (gen !== this.sessionGen || !this.active) { this.clearWatchdog(); return; }
      if (!this.handshakeCompleted && this.handshakeDeadlineMs > 0 && Date.now() >= this.handshakeDeadlineMs) {
        const fatalCb = this.onFatalCb;
        void this.closeSession('ticket_ttl_expired').then(() => {
          if (fatalCb !== null) {
            fatalCb({ code: 'TICKET_TTL_EXPIRED', message: 'Afar session ticket TTL expired before stream ready' });
          }
        });
      }
    }, 500);
  }

  private clearWatchdog(): void {
    if (this.watchdogTimer >= 0) { clearInterval(this.watchdogTimer); this.watchdogTimer = -1; }
  }

  private ensureGestureTick(): void {
    if (this.gestureTickTimer >= 0 || !this.active) return;
    this.gestureTickTimer = setInterval(() => {
      if (!this.active) { this.stopGestureTick(); return; }
      let stillNeeds = false;
      try { stillNeeds = Boolean(h264Napi.afarGestureTick?.(Date.now())); } catch (_err) { stillNeeds = false; }
      if (!stillNeeds) this.stopGestureTick();
    }, 16);
  }

  private stopGestureTick(): void {
    if (this.gestureTickTimer >= 0) { clearInterval(this.gestureTickTimer); this.gestureTickTimer = -1; }
  }

  setPresentationMode(mode: string): OhosRemoteOpResult {
    const trimmed = mode.trim();
    if (!VALID_PRESENTATION_MODES.includes(trimmed)) return { ok: false, error: `Invalid presentation mode: ${trimmed}` };
    this.presentationMode = trimmed as OhosPresentationMode;
    this.stage?.setPresentationMode(this.presentationMode);
    if (trimmed === 'mini_centered') this.cancelAllGestures();
    return { ok: true };
  }

  setTouchMode(mode: string): OhosRemoteOpResult {
    const trimmed = mode.trim();
    if (!VALID_TOUCH_MODES.includes(trimmed)) return { ok: false, error: `Invalid touch mode: ${trimmed}` };
    this.touchMode = trimmed as OhosTouchMode;
    if (this.active) {
      try { h264Napi.afarGestureSetMode?.(mapTouchModeToNative(this.touchMode), Date.now()); } catch (_err) {}
    }
    return { ok: true };
  }

  setGestureViewport(widthPt: number, heightPt: number): void {
    if (!this.active || widthPt <= 1 || heightPt <= 1) return;
    try { h264Napi.afarGestureSetViewport?.(widthPt, heightPt); } catch (_err) {}
  }

  feedGestureTouch(
    pointerId: number,
    phase: number,
    nx: number,
    ny: number,
    xPt: number,
    yPt: number,
    nowMs: number,
  ): boolean {
    if (!this.active || this.inputMode === 'view_only') return false;
    try {
      let ok = false;
      if (phase === 0) ok = Boolean(h264Napi.afarGesturePointerDown?.(pointerId, xPt, yPt, nx, ny, nowMs));
      else if (phase === 1) ok = Boolean(h264Napi.afarGesturePointerMove?.(pointerId, xPt, yPt, nx, ny, nowMs));
      else if (phase === 2) ok = Boolean(h264Napi.afarGesturePointerUp?.(pointerId, xPt, yPt, nx, ny, nowMs));
      else ok = Boolean(h264Napi.afarGesturePointerCancel?.(pointerId, nowMs));
      this.ensureGestureTick();
      return ok;
    } catch (_err) {
      return false;
    }
  }

  cancelAllGestures(): void {
    this.stopGestureTick();
    if (!this.active) return;
    try { h264Napi.afarGestureCancelAll?.(Date.now()); } catch (_err) {}
  }

  setClipboardPolicy(clipboardSync: boolean, skipClipboardSync: boolean): OhosRemoteOpResult {
    this.clipboardSync = clipboardSync && !skipClipboardSync;
    return { ok: true };
  }

  async setInputMode(mode: string): Promise<OhosRemoteOpResult> {
    const trimmed = mode.trim();
    if (!VALID_INPUT_MODES.includes(trimmed)) return { ok: false, error: `Invalid input mode: ${trimmed}` };
    this.inputMode = trimmed;
    if (this.active) {
      try { h264Napi.afarSetInputMode(mapInputModeToNative(trimmed)); } catch (_err) {}
    }
    return { ok: true };
  }

  async setAudio(audioDown: boolean, audioUp: boolean): Promise<OhosRemoteOpResult> {
    this.audioDown = audioDown;
    this.audioUp = audioUp;
    if (this.active) {
      if (audioDown || audioUp) await this.audioArbitrator.acquireAfarAudio(audioDown, audioUp, this.stopMicFn);
      else this.audioArbitrator.release('afar_audio');
      try { h264Napi.afarSetAudio(audioDown, audioUp); } catch (_err) {}
    }
    return { ok: true };
  }

  pushShortcutChord(keys: string): boolean {
    if (!this.active || this.inputMode === 'view_only') return false;
    const raw = keys.trim();
    if (raw.length === 0) return false;
    if (raw.toLowerCase() === 'release_all') {
      try { return Boolean(h264Napi.afarReleaseAll()); } catch (_err) { return false; }
    }
    const parts = raw.split('+');
    const hids: Array<number> = [];
    for (let i = 0; i < parts.length; i += 1) {
      const hid = mapKeyTokenToHid(parts[i]);
      if (hid > 0) hids.push(hid);
    }
    if (hids.length === 0) return false;
    for (let i = 0; i < hids.length; i += 1) this.pushKey(hids[i], true);
    for (let i = hids.length - 1; i >= 0; i -= 1) this.pushKey(hids[i], false);
    return true;
  }

  handleInputMethod(method: string, params: Record<string, Object>): boolean | null {
    switch (method) {
      case 'remote_desk.push_touch':
        return this.pushTouch(Number(params['contactId'] ?? 0), Number(params['phase'] ?? 0), Number(params['nx'] ?? 0), Number(params['ny'] ?? 0));
      case 'remote_desk.push_mouse_abs':
        return this.pushMouseAbs(Number(params['nx'] ?? 0), Number(params['ny'] ?? 0));
      case 'remote_desk.push_mouse_btn':
        return this.pushMouseBtn(Number(params['btn'] ?? 0), Boolean(params['down']), Number(params['nx'] ?? 0), Number(params['ny'] ?? 0));
      case 'remote_desk.push_mouse_wheel':
        return this.pushMouseRelWheel(Number(params['dx'] ?? 0), Number(params['dy'] ?? 0), Number(params['wx'] ?? 0), Number(params['wy'] ?? 0));
      case 'remote_desk.push_key': {
        const keyStr = String(params['keys'] ?? '').trim();
        if (keyStr.length > 0) return this.pushShortcutChord(keyStr);
        return this.pushKey(Number(params['hidUsage'] ?? 0), Boolean(params['down']));
      }
      case 'remote_desk.push_text':
        return this.pushText(String(params['text'] ?? ''));
      case 'remote_desk.push_clipboard':
        return this.pushClipboard(String(params['text'] ?? ''));
      case 'remote_desk.req_idr':
        return this.reqIdr();
      case 'remote_desk.feed_relay': {
        const ch = Number(params['ch'] ?? 0);
        const b64Str = String(params['datagramB64'] ?? params['datagram'] ?? '').trim();
        if (b64Str.length === 0) return false;
        try {
          const b64 = new util.Base64Helper();
          return this.feedRelay(ch, b64.decodeSync(b64Str));
        } catch (_err) { return false; }
      }
      default:
        return null;
    }
  }

  suspend(): boolean {
    if (!this.active) return false;
    this.cancelAllGestures();
    this.suspended = true;
    try { return Boolean(h264Napi.afarSuspend()); } catch (_err) { return false; }
  }

  resume(): boolean {
    if (!this.active) return false;
    this.suspended = false;
    try { return Boolean(h264Napi.afarResume()); } catch (_err) { return false; }
  }

  pushTouch(contactId: number, phase: number, nx: number, ny: number): boolean {
    if (!this.active || this.inputMode === 'view_only') return false;
    const cid = Math.max(0, Math.min(9, Math.floor(contactId)));
    const ph = Math.max(0, Math.min(3, Math.floor(phase)));
    try { return Boolean(h264Napi.afarPushTouch(cid, ph, Math.max(0, Math.min(1, nx)), Math.max(0, Math.min(1, ny)))); } catch (_err) { return false; }
  }

  pushMouseAbs(nx: number, ny: number): boolean {
    if (!this.active || this.inputMode === 'view_only') return false;
    try { return Boolean(h264Napi.afarPushMouseAbs(Math.max(0, Math.min(1, nx)), Math.max(0, Math.min(1, ny)))); } catch (_err) { return false; }
  }

  pushMouseBtn(btn: number, down: boolean, nx: number, ny: number): boolean {
    if (!this.active || this.inputMode === 'view_only' || !Number.isFinite(btn) || btn < 0 || btn > 255) return false;
    try {
      return Boolean(h264Napi.afarPushMouseBtn(Math.floor(btn), down, Math.max(0, Math.min(1, nx)), Math.max(0, Math.min(1, ny))));
    } catch (_err) { return false; }
  }

  pushMouseRelWheel(dx: number, dy: number, wx: number, wy: number): boolean {
    if (!this.active || this.inputMode === 'view_only') return false;
    try { return Boolean(h264Napi.afarPushMouseRelWheel(Math.round(dx), Math.round(dy), Math.round(wx), Math.round(wy))); } catch (_err) { return false; }
  }

  pushKey(hidUsage: number, down: boolean): boolean {
    if (!this.active || this.inputMode === 'view_only' || !Number.isFinite(hidUsage) || hidUsage <= 0 || hidUsage > 65535) return false;
    try { return Boolean(h264Napi.afarPushKey(Math.floor(hidUsage), down)); } catch (_err) { return false; }
  }

  pushText(text: string): boolean {
    if (!this.active || this.inputMode === 'view_only' || text.length === 0) return false;
    try { return Boolean(h264Napi.afarPushText(text)); } catch (_err) { return false; }
  }

  pushClipboard(text: string): boolean {
    if (!this.active || !this.clipboardSync || text.length > 65536) return false;
    try { return Boolean(h264Napi.afarPushClipboard(text)); } catch (_err) { return false; }
  }

  async sendClipboardText(text: string): Promise<OhosRemoteOpResult> {
    if (!this.active) return { ok: false, error: 'AF_MOB_ERR_STATE: no active session' };
    if (!this.clipboardSync) return { ok: false, error: 'CLIPBOARD_SYNC_DISABLED' };
    if (text.length > 65536) return { ok: false, error: 'CLIPBOARD_TOO_LARGE' };
    return this.pushClipboard(text) ? { ok: true } : { ok: false, error: 'afarPushClipboard failed' };
  }

  reqIdr(): boolean {
    if (!this.active) return false;
    try { return Boolean(h264Napi.afarReqIdr()); } catch (_err) { return false; }
  }

  feedRelay(ch: number, datagram: Uint8Array): boolean {
    if (!this.active || datagram.byteLength === 0 || !Number.isFinite(ch) || ch < 1 || ch > 3) return false;
    try { return Boolean(h264Napi.afarFeedRelay(Math.floor(ch), datagram)); } catch (_err) { return false; }
  }

  async sendReleaseAll(): Promise<OhosRemoteOpResult> {
    if (!this.active) return { ok: false, error: 'AF_MOB_ERR_STATE: no active session' };
    try {
      const ok = Boolean(h264Napi.afarReleaseAll());
      return ok ? { ok: true } : { ok: false, error: 'afarReleaseAll failed' };
    } catch (_err) {
      return { ok: false, error: 'afarReleaseAll threw' };
    }
  }

  async closeSession(reason: string): Promise<boolean> {
    const wasActive = this.active;
    this.localClosing = true;
    this.sessionGen += 1;
    this.active = false;
    this.suspended = false;
    this.handshakeCompleted = false;
    this.streamingNotified = false;
    this.handshakeDeadlineMs = 0;
    this.clearWatchdog();
    this.stopGestureTick();
    this.onMetricsCb = null;
    this.onFatalCb = null;
    try { h264Napi.afarClose(reason.length > 0 ? reason : 'user_close'); } catch (_err) {}
    this.audioArbitrator.release('afar_audio');
    // BF-1141: Preserve XComponent surface & miniRect across openSession('superseded') so first IDR is never dropped.
    if (reason !== 'superseded') {
      this.stage?.deactivate('afar');
    }
    this.sessionId = '';
    this.connectedAddr = '';
    this.presentationMode = 'mini_centered';
    this.displays = [];
    this.localClosing = false;
    return wasActive;
  }
}

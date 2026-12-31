import {
  clampVoicePauseMs,
  VOICE_ERR_EMPTY,
  VOICE_ERR_MIC_BUSY,
  VOICE_ERR_MIC_PERM,
  VOICE_PAUSE_LONG_MS,
  VOICE_PAUSE_SHORT_MS,
  type VoiceDeviceItem,
  type VoiceDevicesListResp,
} from '@botflow/core/state/voice';
import { t } from '../lib/i18n/index.svelte';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';

export type VoiceProxyPolicy = 'auto_failover' | 'pinned';

export interface VoiceProxyCandidate {
  device_id: string;
  name: string;
  online: boolean;
  is_primary: boolean;
  is_local: boolean;
  has_api_key: boolean;
  local_asr_ready: boolean;
}

export interface VoiceAsrConfigSnapshot {
  loaded: boolean;
  enabled: boolean;
  language: string;
  formatBullets: boolean;
  preferredMic: string;
  pauseShortMs: number;
  pauseLongMs: number;
  proxyDeviceId: string;
  proxyPolicy: VoiceProxyPolicy;
  fallbackDeviceIds: string[];
  activeProxyDeviceId: string;
  proxyCandidates: VoiceProxyCandidate[];
  devices: VoiceDeviceItem[];
  lastError: string | null;
}

export interface RawVoiceAsrConfigResponse {
  enabled?: boolean;
  mode?: string;
  endpoint_url?: string;
  model?: string;
  language?: string;
  format_bullets?: boolean;
  preferred_mic?: string;
  pause_short_ms?: number;
  pause_long_ms?: number;
  has_api_key?: boolean;
  proxy_device_id?: string;
  proxy_policy?: string;
  fallback_device_ids?: unknown[];
  active_proxy_device_id?: string;
  proxy_candidates?: unknown[];
}

export function normalizeVoiceProxyPolicy(raw: unknown): VoiceProxyPolicy {
  return raw === 'pinned' ? 'pinned' : 'auto_failover';
}

export function normalizeVoiceProxyCandidates(raw: unknown): VoiceProxyCandidate[] {
  if (!Array.isArray(raw)) return [];
  const out: VoiceProxyCandidate[] = [];
  for (const item of raw) {
    if (!item || typeof item !== 'object') continue;
    const r = item as Record<string, unknown>;
    const deviceId = typeof r.device_id === 'string' ? r.device_id.trim() : '';
    if (!deviceId) continue;
    out.push({
      device_id: deviceId,
      name: typeof r.name === 'string' && r.name.trim() ? r.name.trim() : deviceId,
      online: r.online === true,
      is_primary: r.is_primary === true,
      is_local: r.is_local === true,
      has_api_key: r.has_api_key === true,
      local_asr_ready: r.local_asr_ready === true,
    });
  }
  return out;
}

export function normalizeFallbackDeviceIds(raw: unknown): string[] {
  if (!Array.isArray(raw)) return [];
  return raw
    .map((v) => (typeof v === 'string' ? v.trim() : ''))
    .filter((v, idx, arr) => Boolean(v) && arr.indexOf(v) === idx);
}

function normalizeVoiceDevices(raw: unknown): VoiceDeviceItem[] {
  if (!Array.isArray(raw)) return [];
  const out: VoiceDeviceItem[] = [];
  for (const item of raw) {
    if (!item || typeof item !== 'object') continue;
    const r = item as Record<string, unknown>;
    const name = typeof r.name === 'string' ? r.name.trim() : '';
    if (name) out.push({ name, is_default: r.is_default === true });
  }
  return out;
}

class VoiceAsrConfigStore {
  loaded = $state(false);
  enabled = $state(false);
  language = $state('auto');
  formatBullets = $state(true);
  preferredMic = $state('');
  pauseShortMs = $state<number>(VOICE_PAUSE_SHORT_MS);
  pauseLongMs = $state<number>(VOICE_PAUSE_LONG_MS);
  proxyDeviceId = $state('');
  proxyPolicy = $state<VoiceProxyPolicy>('auto_failover');
  fallbackDeviceIds = $state<string[]>([]);
  activeProxyDeviceId = $state('');
  proxyCandidates = $state<VoiceProxyCandidate[]>([]);
  devices = $state<VoiceDeviceItem[]>([]);
  lastError = $state<string | null>(null);

  private inflight: Promise<VoiceAsrConfigSnapshot> | null = null;
  private unsubToolState: (() => void) | null = null;

  init(): void {
    if (this.unsubToolState) return;
    this.unsubToolState = pushRouter.onTopic(TOPICS.TOPIC_TOOL_STATE, (payload) => {
      const ev = String(payload.event ?? payload.kind ?? payload.action ?? '');
      if (ev === 'voice.asr.config_updated') void this.preheat(true);
    });
  }

  snapshot(): VoiceAsrConfigSnapshot {
    return {
      loaded: this.loaded, enabled: this.enabled, language: this.language,
      formatBullets: this.formatBullets, preferredMic: this.preferredMic,
      pauseShortMs: this.pauseShortMs, pauseLongMs: this.pauseLongMs,
      proxyDeviceId: this.proxyDeviceId, proxyPolicy: this.proxyPolicy,
      fallbackDeviceIds: [...this.fallbackDeviceIds], activeProxyDeviceId: this.activeProxyDeviceId,
      proxyCandidates: [...this.proxyCandidates], devices: [...this.devices], lastError: this.lastError,
    };
  }

  update(partial: Partial<Omit<VoiceAsrConfigSnapshot, 'loaded'>> & { loaded?: boolean }): void {
    if (typeof partial.enabled === 'boolean') this.enabled = partial.enabled;
    if (typeof partial.language === 'string' && partial.language.trim()) this.language = partial.language.trim();
    if (typeof partial.formatBullets === 'boolean') this.formatBullets = partial.formatBullets;
    if (typeof partial.preferredMic === 'string') this.preferredMic = partial.preferredMic.trim();
    if (partial.pauseShortMs !== undefined) this.pauseShortMs = clampVoicePauseMs(partial.pauseShortMs, VOICE_PAUSE_SHORT_MS);
    if (partial.pauseLongMs !== undefined) this.pauseLongMs = clampVoicePauseMs(partial.pauseLongMs, VOICE_PAUSE_LONG_MS);
    if (typeof partial.proxyDeviceId === 'string') this.proxyDeviceId = partial.proxyDeviceId.trim();
    if (partial.proxyPolicy === 'auto_failover' || partial.proxyPolicy === 'pinned') this.proxyPolicy = partial.proxyPolicy;
    if (Array.isArray(partial.fallbackDeviceIds)) this.fallbackDeviceIds = [...partial.fallbackDeviceIds];
    if (typeof partial.activeProxyDeviceId === 'string') this.activeProxyDeviceId = partial.activeProxyDeviceId.trim();
    if (Array.isArray(partial.proxyCandidates)) this.proxyCandidates = [...partial.proxyCandidates];
    if (Array.isArray(partial.devices)) this.devices = [...partial.devices];
    if (partial.lastError !== undefined) this.lastError = partial.lastError;
    this.loaded = partial.loaded ?? true;
  }

  applyRpcResponse(cfg: RawVoiceAsrConfigResponse): void {
    this.enabled = cfg.enabled === true;
    this.language = typeof cfg.language === 'string' && cfg.language.trim() ? cfg.language.trim() : 'auto';
    this.formatBullets = cfg.format_bullets !== false;
    this.preferredMic = typeof cfg.preferred_mic === 'string' ? cfg.preferred_mic.trim() : '';
    this.pauseShortMs = clampVoicePauseMs(cfg.pause_short_ms, VOICE_PAUSE_SHORT_MS);
    this.pauseLongMs = clampVoicePauseMs(cfg.pause_long_ms, VOICE_PAUSE_LONG_MS);
    this.proxyDeviceId = typeof cfg.proxy_device_id === 'string' ? cfg.proxy_device_id.trim() : '';
    this.proxyPolicy = normalizeVoiceProxyPolicy(cfg.proxy_policy);
    this.fallbackDeviceIds = normalizeFallbackDeviceIds(cfg.fallback_device_ids);
    this.activeProxyDeviceId = typeof cfg.active_proxy_device_id === 'string' ? cfg.active_proxy_device_id.trim() : '';
    this.proxyCandidates = normalizeVoiceProxyCandidates(cfg.proxy_candidates);
    this.lastError = null;
    this.loaded = true;
  }

  async refreshDevices(): Promise<VoiceDevicesListResp> {
    const res = await rpcClient.call<Record<string, unknown>>('voice.devices.list', {});
    const devices = normalizeVoiceDevices(res?.devices);
    const preferredMic = typeof res?.preferred_mic === 'string' ? res.preferred_mic.trim() : this.preferredMic;
    this.devices = devices;
    this.preferredMic = preferredMic;
    return { devices, preferred_mic: preferredMic };
  }

  async setPreferredMic(deviceName: string): Promise<void> {
    const clean = deviceName.trim();
    await rpcClient.callSensitive('voice.asr.config.set', { preferred_mic: clean });
    this.preferredMic = clean;
  }

  async preheat(force = false): Promise<VoiceAsrConfigSnapshot> {
    this.init();
    if (this.loaded && !force) return this.snapshot();
    if (this.inflight) return this.inflight;
    this.inflight = (async () => {
      try {
        const cfg = await rpcClient.call<RawVoiceAsrConfigResponse>('voice.asr.config.get', {});
        this.applyRpcResponse(cfg);
      } catch (err) {
        this.lastError = err instanceof Error && err.message.trim() ? err.message.trim() : 'voice.asr.config.get failed';
      } finally {
        this.inflight = null;
      }
      return this.snapshot();
    })();
    return this.inflight;
  }

  async ensureLoaded(): Promise<VoiceAsrConfigSnapshot> {
    return this.loaded ? this.snapshot() : this.preheat(false);
  }

  reset(): void {
    this.loaded = false;
    this.enabled = false;
    this.language = 'auto';
    this.formatBullets = true;
    this.preferredMic = '';
    this.pauseShortMs = VOICE_PAUSE_SHORT_MS;
    this.pauseLongMs = VOICE_PAUSE_LONG_MS;
    this.proxyDeviceId = '';
    this.proxyPolicy = 'auto_failover';
    this.fallbackDeviceIds = [];
    this.activeProxyDeviceId = '';
    this.proxyCandidates = [];
    this.devices = [];
    this.lastError = null;
    this.inflight = null;
  }
}

export const voiceAsrConfigStore = new VoiceAsrConfigStore();

export interface TransientHintTimer {
  schedule(onExpire: () => void, ms?: number): void;
  clear(): void;
}

export function createTransientVoiceHintTimer(defaultMs = 3500): TransientHintTimer {
  let timerId: ReturnType<typeof setTimeout> | null = null;
  return {
    schedule(onExpire: () => void, ms = defaultMs): void {
      if (timerId !== null) clearTimeout(timerId);
      timerId = setTimeout(() => {
        timerId = null;
        onExpire();
      }, ms);
    },
    clear(): void {
      if (timerId !== null) {
        clearTimeout(timerId);
        timerId = null;
      }
    },
  };
}

export function formatVoiceEmptyAudioHint(reason: 'too_short' | 'silent' | string): string {
  return reason === 'too_short' || reason.toUpperCase() === 'EMPTY_TOO_SHORT'
    ? t('说话时间太短，请再试一次')
    : t('未检测到清晰人声，请靠近麦克风重试');
}

export function formatDeviceFallbackMessage(deviceLabel?: string): string {
  const clean = (deviceLabel ?? '').trim();
  return clean
    ? t('所选麦克风“{name}”当前不可用，已自动回退到系统默认设备', { name: clean })
    : t('所选麦克风当前不可用，已自动回退到系统默认设备');
}

export function mapVoiceError(err: unknown, fallbackHint?: string): string {
  const rec = err && typeof err === 'object' ? (err as Record<string, unknown>) : null;
  const code = typeof err === 'number' ? err : Number(rec?.code ?? rec?.err_code ?? 0);
  if (code === VOICE_ERR_MIC_PERM) return t('未授予麦克风权限，请在系统隐私设置中允许访问麦克风');
  if (code === VOICE_ERR_MIC_BUSY) return t('麦克风正被其他应用占用，无法启动录音');
  if (code === VOICE_ERR_EMPTY) return t('未检测到清晰人声，请靠近麦克风重试');
  const name = typeof rec?.name === 'string' ? rec.name : '';
  const msg =
    typeof err === 'string'
      ? err.trim()
      : typeof rec?.err_msg === 'string' && rec.err_msg.trim()
        ? rec.err_msg.trim()
        : typeof rec?.message === 'string' && rec.message.trim()
          ? rec.message.trim()
          : typeof rec?.error === 'string' && rec.error.trim()
            ? rec.error.trim()
            : err instanceof Error
              ? err.message.trim()
              : (fallbackHint ?? '').trim();
  const token = `${name} ${msg}`;
  if (/NotAllowedError|PermissionDeniedError|permission[\s_-]*denied|BF_VOICE_E_MIC_PERM|-206006/i.test(token)) {
    return t('未授予麦克风权限，请在系统隐私设置中允许访问麦克风');
  }
  if (/NotReadableError|AbortError|BF_VOICE_E_MIC_BUSY|-206007/i.test(token)) {
    return t('麦克风正被其他应用占用，无法启动录音');
  }
  if (/BF_VOICE_E_EMPTY|-206008/i.test(token)) return t('未检测到清晰人声，请靠近麦克风重试');
  if (/OverconstrainedError|ConstraintNotSatisfiedError/i.test(token)) {
    return t('当前麦克风不支持请求的音频采集参数，请更换默认输入设备后重试');
  }
  if (/NotFoundError|DevicesNotFoundError|device not found/i.test(token)) return t('未检测到可用的麦克风设备');
  return msg || t('无法启动麦克风录音');
}

export function mapVoiceWarnCode(warnCode: number | string | undefined): string {
  if (!warnCode) return '';
  const key = typeof warnCode === 'string' ? warnCode.trim().toUpperCase() : String(warnCode);
  if (key === 'SILENCE_TIMEOUT' || key === '1') return t('长时间未检测到人声，已自动停止录音');
  if (key === 'EMPTY_TOO_SHORT' || key === '2') return t('说话时间太短，请再试一次');
  if (key === 'EMPTY_SILENT' || key === '3') return t('未检测到清晰人声，请靠近麦克风重试');
  if (key === 'MIC_FALLBACK' || key === '4') return t('所选麦克风当前不可用，已自动回退到系统默认设备');
  return '';
}

export function attachVoiceBackgroundStop(onStop: () => void): () => void {
  const onVis = (): void => {
    if (typeof document !== 'undefined' && document.hidden) onStop();
  };
  if (typeof document !== 'undefined' && typeof document.addEventListener === 'function') {
    document.addEventListener('visibilitychange', onVis);
  }
  if (typeof window !== 'undefined' && typeof window.addEventListener === 'function') {
    window.addEventListener('pagehide', onStop);
    window.addEventListener('bf-tablet-background', onStop);
  }
  return () => {
    if (typeof document !== 'undefined' && typeof document.removeEventListener === 'function') {
      document.removeEventListener('visibilitychange', onVis);
    }
    if (typeof window !== 'undefined' && typeof window.removeEventListener === 'function') {
      window.removeEventListener('pagehide', onStop);
      window.removeEventListener('bf-tablet-background', onStop);
    }
  };
}

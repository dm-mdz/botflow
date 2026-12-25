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
  proxyDeviceId: string;
  proxyPolicy: VoiceProxyPolicy;
  fallbackDeviceIds: string[];
  activeProxyDeviceId: string;
  proxyCandidates: VoiceProxyCandidate[];
  lastError: string | null;
}

export interface RawVoiceAsrConfigResponse {
  enabled?: boolean;
  mode?: string;
  endpoint_url?: string;
  model?: string;
  language?: string;
  format_bullets?: boolean;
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
    const name = typeof r.name === 'string' && r.name.trim() ? r.name.trim() : deviceId;
    out.push({
      device_id: deviceId,
      name,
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

class VoiceAsrConfigStore {
  loaded = $state(false);
  enabled = $state(false);
  language = $state('auto');
  formatBullets = $state(true);
  proxyDeviceId = $state('');
  proxyPolicy = $state<VoiceProxyPolicy>('auto_failover');
  fallbackDeviceIds = $state<string[]>([]);
  activeProxyDeviceId = $state('');
  proxyCandidates = $state<VoiceProxyCandidate[]>([]);
  lastError = $state<string | null>(null);

  private inflight: Promise<VoiceAsrConfigSnapshot> | null = null;
  private unsubToolState: (() => void) | null = null;

  init(): void {
    if (this.unsubToolState) return;
    this.unsubToolState = pushRouter.onTopic(TOPICS.TOPIC_TOOL_STATE, (payload) => {
      const ev = String(payload.event ?? payload.kind ?? payload.action ?? '');
      if (ev === 'voice.asr.config_updated') {
        void this.preheat(true);
      }
    });
  }

  snapshot(): VoiceAsrConfigSnapshot {
    return {
      loaded: this.loaded,
      enabled: this.enabled,
      language: this.language,
      formatBullets: this.formatBullets,
      proxyDeviceId: this.proxyDeviceId,
      proxyPolicy: this.proxyPolicy,
      fallbackDeviceIds: [...this.fallbackDeviceIds],
      activeProxyDeviceId: this.activeProxyDeviceId,
      proxyCandidates: [...this.proxyCandidates],
      lastError: this.lastError,
    };
  }

  update(partial: Partial<Omit<VoiceAsrConfigSnapshot, 'loaded'>> & { loaded?: boolean }): void {
    if (typeof partial.enabled === 'boolean') this.enabled = partial.enabled;
    if (typeof partial.language === 'string' && partial.language.trim()) {
      this.language = partial.language.trim();
    }
    if (typeof partial.formatBullets === 'boolean') {
      this.formatBullets = partial.formatBullets;
    }
    if (typeof partial.proxyDeviceId === 'string') {
      this.proxyDeviceId = partial.proxyDeviceId.trim();
    }
    if (partial.proxyPolicy === 'auto_failover' || partial.proxyPolicy === 'pinned') {
      this.proxyPolicy = partial.proxyPolicy;
    }
    if (Array.isArray(partial.fallbackDeviceIds)) {
      this.fallbackDeviceIds = [...partial.fallbackDeviceIds];
    }
    if (typeof partial.activeProxyDeviceId === 'string') {
      this.activeProxyDeviceId = partial.activeProxyDeviceId.trim();
    }
    if (Array.isArray(partial.proxyCandidates)) {
      this.proxyCandidates = [...partial.proxyCandidates];
    }
    if (partial.lastError !== undefined) {
      this.lastError = partial.lastError;
    }
    this.loaded = partial.loaded ?? true;
  }

  applyRpcResponse(cfg: RawVoiceAsrConfigResponse): void {
    this.enabled = cfg.enabled === true;
    this.language =
      typeof cfg.language === 'string' && cfg.language.trim() ? cfg.language.trim() : 'auto';
    this.formatBullets = cfg.format_bullets !== false;
    this.proxyDeviceId = typeof cfg.proxy_device_id === 'string' ? cfg.proxy_device_id.trim() : '';
    this.proxyPolicy = normalizeVoiceProxyPolicy(cfg.proxy_policy);
    this.fallbackDeviceIds = normalizeFallbackDeviceIds(cfg.fallback_device_ids);
    this.activeProxyDeviceId =
      typeof cfg.active_proxy_device_id === 'string' ? cfg.active_proxy_device_id.trim() : '';
    this.proxyCandidates = normalizeVoiceProxyCandidates(cfg.proxy_candidates);
    this.lastError = null;
    this.loaded = true;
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
        const msg = err instanceof Error && err.message.trim() ? err.message.trim() : '';
        this.lastError = msg || 'voice.asr.config.get failed';
      } finally {
        this.inflight = null;
      }
      return this.snapshot();
    })();
    return this.inflight;
  }

  async ensureLoaded(): Promise<VoiceAsrConfigSnapshot> {
    if (this.loaded) return this.snapshot();
    return this.preheat(false);
  }

  reset(): void {
    this.loaded = false;
    this.enabled = false;
    this.language = 'auto';
    this.formatBullets = true;
    this.proxyDeviceId = '';
    this.proxyPolicy = 'auto_failover';
    this.fallbackDeviceIds = [];
    this.activeProxyDeviceId = '';
    this.proxyCandidates = [];
    this.lastError = null;
    this.inflight = null;
  }
}

export const voiceAsrConfigStore = new VoiceAsrConfigStore();

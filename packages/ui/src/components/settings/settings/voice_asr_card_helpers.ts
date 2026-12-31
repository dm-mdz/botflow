/**
 * Config normalization & connection-test formatting for VoiceAsrSettingsCard.svelte.
 */
import { t } from '../../../lib/i18n/index.svelte';
import {
  normalizeFallbackDeviceIds,
  normalizeVoiceProxyCandidates,
  normalizeVoiceProxyPolicy,
  type RawVoiceAsrConfigResponse,
  type VoiceProxyCandidate,
  type VoiceProxyPolicy,
} from '../../../bindings/voice_asr_config.svelte';

export type AsrMode = 'local' | 'cloud';
export const DEFAULT_LOCAL_ENDPOINT = 'http://127.0.0.1:8765/v1/audio/transcriptions';
export const DEFAULT_CLOUD_ENDPOINT = 'https://api.openai.com/v1/audio/transcriptions';

export interface ParsedVoiceAsrConfig {
  enabled: boolean;
  mode: AsrMode;
  endpointUrl: string;
  model: string;
  language: string;
  formatBullets: boolean;
  preferredMic: string;
  hasApiKey: boolean;
  proxyDeviceId: string;
  proxyPolicy: VoiceProxyPolicy;
  fallbackDeviceIds: string[];
  activeProxyDeviceId: string;
  proxyCandidates: VoiceProxyCandidate[];
  advOpen: boolean;
}

export function inferAsrModeFromUrl(url: string): AsrMode {
  const low = url.trim().toLowerCase();
  if (!low) return 'local';
  return /^https?:\/\/(127\.0\.0\.1|localhost|0\.0\.0\.0|\[::1\]|10\.\d+\.\d+\.\d+|192\.168\.\d+\.\d+|172\.(1[6-9]|2\d|3[01])\.\d+\.\d+|[^/]+\.local)([:/]|$)/i.test(low)
    ? 'local'
    : 'cloud';
}

export function parseLoadedVoiceAsrConfig(res: RawVoiceAsrConfigResponse): ParsedVoiceAsrConfig {
  const endpointUrl =
    typeof res.endpoint_url === 'string' && res.endpoint_url.trim()
      ? res.endpoint_url.trim()
      : DEFAULT_LOCAL_ENDPOINT;
  const mode: AsrMode =
    res.mode === 'cloud' || res.mode === 'local' ? res.mode : inferAsrModeFromUrl(endpointUrl);
  const hasApiKey = res.has_api_key === true;
  return {
    enabled: res.enabled === true,
    mode,
    endpointUrl,
    model: typeof res.model === 'string' && res.model.trim() ? res.model.trim() : mode === 'cloud' ? 'whisper-1' : '',
    language: typeof res.language === 'string' && res.language.trim() ? res.language.trim() : 'auto',
    formatBullets: res.format_bullets !== false,
    preferredMic: typeof res.preferred_mic === 'string' ? res.preferred_mic.trim() : '',
    hasApiKey,
    proxyDeviceId: typeof res.proxy_device_id === 'string' ? res.proxy_device_id.trim() : '',
    proxyPolicy: normalizeVoiceProxyPolicy(res.proxy_policy),
    fallbackDeviceIds: normalizeFallbackDeviceIds(res.fallback_device_ids),
    activeProxyDeviceId: typeof res.active_proxy_device_id === 'string' ? res.active_proxy_device_id.trim() : '',
    proxyCandidates: normalizeVoiceProxyCandidates(res.proxy_candidates),
    advOpen: mode === 'cloud' && !hasApiKey,
  };
}

export function formatVoiceAsrTestFeedback(
  res: { ok?: boolean; latency_ms?: number; message?: string; executed_on_device_id?: string; failover_used?: boolean },
  proxyCandidates: readonly VoiceProxyCandidate[],
): { ok: boolean; text: string; activeProxyId: string } {
  if (!res.ok) return { ok: false, text: res.message || t('连接失败，请检查服务地址'), activeProxyId: '' };
  const ms = Math.max(0, Math.round(Number(res.latency_ms ?? 0)));
  const execId = typeof res.executed_on_device_id === 'string' ? res.executed_on_device_id.trim() : '';
  const execHost = execId ? (proxyCandidates.find((c) => c.device_id === execId)?.name ?? execId) : '';
  const text =
    res.failover_used && execHost
      ? t('连通 · {ms}ms（已自动切换至 {host}）', { ms, host: execHost })
      : execHost
        ? t('连通 · {ms}ms · {host}', { ms, host: execHost })
        : t('连通 · {ms}ms', { ms });
  return { ok: true, text, activeProxyId: execId };
}

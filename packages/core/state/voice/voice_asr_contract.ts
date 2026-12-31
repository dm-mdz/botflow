/**
 * BF-867 / ACT-21 pure core voice contract: RPC 5720..5728 + TOPIC_VOICE(15) types,
 * pause defaults (1400/1200ms), 1 MiB PEER payload guard, and cursor-preserving draft merge.
 */
export const VOICE_ASR_CONFIG_GET_LINK_ID = 5720 as const;
export const VOICE_ASR_CONFIG_SET_LINK_ID = 5721 as const;
export const VOICE_ASR_TEST_LINK_ID = 5722 as const;
export const VOICE_ASR_TRANSCRIBE_LINK_ID = 5723 as const;
export const VOICE_SESSION_START_LINK_ID = 5724 as const;
export const VOICE_SESSION_STOP_LINK_ID = 5725 as const;
export const VOICE_SESSION_CANCEL_LINK_ID = 5726 as const;
export const VOICE_DEVICES_LIST_LINK_ID = 5727 as const;
export const VOICE_SESSION_PCM_LINK_ID = 5728 as const;
export const VOICE_TOPIC_ID = 15 as const;

export const VOICE_ERR_MIC_PERM = -206006 as const;
export const VOICE_ERR_MIC_BUSY = -206007 as const;
export const VOICE_ERR_EMPTY = -206008 as const;

export const VOICE_ASR_SENSITIVE_FLAG = 0x04 as const;
export const VOICE_ASR_PEER_MAX_BYTES = 1_048_576 as const;
export const VOICE_ASR_LOCAL_MAX_BYTES = 8_388_608 as const;
export const VOICE_TARGET_SAMPLE_RATE = 16_000 as const;
export const VOICE_PAUSE_SHORT_MS = 1400 as const;
export const VOICE_PAUSE_LONG_MS = 1200 as const;
export const VOICE_PAUSE_MIN_MS = 300 as const;
export const VOICE_PAUSE_MAX_MS = 3000 as const;

export type VoiceAsrAudioFormat = 'pcm16le' | 'wav' | 'webm' | 'mp3';
export type VoiceSessionMode = 'desktop_mic' | 'remote_pcm';
export type VoiceSessionStateKind = 'idle' | 'rec' | 'asr' | 'error';

export interface VoiceDeviceItem {
  readonly name: string;
  readonly is_default: boolean;
}
export interface VoiceDevicesListResp {
  readonly devices: readonly VoiceDeviceItem[];
  readonly preferred_mic: string;
}
export interface VoiceSessionStartReq {
  readonly mode: VoiceSessionMode;
  readonly conv_id?: number;
  readonly device_name?: string;
  readonly sample_rate?: number;
  readonly language?: string;
  readonly prompt?: string;
  readonly format_bullets?: boolean;
}
export interface VoiceSessionStartResp {
  readonly ok: boolean;
  readonly session_id: number;
  readonly mode: VoiceSessionMode;
  readonly state: 'rec';
  readonly effective_device: string;
  readonly device_fallback_from?: string;
}
export interface VoiceSessionStopResp {
  readonly ok: boolean;
  readonly session_id: number;
  readonly state: 'asr' | 'idle';
}
export interface VoiceSessionCancelResp {
  readonly ok: boolean;
  readonly session_id: number;
  readonly state: 'idle';
}
export interface VoiceSessionPcmReq {
  readonly session_id: number;
  readonly seq: number;
  readonly pcm_b64: string;
}
export interface VoiceSessionPcmResp {
  readonly ok: boolean;
  readonly accepted_samples: number;
  readonly level: number;
  readonly speech_active: boolean;
}
export interface VoiceStatePushPayload {
  readonly session_id: number;
  readonly conv_id: number;
  readonly state: VoiceSessionStateKind;
  readonly level: number;
  readonly speech_active: boolean;
  readonly elapsed_ms?: number;
  readonly seg_seq: number;
  readonly preview_text: string;
  readonly final_text: string;
  readonly warn_code: number | string;
  readonly err_code: number;
  readonly err_msg: string;
  readonly effective_device?: string;
  readonly device_fallback_from?: string;
  readonly failover_used?: boolean;
  readonly executed_on_device_id?: string;
  readonly failover_from_device_id?: string;
}
export interface VoiceDraftInsertResult {
  readonly text: string;
  readonly caretPos: number;
}
export interface VoiceTranscribePayloadInput {
  readonly audioB64: string;
  readonly format?: VoiceAsrAudioFormat;
  readonly sampleRate?: number;
  readonly language?: string;
  readonly formatBullets?: boolean;
  readonly proxyDeviceId?: string;
}
export interface VoicePayloadValidationResult {
  readonly ok: boolean;
  readonly estimatedBytes: number;
  readonly maxBytes: number;
  readonly errorCode?: 'EMPTY_AUDIO' | 'PAYLOAD_EXCEEDS_PEER_1MIB' | 'PAYLOAD_EXCEEDS_LOCAL_8MIB';
}
export interface VoiceAsrConfigSetDescriptor {
  readonly method: 'voice.asr.config.set';
  readonly linkId: typeof VOICE_ASR_CONFIG_SET_LINK_ID;
  readonly sensitive: true;
  readonly frameFlags: typeof VOICE_ASR_SENSITIVE_FLAG;
  readonly params: Record<string, unknown>;
}

export function clampVoicePauseMs(raw: unknown, fallback: number): number {
  const n = Number(raw);
  if (!Number.isFinite(n)) return fallback;
  return Math.max(VOICE_PAUSE_MIN_MS, Math.min(VOICE_PAUSE_MAX_MS, Math.round(n)));
}

export function estimateBase64DecodedBytes(b64: string): number {
  const clean = b64.trim().replace(/\s+/g, '');
  if (!clean) return 0;
  const padding = clean.endsWith('==') ? 2 : clean.endsWith('=') ? 1 : 0;
  return Math.max(0, Math.floor((clean.length * 3) / 4) - padding);
}

export function validateVoiceTranscribePayload(
  audioB64: string,
  isPeerRoute: boolean,
): VoicePayloadValidationResult {
  const maxBytes = isPeerRoute ? VOICE_ASR_PEER_MAX_BYTES : VOICE_ASR_LOCAL_MAX_BYTES;
  const estimatedBytes = estimateBase64DecodedBytes(audioB64);
  if (estimatedBytes <= 0) return { ok: false, estimatedBytes: 0, maxBytes, errorCode: 'EMPTY_AUDIO' };
  if (estimatedBytes > maxBytes) {
    return {
      ok: false,
      estimatedBytes,
      maxBytes,
      errorCode: isPeerRoute ? 'PAYLOAD_EXCEEDS_PEER_1MIB' : 'PAYLOAD_EXCEEDS_LOCAL_8MIB',
    };
  }
  return { ok: true, estimatedBytes, maxBytes };
}

export function buildVoiceTranscribeReq(
  input: VoiceTranscribePayloadInput,
  isPeerRoute: boolean,
): Record<string, unknown> {
  const check = validateVoiceTranscribePayload(input.audioB64, isPeerRoute);
  if (!check.ok) throw new Error(check.errorCode ?? 'INVALID_VOICE_PAYLOAD');
  const params: Record<string, unknown> = {
    audio_b64: input.audioB64.trim(),
    format: input.format ?? 'pcm16le',
    sample_rate: input.sampleRate ?? VOICE_TARGET_SAMPLE_RATE,
    format_bullets: input.formatBullets ?? true,
  };
  const lang = input.language?.trim();
  if (lang && lang !== 'auto') params.language = lang;
  const proxyDev = input.proxyDeviceId?.trim();
  if (proxyDev) params.proxy_device_id = proxyDev;
  return params;
}

export function buildVoiceAsrConfigSetDescriptor(
  params: Record<string, unknown>,
): VoiceAsrConfigSetDescriptor {
  return {
    method: 'voice.asr.config.set',
    linkId: VOICE_ASR_CONFIG_SET_LINK_ID,
    sensitive: true,
    frameFlags: VOICE_ASR_SENSITIVE_FLAG,
    params: { ...params },
  };
}

export function mergeVoiceTextAtCursor(
  existing: string,
  incoming: string,
  caretStart?: number | null,
  caretEnd?: number | null,
): VoiceDraftInsertResult {
  const clean = incoming.trim();
  if (!clean) {
    const pos = typeof caretEnd === 'number' ? caretEnd : existing.length;
    return { text: existing, caretPos: Math.max(0, Math.min(existing.length, pos)) };
  }
  const hasStart = typeof caretStart === 'number' && Number.isFinite(caretStart);
  const start = hasStart ? Math.max(0, Math.min(existing.length, Math.floor(caretStart))) : existing.length;
  const hasEnd = typeof caretEnd === 'number' && Number.isFinite(caretEnd);
  const end = hasEnd ? Math.max(start, Math.min(existing.length, Math.floor(caretEnd))) : start;
  const before = existing.slice(0, start);
  const after = existing.slice(end);
  const needsLeadingSpace =
    before.length > 0 && !/[\s\n]$/.test(before) && !/^[,.;:!?，。；：！？]/.test(clean);
  const prefix = needsLeadingSpace ? ' ' : '';
  return { text: `${before}${prefix}${clean}${after}`, caretPos: before.length + prefix.length + clean.length };
}

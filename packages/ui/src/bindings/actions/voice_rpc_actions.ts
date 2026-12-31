/**
 * BF-867 thin voice RPC facade (`5724..5728` + `TOPICS.TOPIC_VOICE(15)`) and shared
 * `VoiceSessionController` (layer `bindings`: allowed l0_transport + l1_state + lib).
 */
import {
  mergeVoiceTextAtCursor, VOICE_ERR_EMPTY, VOICE_TARGET_SAMPLE_RATE,
  type VoiceDraftInsertResult, type VoiceSessionCancelResp, type VoiceSessionMode, type VoiceSessionPcmReq,
  type VoiceSessionPcmResp, type VoiceSessionStartReq, type VoiceSessionStartResp, type VoiceSessionStateKind,
  type VoiceSessionStopResp, type VoiceStatePushPayload,
} from '@botflow/core/state/voice';
import { clientDiagRing } from '../../lib/client_diag_ring';
import { t } from '../../lib/i18n/index.svelte';
import { rpcClient } from '../../rpc/client';
import { hostBridge, type NativeMicChunkPayload } from '../../rpc/host_bridge';
import { pushRouter, TOPICS } from '../../rpc/push_router';
import { clusterStore, formatDeviceLabel } from '../cluster.svelte';
import { draftsStore } from '../drafts.svelte';
import {
  attachVoiceBackgroundStop, createTransientVoiceHintTimer, formatDeviceFallbackMessage,
  formatVoiceEmptyAudioHint, mapVoiceError, mapVoiceWarnCode, voiceAsrConfigStore, type TransientHintTimer,
} from '../voice_asr_config.svelte';

export * from '@botflow/core/state/voice';
export {
  attachVoiceBackgroundStop, createTransientVoiceHintTimer, formatDeviceFallbackMessage,
  formatVoiceEmptyAudioHint, mapVoiceError, mapVoiceWarnCode, type TransientHintTimer,
};

export function insertVoiceTranscriptIntoDraft(opts: {
  convId: number;
  text: string;
  caretStart?: number | null;
  caretEnd?: number | null;
}): VoiceDraftInsertResult {
  const prev = draftsStore.get(opts.convId).text;
  const merged = mergeVoiceTextAtCursor(prev, opts.text, opts.caretStart, opts.caretEnd);
  if (opts.convId > 0 && merged.text !== prev) draftsStore.setText(opts.convId, merged.text);
  return merged;
}

export function startVoiceSessionRpc(req: VoiceSessionStartReq): Promise<VoiceSessionStartResp> {
  return rpcClient.call<VoiceSessionStartResp>('voice.session.start', { ...req });
}
export function stopVoiceSessionRpc(sessionId: number): Promise<VoiceSessionStopResp> {
  return rpcClient.call<VoiceSessionStopResp>('voice.session.stop', { session_id: sessionId });
}
export function cancelVoiceSessionRpc(sessionId: number): Promise<VoiceSessionCancelResp> {
  return rpcClient.call<VoiceSessionCancelResp>('voice.session.cancel', { session_id: sessionId });
}
export function pushVoicePcmChunkRpc(req: VoiceSessionPcmReq): Promise<VoiceSessionPcmResp> {
  return rpcClient.call<VoiceSessionPcmResp>('voice.session.pcm', { ...req });
}

function normalizeVoiceStatePush(raw: Record<string, unknown>): VoiceStatePushPayload {
  const st = String(raw.state ?? 'idle');
  const state: VoiceSessionStateKind = st === 'rec' || st === 'asr' || st === 'error' ? st : 'idle';
  const warnRaw = raw.warn_code;
  const warn_code = typeof warnRaw === 'string' ? warnRaw : Number.isFinite(Number(warnRaw)) ? Number(warnRaw) : 0;
  return {
    session_id: Number(raw.session_id ?? 0) || 0,
    conv_id: Number(raw.conv_id ?? 0) || 0,
    state,
    level: Math.max(0, Math.min(100, Number(raw.level ?? 0) || 0)),
    speech_active: raw.speech_active === true,
    ...(typeof raw.elapsed_ms === 'number' ? { elapsed_ms: raw.elapsed_ms } : {}),
    seg_seq: Number(raw.seg_seq ?? 0) || 0,
    preview_text: typeof raw.preview_text === 'string' ? raw.preview_text : '',
    final_text: typeof raw.final_text === 'string' ? raw.final_text : '',
    warn_code,
    err_code: Number(raw.err_code ?? 0) || 0,
    err_msg: typeof raw.err_msg === 'string' ? raw.err_msg : '',
    ...(typeof raw.effective_device === 'string' ? { effective_device: raw.effective_device } : {}),
    ...(typeof raw.device_fallback_from === 'string' ? { device_fallback_from: raw.device_fallback_from } : {}),
    ...(raw.failover_used === true ? { failover_used: true } : {}),
    ...(typeof raw.executed_on_device_id === 'string' ? { executed_on_device_id: raw.executed_on_device_id } : {}),
    ...(typeof raw.failover_from_device_id === 'string' ? { failover_from_device_id: raw.failover_from_device_id } : {}),
  };
}

export function subscribeVoiceStatePush(handler: (payload: VoiceStatePushPayload) => void): () => void {
  return pushRouter.onTopic(TOPICS.TOPIC_VOICE, (raw) => {
    const payload = normalizeVoiceStatePush(raw);
    if (payload.failover_used) {
      clientDiagRing.record('CLI_ASR', 4, 'PROXY_FAILOVER', { from_dev: payload.failover_from_device_id, exec_dev: payload.executed_on_device_id, failover: 1 });
    }
    const warnKey = String(payload.warn_code || '').toUpperCase();
    if (payload.err_code === VOICE_ERR_EMPTY || warnKey === 'EMPTY_TOO_SHORT' || warnKey === 'EMPTY_SILENT' || payload.warn_code === 2 || payload.warn_code === 3) {
      clientDiagRing.record('CLI_ASR', 4, 'SEG_DROP', { rc: payload.err_code, reason: warnKey || 'empty', seg: payload.seg_seq });
    } else if (payload.state === 'error' || payload.err_code !== 0) {
      clientDiagRing.record('CLI_ASR', 3, 'TRANSCRIBE_FAIL', { rc: payload.err_code, seg: payload.seg_seq });
    }
    handler(payload);
  });
}

function resolveProxyHostLabel(deviceId?: string): string {
  const id = (deviceId ?? '').trim();
  if (!id) return '';
  const cand = voiceAsrConfigStore.proxyCandidates.find((c) => c.device_id === id);
  if (cand?.name) return cand.name;
  const node = clusterStore.nodes.find((n) => n.deviceId === id);
  return node ? formatDeviceLabel(node.deviceId, node) : id;
}

export interface VoiceSessionCallbacks {
  onLevel?: (level: number) => void;
  onSpeechActive?: (active: boolean) => void;
  onPreview?: (text: string) => void;
  onDeliver?: (targetConvId: number, text: string) => void;
  onTranscribingChange?: (transcribing: boolean) => void;
  onDeviceFallback?: (message: string) => void;
  onHint?: (message: string) => void;
  onError?: (message: string, errCode?: number) => void;
  onAutoStop?: (reason: 'background' | 'silence_timeout' | 'idle') => void;
  onSessionEnd?: () => void;
}

export interface VoiceSessionStartOptions {
  convId?: number;
  deviceName?: string;
  language?: string;
  formatBullets?: boolean;
  cancelOnBackground?: boolean;
  mode?: VoiceSessionMode;
}

interface OrderedVoiceQueue {
  targetConvId: number;
  discarded: boolean;
  nextCommitSeq: number;
  committedSeqs: Set<number>;
  bufferedResults: Map<number, string>;
}

export class VoiceSessionController {
  private active = false;
  private transcribing = false;
  private sessionId = 0;
  private epoch = 0;
  private pcmSeq = 0;
  private usingNativeMic = false;
  private cancelOnBackground = false;
  private queue: OrderedVoiceQueue | null = null;
  private unsubPush: (() => void) | null = null;
  private unsubBgStop: (() => void) | null = null;
  private unsubNativeErr: (() => void) | null = null;
  private terminalWaiters: Array<() => void> = [];

  constructor(private readonly cb: VoiceSessionCallbacks) {}
  get isRecording(): boolean { return this.active; }
  get isTranscribing(): boolean { return this.transcribing; }
  get currentSessionId(): number { return this.sessionId; }

  async start(opts: VoiceSessionStartOptions = {}): Promise<number> {
    if (this.active) return this.sessionId;
    const myEpoch = ++this.epoch;
    this.pcmSeq = 0;
    this.cancelOnBackground = opts.cancelOnBackground === true;
    const convId = opts.convId ?? 0;
    const hasNativeMic = typeof hostBridge.nativeMicStart === 'function';
    const mode: VoiceSessionMode = opts.mode ?? (hasNativeMic ? 'remote_pcm' : 'desktop_mic');
    this.queue = { targetConvId: convId, discarded: false, nextCommitSeq: 1, committedSeqs: new Set(), bufferedResults: new Map() };

    this.unsubPush?.();
    this.unsubPush = subscribeVoiceStatePush((payload) => {
      if (myEpoch !== this.epoch) return;
      if (this.sessionId > 0 && payload.session_id > 0 && payload.session_id !== this.sessionId) return;
      this.ingestPush(payload);
    });

    let resp: VoiceSessionStartResp;
    try {
      resp = await startVoiceSessionRpc({
        mode,
        ...(convId > 0 ? { conv_id: convId } : {}),
        ...(opts.deviceName?.trim() ? { device_name: opts.deviceName.trim() } : {}),
        sample_rate: VOICE_TARGET_SAMPLE_RATE,
        ...(opts.language && opts.language !== 'auto' ? { language: opts.language } : {}),
        format_bullets: opts.formatBullets !== false,
      });
    } catch (err) {
      this.cleanupAll(false);
      throw new Error(mapVoiceError(err));
    }

    if (myEpoch !== this.epoch || !resp?.ok || !(resp.session_id > 0)) {
      if (resp?.session_id && resp.session_id > 0) void cancelVoiceSessionRpc(resp.session_id).catch(() => undefined);
      this.cleanupAll(false);
      if (myEpoch !== this.epoch) return 0;
      throw new Error(mapVoiceError(resp));
    }

    this.sessionId = resp.session_id;
    this.active = true;
    this.transcribing = false;
    if (resp.device_fallback_from) this.cb.onDeviceFallback?.(formatDeviceFallbackMessage(resp.device_fallback_from));

    if (mode === 'remote_pcm' && hasNativeMic) {
      this.usingNativeMic = true;
      if (typeof window !== 'undefined' && typeof window.addEventListener === 'function') {
        const onNativeErr = (ev: Event): void => {
          if (!this.active && !this.usingNativeMic) return;
          const detail = (ev as CustomEvent<{ message?: string; error?: string; code?: string } | string>).detail;
          const rawErr = typeof detail === 'string' ? detail : (detail?.message || detail?.error || detail?.code || detail);
          void this.cancel();
          this.cb.onError?.(mapVoiceError(rawErr));
          this.cb.onSessionEnd?.();
        };
        window.addEventListener('bf-native-mic-error', onNativeErr);
        this.unsubNativeErr = () => window.removeEventListener('bf-native-mic-error', onNativeErr);
      }
      try {
        const nativeRes = await hostBridge.nativeMicStart!((chunk) => this.handleNativeChunk(chunk));
        if (!nativeRes?.ok) {
          const sid = this.sessionId;
          this.cleanupAll(false);
          void cancelVoiceSessionRpc(sid).catch(() => undefined);
          throw new Error(mapVoiceError(nativeRes?.error || nativeRes));
        }
      } catch (err) {
        const sid = this.sessionId;
        this.cleanupAll(false);
        if (sid > 0) void cancelVoiceSessionRpc(sid).catch(() => undefined);
        throw err instanceof Error ? err : new Error(mapVoiceError(err));
      }
    }

    this.unsubBgStop = attachVoiceBackgroundStop(() => this.handleBackgroundStopImmediate());
    return this.sessionId;
  }

  private handleNativeChunk(chunk: NativeMicChunkPayload): void {
    if (!this.active || this.sessionId <= 0) return;
    const hasRms = typeof chunk.rmsLevel === 'number' && Number.isFinite(chunk.rmsLevel);
    const localLvl = hasRms
      ? Math.max(0, Math.min(100, chunk.rmsLevel! <= 1 ? Math.round(chunk.rmsLevel! * 100) : Math.round(chunk.rmsLevel!)))
      : null;
    if (localLvl !== null) this.cb.onLevel?.(localLvl);
    if (chunk.meterOnly || !chunk.pcm16leBase64) return;
    const sid = this.sessionId;
    const seq = ++this.pcmSeq;
    void pushVoicePcmChunkRpc({ session_id: sid, seq, pcm_b64: chunk.pcm16leBase64 })
      .then((res) => {
        if (!this.active || this.sessionId !== sid || !res?.ok) return;
        if (typeof res.level === 'number' && Number.isFinite(res.level)) {
          this.cb.onLevel?.(Math.max(0, Math.min(100, res.level)));
        }
        if (typeof res.speech_active === 'boolean') this.cb.onSpeechActive?.(res.speech_active);
      })
      .catch(() => undefined);
  }

  private handleBackgroundStopImmediate(): void {
    if (!this.active && !this.transcribing) return;
    const sid = this.sessionId;
    this.active = false;
    this.stopNativeMicNow();
    this.detachBgAndNativeListeners();
    this.cb.onLevel?.(0);
    this.cb.onSpeechActive?.(false);
    if (this.cancelOnBackground) {
      this.epoch += 1;
      if (this.queue) this.queue.discarded = true;
      this.cleanupAll(false);
      if (sid > 0) void cancelVoiceSessionRpc(sid).catch(() => undefined);
    } else if (sid > 0) {
      void stopVoiceSessionRpc(sid).catch(() => undefined);
    }
    this.cb.onAutoStop?.('background');
  }

  private ingestPush(p: VoiceStatePushPayload): void {
    const q = this.queue;
    if (!q || q.discarded) return;
    if (p.device_fallback_from) this.cb.onDeviceFallback?.(formatDeviceFallbackMessage(p.device_fallback_from));
    if (p.failover_used && this.cb.onHint) {
      const newHost = resolveProxyHostLabel(p.executed_on_device_id) || t('其他在线电脑');
      const oldHost = resolveProxyHostLabel(p.failover_from_device_id);
      this.cb.onHint(
        oldHost
          ? t('{oldHost} 不可达，语音识别已自动切换至 {newHost}', { oldHost, newHost })
          : t('语音代理已切换至 {host}', { host: newHost }),
      );
    }
    if (p.preview_text) this.cb.onPreview?.(p.preview_text);
    if (p.final_text) {
      const seq = p.seg_seq > 0 ? p.seg_seq : q.nextCommitSeq;
      if (!q.committedSeqs.has(seq) && !q.bufferedResults.has(seq)) q.bufferedResults.set(seq, p.final_text);
      while (q.bufferedResults.has(q.nextCommitSeq)) {
        const s = q.nextCommitSeq;
        const txt = q.bufferedResults.get(s) ?? '';
        q.bufferedResults.delete(s);
        q.nextCommitSeq += 1;
        if (!q.committedSeqs.has(s)) {
          q.committedSeqs.add(s);
          if (txt) this.cb.onDeliver?.(q.targetConvId, txt);
        }
      }
      if (q.committedSeqs.size > 8) {
        const floor = q.nextCommitSeq - 8;
        for (const old of q.committedSeqs) if (old < floor) q.committedSeqs.delete(old);
      }
    }
    if (p.state === 'rec') {
      this.cb.onLevel?.(p.level);
      this.cb.onSpeechActive?.(p.speech_active);
      return;
    }
    if (p.state === 'asr') {
      this.active = false;
      this.stopNativeMicNow();
      this.detachBgAndNativeListeners();
      this.cb.onLevel?.(0);
      this.cb.onSpeechActive?.(false);
      if (!this.transcribing) {
        this.transcribing = true;
        this.cb.onTranscribingChange?.(true);
      }
      return;
    }
    if (p.state === 'error') {
      this.cleanupAll(true);
      this.cb.onError?.(mapVoiceError(p.err_code || p.err_msg), p.err_code || undefined);
      this.cb.onSessionEnd?.();
      return;
    }
    const wasActive = this.active;
    const warnMsg = mapVoiceWarnCode(p.warn_code);
    this.cleanupAll(true);
    if (p.err_code === VOICE_ERR_EMPTY) this.cb.onHint?.(formatVoiceEmptyAudioHint(String(p.warn_code || 'silent')));
    else if (p.err_code !== 0) this.cb.onError?.(mapVoiceError(p.err_code || p.err_msg), p.err_code);
    else if (warnMsg) this.cb.onHint?.(warnMsg);
    if (wasActive) {
      const reason = String(p.warn_code).toUpperCase() === 'SILENCE_TIMEOUT' || p.warn_code === 1 ? 'silence_timeout' : 'idle';
      this.cb.onAutoStop?.(reason);
    }
    this.cb.onSessionEnd?.();
  }

  async stop(): Promise<void> {
    if (!this.active) {
      if (!this.transcribing) this.cleanupAll(false);
      return;
    }
    const sid = this.sessionId;
    if (this.usingNativeMic) {
      this.usingNativeMic = false;
      await hostBridge.nativeMicStop?.().catch(() => undefined);
    }
    this.active = false;
    this.detachBgAndNativeListeners();
    this.cb.onLevel?.(0);
    this.cb.onSpeechActive?.(false);
    if (sid <= 0) {
      this.cleanupAll(true);
      return;
    }
    try {
      const res = (await stopVoiceSessionRpc(sid)) as { state?: string; flushing?: boolean } | undefined;
      if (this.sessionId !== sid) return;
      if (res?.state === 'asr' || res?.flushing === true) {
        if (!this.transcribing) {
          this.transcribing = true;
          this.cb.onTranscribingChange?.(true);
        }
      } else {
        this.cleanupAll(true);
        this.cb.onSessionEnd?.();
      }
    } catch (err) {
      this.cleanupAll(true);
      this.cb.onError?.(mapVoiceError(err));
      this.cb.onSessionEnd?.();
    }
  }

  waitForTerminal(timeoutMs = 5000): Promise<void> {
    if (!this.active && !this.transcribing) return Promise.resolve();
    return new Promise<void>((resolve) => {
      let done = false;
      const finish = (): void => {
        if (done) return;
        done = true;
        clearTimeout(tId);
        resolve();
      };
      const tId = setTimeout(finish, timeoutMs);
      this.terminalWaiters.push(finish);
    });
  }

  async cancel(): Promise<void> {
    const sid = this.sessionId;
    this.epoch += 1;
    if (this.queue) this.queue.discarded = true;
    this.cleanupAll(true);
    if (sid > 0) await cancelVoiceSessionRpc(sid).catch(() => undefined);
  }

  destroy(): void {
    const sid = this.sessionId;
    this.epoch += 1;
    if (this.queue) this.queue.discarded = true;
    this.cleanupAll(false);
    if (sid > 0) void cancelVoiceSessionRpc(sid).catch(() => undefined);
  }

  private stopNativeMicNow(): void {
    if (!this.usingNativeMic) return;
    this.usingNativeMic = false;
    void hostBridge.nativeMicStop?.().catch(() => undefined);
  }

  private detachBgAndNativeListeners(): void {
    this.unsubBgStop?.();
    this.unsubBgStop = null;
    this.unsubNativeErr?.();
    this.unsubNativeErr = null;
  }

  private cleanupAll(emitCallbacks: boolean): void {
    const wasTranscribing = this.transcribing;
    this.active = false;
    this.transcribing = false;
    this.sessionId = 0;
    this.stopNativeMicNow();
    this.detachBgAndNativeListeners();
    this.unsubPush?.();
    this.unsubPush = null;
    if (emitCallbacks) {
      this.cb.onLevel?.(0);
      this.cb.onSpeechActive?.(false);
      if (wasTranscribing) this.cb.onTranscribingChange?.(false);
    }
    for (const w of this.terminalWaiters.splice(0)) w();
  }
}

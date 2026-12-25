import { clientDiagRing, extractDiagErr } from './client-diag-ring';
import { isEn, t } from './i18n/index.svelte';
import { rpcClient } from '../rpc/client';
import { hostBridge, type NativeMicChunkPayload } from '../rpc/host_bridge';
import {
  attachVoiceBackgroundStop, createVoiceAudioContext, formatDeviceFallbackMessage, hasVoiceAudioContext,
  mapVoiceRecorderError, normalizeNativeMicLevel, openMicStreamWithFallback,
} from './voice-input-devices';
import {
  computeInt16Rms, encodeVoiceSegmentCut, normalizeTranscribeResponse,
  pcm16leBase64ToInt16, StreamingPcm16Resampler, trimInt16ChunksToTail,
  VOICE_AUTO_MIN_VOICED_MS, VOICE_FINAL_MIN_VOICED_MS, VOICE_IDLE_SILENCE_STOP_MS,
  VOICE_LEVEL_TICK_MS, VOICE_MAX_TOTAL_MS,
  type RawTranscribeRpcResponse, type TranscribeSegmentResult, type VoiceRecorderCallbacks,
  type VoiceRecorderStartOptions,
} from './voice-vad-pcm';
import {
  calcYiweiAudioLevelFromInt16, VOICE_BACKPRESSURE_HARD_CAP_SAMPLES, VOICE_PREROLL_SAMPLES,
  VOICE_TARGET_SAMPLE_RATE, VOICE_VAD_SUBFRAME_MS, VOICE_VAD_SUBFRAME_SAMPLES, VoiceVadSegmenter,
  type VoiceVadCutKind,
} from './voice-vad-segmenter';

export { computeRmsLevel, mapVoiceRecorderError, normalizeNativeMicLevel } from './voice-input-devices';
export {
  downsampleFloat32ToInt16Pcm, int16ToPcm16leBase64, pcm16leBase64ToInt16,
  VOICE_AUTO_MIN_VOICED_MS, VOICE_FINAL_MIN_VOICED_MS, VOICE_IDLE_SILENCE_STOP_MS,
  VOICE_LEVEL_TICK_MS, VOICE_MAX_TOTAL_MS, VOICE_MIN_RECORD_MS,
  type TranscribeSegmentResult, type VoiceRecorderCallbacks, type VoiceRecorderStartOptions,
  type VoiceSegmentPayload,
} from './voice-vad-pcm';
export {
  calcYiweiAudioLevelFromInt16, calcYiweiAudioLevelFromRms, VOICE_AUTO_MIN_SEG_SAMPLES,
  VOICE_BACKPRESSURE_HARD_CAP_MS, VOICE_BACKPRESSURE_HARD_CAP_SAMPLES,
  VOICE_MAX_CUT_OVERLAP_SAMPLES, VOICE_MAX_SEG_MS, VOICE_MAX_SEGMENT_MS, VOICE_PAUSE_LONG_MS,
  VOICE_PAUSE_SHORT_MS, VOICE_PAUSE_TAIL_SAMPLES, VOICE_PREROLL_SAMPLES, VOICE_SEG_LONG_MS,
  VOICE_TARGET_SAMPLE_RATE, VOICE_YW_LEVEL_THRESH,
} from './voice-vad-segmenter';

export class VoiceRecorderController {
  private static nextSessionSeq = 0;

  private stream: MediaStream | null = null;
  private audioCtx: AudioContext | null = null;
  private sourceNode: MediaStreamAudioSourceNode | null = null;
  private processorNode: ScriptProcessorNode | null = null;
  private gainNode: GainNode | null = null;
  private tickTimer: ReturnType<typeof setInterval> | null = null;
  private trackedAudioTrack: MediaStreamTrack | null = null;
  private trackEndedHandler: (() => void) | null = null;
  private usingNativeMic = false;
  private acceptingNativeFlush = false;
  private unsubBgStop: (() => void) | null = null;

  private active = false;
  private currentSessionId = 0;
  private startedAtMs = 0;
  private lastSpeechWallMs = 0;
  private lastLevelEmitMs = 0;

  private chunks: Int16Array[] = [];
  private totalSamples = 0;
  private vadRemainder = new Int16Array(0);
  private prerollLimit = VOICE_PREROLL_SAMPLES;
  private readonly vad = new VoiceVadSegmenter();
  private readonly resampler = new StreamingPcm16Resampler(VOICE_TARGET_SAMPLE_RATE);
  private segSeq = 0;
  private emittedSegCount = 0;
  private backpressured = false;
  private pendingCut: VoiceVadCutKind | null = null;

  constructor(private readonly cb: VoiceRecorderCallbacks) {}

  get isRecording(): boolean { return this.active; }
  get sessionId(): number { return this.currentSessionId; }
  get bufferedSamples(): number { return this.totalSamples; }
  get segmentDurationMs(): number { return this.vad.segmentSpeechMs; }
  get hasPendingCut(): boolean { return this.pendingCut !== null; }

  setBackpressure(busy: boolean): void {
    this.backpressured = busy;
    if (!busy && this.active && this.pendingCut) {
      const cutKind = this.pendingCut;
      this.pendingCut = null;
      this.cutSegment(cutKind, false);
    }
  }

  private resetSessionState(): void {
    VoiceRecorderController.nextSessionSeq += 1;
    this.currentSessionId = VoiceRecorderController.nextSessionSeq;
    this.active = true;
    this.startedAtMs = Date.now();
    this.lastSpeechWallMs = this.startedAtMs;
    this.lastLevelEmitMs = 0;
    this.chunks = [];
    this.totalSamples = 0;
    this.vadRemainder = new Int16Array(0);
    this.prerollLimit = VOICE_PREROLL_SAMPLES;
    this.vad.resetAll();
    this.resampler.reset();
    this.segSeq = 0;
    this.emittedSegCount = 0;
    this.backpressured = false;
    this.pendingCut = null;
    this.acceptingNativeFlush = false;
  }

  private startElapsedTicker(): void {
    this.tickTimer = setInterval(() => {
      if (!this.active) return;
      const now = Date.now();
      const elapsed = Math.max(0, now - this.startedAtMs);
      const remaining = Math.max(0, VOICE_MAX_TOTAL_MS - elapsed);
      this.cb.onElapsed?.(elapsed, remaining);
      if (Math.max(0, now - this.lastSpeechWallMs) >= VOICE_IDLE_SILENCE_STOP_MS) {
        void this.stopWithReason('silence_timeout');
      }
    }, 250);
  }

  async start(opts?: VoiceRecorderStartOptions): Promise<void> {
    if (this.active) return;
    const nativeStart = hostBridge.nativeMicStart;
    if (typeof nativeStart === 'function') {
      this.resetSessionState();
      this.usingNativeMic = true;
      const fallbackErr = isEn() ? 'Failed to start native microphone' : '原生麦克风启动失败';
      let nativeFailLogged = false;
      try {
        const res = await nativeStart((payload) => this.processNativePcmChunk(payload));
        if (!res?.ok) {
          this.active = false;
          this.usingNativeMic = false;
          nativeFailLogged = true;
          clientDiagRing.record('CLI_ASR', 3, 'MIC_FAIL', { native: 1, err_name: 'NATIVE_START_FAIL' });
          throw new Error(res?.error || fallbackErr);
        }
        this.unsubBgStop = attachVoiceBackgroundStop(() => { if (this.active) void this.stop(); });
        this.startElapsedTicker();
        return;
      } catch (err) {
        this.active = false;
        this.usingNativeMic = false;
        this.cleanupAudioNodes();
        if (!nativeFailLogged) {
          const { err_name } = extractDiagErr(err, 'NATIVE_START_ERR');
          clientDiagRing.record('CLI_ASR', 3, 'MIC_FAIL', { native: 1, err_name });
        }
        throw err instanceof Error ? err : new Error(fallbackErr);
      }
    }
    if (typeof navigator === 'undefined' || !navigator.mediaDevices?.getUserMedia) {
      clientDiagRing.record('CLI_ASR', 3, 'MIC_FAIL', { native: 0, err_name: 'NO_MEDIA_DEVICES' });
      throw new Error(t('当前环境不支持麦克风录音'));
    }
    if (!hasVoiceAudioContext()) {
      clientDiagRing.record('CLI_ASR', 3, 'MIC_FAIL', { native: 0, err_name: 'NO_AUDIO_CTX' });
      throw new Error(t('当前环境不支持 Web Audio 采集'));
    }

    let micRes: Awaited<ReturnType<typeof openMicStreamWithFallback>>;
    try {
      micRes = await openMicStreamWithFallback({ deviceId: opts?.deviceId });
    } catch (err) {
      const { err_name } = extractDiagErr(err, 'MIC_OPEN_FAIL');
      clientDiagRing.record('CLI_ASR', 3, 'MIC_FAIL', { native: 0, err_name });
      throw new Error(mapVoiceRecorderError(err));
    }
    const stream = micRes.stream;

    let ctx: AudioContext | null = null;
    try {
      ctx = createVoiceAudioContext(VOICE_TARGET_SAMPLE_RATE);
      if (!ctx) throw new Error(t('当前环境不支持 Web Audio 采集'));
      if (ctx.state === 'suspended') await ctx.resume().catch(() => undefined);
      if (ctx.state !== 'running') throw new Error(t('音频采集未激活，请再次点击麦克风按钮'));
      const source = ctx.createMediaStreamSource(stream);
      const processor = ctx.createScriptProcessor(1024, 1, 1);
      const silentGain = ctx.createGain();
      silentGain.gain.value = 0;

      this.resetSessionState();
      this.stream = stream;
      this.audioCtx = ctx;
      this.sourceNode = source;
      this.processorNode = processor;
      this.gainNode = silentGain;

      const activeCtx = ctx;
      processor.onaudioprocess = (ev: AudioProcessingEvent) => {
        if (!this.active) return;
        const input = ev.inputBuffer.getChannelData(0);
        this.processFrame(input, activeCtx.sampleRate || VOICE_TARGET_SAMPLE_RATE);
      };

      source.connect(processor);
      processor.connect(silentGain);
      silentGain.connect(ctx.destination);

      const primaryTrack =
        (typeof stream.getAudioTracks === 'function' ? stream.getAudioTracks()[0] : undefined) ??
        stream.getTracks()[0] ??
        null;
      if (primaryTrack && typeof primaryTrack.addEventListener === 'function') {
        const onEnded = (): void => {
          if (!this.active) return;
          clientDiagRing.record('CLI_ASR', 3, 'MIC_FAIL', { native: 0, err_name: 'TRACK_ENDED' });
          void this.stop().finally(() => {
            this.cb.onError?.(t('当前麦克风已断开，已停止录音'));
          });
        };
        primaryTrack.addEventListener('ended', onEnded);
        this.trackedAudioTrack = primaryTrack;
        this.trackEndedHandler = onEnded;
      }

      this.unsubBgStop = attachVoiceBackgroundStop(() => { if (this.active) void this.stop(); });
      this.startElapsedTicker();

      if (micRes.usedFallback) {
        this.cb.onDeviceFallback?.(formatDeviceFallbackMessage(opts?.deviceLabel));
      }
    } catch (err) {
      for (const track of stream.getTracks()) {
        try { track.stop(); } catch { /* Ignore */ }
      }
      if (ctx && !this.audioCtx) void ctx.close().catch(() => undefined);
      this.cleanupAudioNodes();
      const { err_name } = extractDiagErr(err, 'AUDIO_CTX_FAIL');
      clientDiagRing.record('CLI_ASR', 3, 'MIC_FAIL', { native: 0, err_name });
      throw new Error(mapVoiceRecorderError(err));
    }
  }

  private emitAudioLevel(level: number): void {
    if (!this.cb.onLevel) return;
    const now = Date.now();
    if (now - this.lastLevelEmitMs < VOICE_LEVEL_TICK_MS) return;
    this.lastLevelEmitMs = now;
    this.cb.onLevel(level);
  }

  private pushSubframesToVad(
    pcm16: Int16Array,
    opts: { allowCut: boolean; flushRemainder?: boolean },
  ): void {
    let combined: Int16Array;
    if (this.vadRemainder.length > 0 && pcm16.length > 0) {
      combined = new Int16Array(this.vadRemainder.length + pcm16.length);
      combined.set(this.vadRemainder, 0);
      combined.set(pcm16, this.vadRemainder.length);
    } else if (this.vadRemainder.length > 0) {
      combined = this.vadRemainder;
    } else {
      combined = pcm16;
    }
    this.vadRemainder = new Int16Array(0);

    let offset = 0;
    while (offset + VOICE_VAD_SUBFRAME_SAMPLES <= combined.length) {
      const sub = combined.subarray(offset, offset + VOICE_VAD_SUBFRAME_SAMPLES);
      offset += VOICE_VAD_SUBFRAME_SAMPLES;
      this.consumeVadSubframe(sub, VOICE_VAD_SUBFRAME_MS, opts.allowCut);
      if (opts.allowCut && !this.active) return;
    }

    const tail = combined.subarray(offset);
    if (tail.length === 0) return;
    if (opts.flushRemainder) {
      const tailMs = (tail.length / VOICE_TARGET_SAMPLE_RATE) * 1000;
      this.consumeVadSubframe(tail, tailMs, false);
    } else {
      this.vadRemainder = tail.slice();
    }
  }

  private consumeVadSubframe(sub: Int16Array, frameMs: number, allowCut: boolean): void {
    const subLevel = calcYiweiAudioLevelFromInt16(sub);
    const dec = this.vad.pushFrame({ level: subLevel, frameMs });
    const copy = sub.slice();
    this.chunks.push(copy);
    this.totalSamples += copy.length;
    if (!allowCut) return;
    if (!this.vad.isSpoken) {
      this.totalSamples = trimInt16ChunksToTail(this.chunks, this.totalSamples, this.prerollLimit);
      if (dec.idleSilenceMs >= VOICE_IDLE_SILENCE_STOP_MS) void this.stopWithReason('silence_timeout');
      return;
    }
    if (dec.isSpeech) {
      this.lastSpeechWallMs = Date.now();
      if (this.pendingCut === 'pause') this.pendingCut = null;
    }
    if (this.totalSamples >= VOICE_BACKPRESSURE_HARD_CAP_SAMPLES) {
      this.pendingCut = null;
      this.cutSegment('max', false);
      return;
    }
    if (dec.cutKind) {
      if (this.backpressured) {
        if (dec.cutKind === 'max' || !this.pendingCut) this.pendingCut = dec.cutKind;
      } else {
        this.cutSegment(dec.cutKind, false);
      }
      return;
    }
    if (dec.idleSilenceMs >= VOICE_IDLE_SILENCE_STOP_MS) void this.stopWithReason('silence_timeout');
  }

  private processPcm16Samples(pcm16: Int16Array, _rms: number, level: number): void {
    if (pcm16.length === 0) return;
    this.emitAudioLevel(level);
    this.pushSubframesToVad(pcm16, { allowCut: true });
  }

  private processNativePcmChunk(payload: NativeMicChunkPayload): void {
    if (!this.active && !this.acceptingNativeFlush) return;
    if (payload.meterOnly || !payload.pcm16leBase64) {
      if (this.active) {
        this.emitAudioLevel(normalizeNativeMicLevel(payload.rmsLevel, 0));
      }
      return;
    }
    const pcm16 = pcm16leBase64ToInt16(payload.pcm16leBase64);
    if (pcm16.length === 0) return;
    const rms = computeInt16Rms(pcm16);
    if (this.acceptingNativeFlush) {
      this.pushSubframesToVad(pcm16, { allowCut: false });
      return;
    }
    this.processPcm16Samples(pcm16, rms, normalizeNativeMicLevel(payload.rmsLevel, rms));
  }

  private processFrame(input: Float32Array, sampleRate: number): void {
    const pcm16 = this.resampler.pushFloat32(input, sampleRate);
    if (pcm16.length === 0) return;
    this.processPcm16Samples(pcm16, computeInt16Rms(pcm16), calcYiweiAudioLevelFromInt16(pcm16));
  }

  private cutSegment(kind: VoiceVadCutKind | 'final', isFinal: boolean): void {
    const capturedChunks = this.chunks;
    const sampleCount = this.totalSamples;
    const trailingSilenceMs = this.vad.trailingSilenceMs;
    if (sampleCount <= 0) {
      this.chunks = [];
      this.totalSamples = 0;
      this.vad.resetAfterCut();
      return;
    }

    // BF-679: 250ms auto cut / 100ms (>=3200B) final cut aligned with C11 bf_biz_voice_asr.c uMinPcm.
    const minRecordMs = isFinal ? VOICE_FINAL_MIN_VOICED_MS : VOICE_AUTO_MIN_VOICED_MS;
    const cut = encodeVoiceSegmentCut(capturedChunks, sampleCount, kind, trailingSilenceMs, minRecordMs);
    this.chunks = cut.nextCarry.length > 0 ? [cut.nextCarry] : [];
    this.totalSamples = cut.nextCarry.length;
    this.prerollLimit = cut.nextPrerollLimit;
    this.vad.resetAfterCut();

    if (cut.tooShort) {
      clientDiagRing.record('CLI_ASR', 4, 'SEG_DROP', {
        kind: isFinal ? 'final' : kind === 'max' ? 'max_seg' : 'pause',
        reason: 'too_short',
        native: this.usingNativeMic ? 1 : 0,
      });
      if (isFinal && this.emittedSegCount === 0) this.cb.onEmptyAudio?.('too_short');
      return;
    }
    if (!cut.audioB64) return;

    this.segSeq += 1;
    this.emittedSegCount += 1;
    void this.cb.onSegment?.({
      recordSessionId: this.currentSessionId,
      segSeq: this.segSeq,
      seq: this.segSeq,
      audioB64: cut.audioB64,
      durationMs: cut.durationMs,
      isFinal,
    });
  }

  private emitFinalSegment(): void {
    this.pendingCut = null;
    if (this.vadRemainder.length > 0) {
      this.pushSubframesToVad(new Int16Array(0), { allowCut: false, flushRemainder: true });
    }
    if (!this.vad.isSpoken) {
      const hadAny = this.emittedSegCount > 0;
      this.chunks = [];
      this.totalSamples = 0;
      this.vad.resetAfterCut();
      if (!hadAny) {
        clientDiagRing.record('CLI_ASR', 4, 'SEG_DROP', {
          kind: 'final',
          reason: 'silent',
          native: this.usingNativeMic ? 1 : 0,
        });
        this.cb.onEmptyAudio?.('silent');
      }
      return;
    }
    this.cutSegment('final', true);
  }

  private cleanupSessionListeners(): void {
    if (this.tickTimer !== null) {
      clearInterval(this.tickTimer);
      this.tickTimer = null;
    }
    this.unsubBgStop?.();
    this.unsubBgStop = null;
  }

  private cleanupAudioNodes(): void {
    this.cleanupSessionListeners();
    this.resampler.reset();
    if (this.usingNativeMic) {
      this.usingNativeMic = false;
      void hostBridge.nativeMicStop?.().catch(() => undefined);
    }
    if (this.trackedAudioTrack && this.trackEndedHandler) {
      this.trackedAudioTrack.removeEventListener?.('ended', this.trackEndedHandler);
      this.trackedAudioTrack = null;
      this.trackEndedHandler = null;
    }
    if (this.processorNode) {
      this.processorNode.onaudioprocess = null;
      try { this.processorNode.disconnect(); } catch { /* Ignore */ }
      this.processorNode = null;
    }
    if (this.sourceNode) {
      try { this.sourceNode.disconnect(); } catch { /* Ignore */ }
      this.sourceNode = null;
    }
    if (this.gainNode) {
      try { this.gainNode.disconnect(); } catch { /* Ignore */ }
      this.gainNode = null;
    }
    if (this.stream) {
      for (const track of this.stream.getTracks()) {
        try { track.stop(); } catch { /* Ignore */ }
      }
      this.stream = null;
    }
    if (this.audioCtx) {
      const ctx = this.audioCtx;
      this.audioCtx = null;
      void ctx.close().catch(() => undefined);
    }
  }

  private async stopWithReason(reason: 'max_duration' | 'silence_timeout'): Promise<void> {
    if (!this.active) return;
    clientDiagRing.record('CLI_ASR', 4, 'REC_AUTOSTOP', { reason, native: this.usingNativeMic ? 1 : 0 });
    await this.stop();
    this.cb.onAutoStop?.(reason);
  }

  async stop(): Promise<void> {
    if (!this.active) { this.cleanupAudioNodes(); return; }
    this.active = false;
    if (this.usingNativeMic) {
      this.usingNativeMic = false;
      this.acceptingNativeFlush = true;
      this.cleanupSessionListeners();
      try { await hostBridge.nativeMicStop?.(); } catch { /* emit captured audio */ }
      finally { this.acceptingNativeFlush = false; }
    } else {
      const tail = this.resampler.flush();
      if (tail.length > 0) this.pushSubframesToVad(tail, { allowCut: false });
    }
    this.cleanupAudioNodes();
    this.cb.onLevel?.(0);
    this.emitFinalSegment();
  }
}

export async function transcribeVoiceSegment(opts: {
  audioB64: string;
  language?: string;
  formatBullets?: boolean;
  proxyDeviceId?: string;
}): Promise<TranscribeSegmentResult> {
  const params: Record<string, unknown> = {
    audio_b64: opts.audioB64,
    format: 'pcm16le',
    sample_rate: VOICE_TARGET_SAMPLE_RATE,
    format_bullets: opts.formatBullets ?? true,
  };
  if (opts.language && opts.language !== 'auto') {
    params.language = opts.language;
  }
  if (opts.proxyDeviceId && opts.proxyDeviceId.trim()) {
    params.proxy_device_id = opts.proxyDeviceId.trim();
  }
  const t0 = Date.now();
  try {
    const res = await rpcClient.call<RawTranscribeRpcResponse>(
      'voice.asr.transcribe',
      params,
      { timeoutMs: 60_000 },
    );
    const norm = normalizeTranscribeResponse(res);
    const ms = norm.latencyMs > 0 ? Math.round(norm.latencyMs) : Date.now() - t0;
    if (!norm.ok) {
      clientDiagRing.record('CLI_ASR', 3, 'TRANSCRIBE_FAIL', { ms, rc: -1, err_name: 'ASR_NOT_OK' });
      return norm;
    }
    const execDev = norm.executedOnDeviceId || opts.proxyDeviceId?.trim() || 'local';
    if (norm.failoverUsed) {
      clientDiagRing.record('CLI_ASR', 4, 'PROXY_FAILOVER', {
        from_dev: norm.failoverFromDeviceId || opts.proxyDeviceId?.trim() || 'unknown',
        to_dev: execDev,
        ms,
      });
    }
    return norm;
  } catch (err) {
    const { rc, err_name } = extractDiagErr(err, 'TRANSCRIBE_ERR');
    clientDiagRing.record('CLI_ASR', 3, 'TRANSCRIBE_FAIL', { ms: Date.now() - t0, rc, err_name });
    throw err;
  }
}

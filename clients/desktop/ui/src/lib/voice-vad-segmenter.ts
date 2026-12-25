export const VOICE_TARGET_SAMPLE_RATE = 16_000;
export const VOICE_VAD_SUBFRAME_MS = 20;
export const VOICE_VAD_SUBFRAME_SAMPLES = 320; // 20ms @ 16kHz (divides 100ms & 50ms native chunks)

// 1:1 Yiwei_C constants (yw_voice_pipe.h / yw_voice_pipe.c / yw_audio_cap.c)
export const VOICE_YW_LEVEL_THRESH = 8; // -49.7 dBFS / normalized rms ~= 0.00327
export const VOICE_SEG_LONG_MS = 3_000;
export const VOICE_PAUSE_SHORT_MS = 890; // segMs < 3000ms (YW_VOICE_SEG_PAUSE_MS)
export const VOICE_PAUSE_LONG_MS = 760; // segMs >= 3000ms (YW_VOICE_SEG_PAUSE_LONG_MS)
export const VOICE_MAX_SEG_MS = 16_000; // 512KB PCM = 666.7KiB B64 (<< 960KiB M3 Ch2 frame limit)
export const VOICE_MAX_SEGMENT_MS = VOICE_MAX_SEG_MS;
export const VOICE_BACKPRESSURE_HARD_CAP_MS = 18_000;
export const VOICE_BACKPRESSURE_HARD_CAP_SAMPLES = 288_000; // 18s @ 16kHz = 750.0KiB B64 << 960KiB
export const VOICE_PREROLL_SAMPLES = 4_800; // 0.30s @ 16kHz (YW__VP_LEAD_PREROLL_SAMPLES)
export const VOICE_PAUSE_TAIL_SAMPLES = 1_600; // 0.10s @ 16kHz (YW_VOICE_SEG_TAIL_SAMPLES)
export const VOICE_MAX_CUT_OVERLAP_SAMPLES = 5_600; // 0.35s @ 16kHz (YW_VOICE_SEG_OVERLAP_SAMPLES)
export const VOICE_AUTO_MIN_SEG_SAMPLES = 4_000; // 250ms @ 16kHz (YW__VP_RAW_MIN_SEG_SAMPLES)

export type VoiceVadCutKind = 'pause' | 'max';

export interface VoiceVadFrameInput {
  level: number;
  frameMs: number;
}

export interface VoiceVadFrameDecision {
  isSpeech: boolean;
  startedSpeech: boolean;
  cutKind: VoiceVadCutKind | null;
  trailingSilenceMs: number;
  segSpeechMs: number;
  idleSilenceMs: number;
}

/**
 * 1:1 Yiwei_C `yw__audio_calc_level` (`yw_audio_cap.c:565-600`) for normalized RMS in `[0, 1]`.
 * Directly applies `20 * log10(rms)` (NEVER divides by `32768.0`!) and maps `-50 dBFS -> 0`,
 * `-20 dBFS -> 100` with `pow(clamp(dLin, 0, 1), 0.55) * 100`.
 */
export function calcYiweiAudioLevelFromRms(rms: number): number {
  if (!Number.isFinite(rms) || rms <= 1e-9) return 0;
  const dDb = 20.0 * Math.log10(rms);
  const dLin = (dDb + 50.0) / 30.0;
  if (dLin <= 0) return 0;
  if (dLin >= 1) return 100;
  const dNorm = Math.pow(dLin, 0.55) * 100.0;
  return dNorm >= 100 ? 100 : Math.floor(dNorm + 0.5);
}

/**
 * 1:1 Yiwei_C `yw__audio_calc_level` (`yw_audio_cap.c:565-600`) for raw signed Int16 PCM samples.
 * Computes `dRms = sqrt(sum(s^2) / N)` and converts via `20 * log10(dRms / 32768.0)`.
 */
export function calcYiweiAudioLevelFromInt16(samples: Int16Array): number {
  const n = samples.length;
  if (n === 0) return 0;
  let sumSq = 0;
  for (let i = 0; i < n; i += 1) {
    const v = samples[i]!;
    sumSq += v * v;
  }
  if (sumSq <= 0) return 0;
  const dRms = Math.sqrt(sumSq / n);
  if (dRms <= 1e-6) return 0;
  return calcYiweiAudioLevelFromRms(dRms / 32768.0);
}

/** 1:1 Yiwei_C `yw__vp_raw_quiet_thresh`: `< 3000ms -> 890ms`, `>= 3000ms -> 760ms`. */
export function resolvePauseThresholdMs(segMs: number): number {
  return segMs >= VOICE_SEG_LONG_MS ? VOICE_PAUSE_LONG_MS : VOICE_PAUSE_SHORT_MS;
}

export function concatInt16Chunks(chunks: readonly Int16Array[], totalSamples: number): Int16Array {
  const out = new Int16Array(totalSamples);
  let offset = 0;
  for (const chunk of chunks) {
    out.set(chunk, offset);
    offset += chunk.length;
  }
  return out;
}

/**
 * Slice captured PCM samples for a segment cut (1:1 Yiwei_C without valley search):
 * - `'pause'`: trim excess trailing silence keeping `VOICE_PAUSE_TAIL_SAMPLES` (1600 = 0.10s), `nextCarry = empty`.
 * - `'max'`: send full buffer and directly retain trailing `VOICE_MAX_CUT_OVERLAP_SAMPLES` (5600 = 0.35s) overlap.
 * - `'final'`: send full buffer, `nextCarry = empty`.
 */
export function sliceSegmentForCut(
  allSamples: Int16Array,
  kind: VoiceVadCutKind | 'final',
  trailingSilenceMs: number,
  sampleRate = VOICE_TARGET_SAMPLE_RATE,
): { sendSamples: Int16Array; nextCarry: Int16Array; nextPrerollLimit: number } {
  if (allSamples.length === 0) {
    return {
      sendSamples: new Int16Array(0),
      nextCarry: new Int16Array(0),
      nextPrerollLimit: VOICE_PREROLL_SAMPLES,
    };
  }
  if (kind === 'pause') {
    const silenceSamples = Math.round((trailingSilenceMs / 1000) * sampleRate);
    const trimExcess = Math.max(0, silenceSamples - VOICE_PAUSE_TAIL_SAMPLES);
    const keepLen = Math.max(1, allSamples.length - trimExcess);
    return {
      sendSamples: allSamples.subarray(0, keepLen),
      nextCarry: new Int16Array(0),
      nextPrerollLimit: VOICE_PREROLL_SAMPLES,
    };
  }
  if (kind === 'max') {
    const overlapStart = Math.max(0, allSamples.length - VOICE_MAX_CUT_OVERLAP_SAMPLES);
    const carry = allSamples.slice(overlapStart);
    return {
      sendSamples: allSamples,
      nextCarry: carry,
      nextPrerollLimit: Math.max(VOICE_MAX_CUT_OVERLAP_SAMPLES, carry.length),
    };
  }
  return {
    sendSamples: allSamples,
    nextCarry: new Int16Array(0),
    nextPrerollLimit: VOICE_PREROLL_SAMPLES,
  };
}

/**
 * 1:1 Yiwei_C `yw__vp_tick_raw_segment` (`yw_voice_pipe.c:830-875`) state machine:
 * - Single threshold: `level >= 8` immediately sets `spoken=true`, `utterSpoken=true`, clears `trailingSilenceMs=0` & `idleSilenceMs=0`.
 * - Pre-speech silence does NOT accumulate `segSpeechMs` (only `idleSilenceMs`).
 * - Two-tier pause commit: `< 3000ms -> 890ms`, `>= 3000ms -> 760ms`.
 * - Max segment cut at `16_000ms`.
 */
export class VoiceVadSegmenter {
  private spoken = false;
  private utterSpoken = false;
  private segMs = 0;
  private trailingSilence = 0;
  private idleSilence = 0;

  get isSpoken(): boolean { return this.spoken; }
  get hasUtterSpoken(): boolean { return this.utterSpoken; }
  get segmentSpeechMs(): number { return this.segMs; }
  get trailingSilenceMs(): number { return this.trailingSilence; }
  get idleSilenceMs(): number { return this.idleSilence; }

  resetAll(): void {
    this.spoken = false;
    this.utterSpoken = false;
    this.segMs = 0;
    this.trailingSilence = 0;
    this.idleSilence = 0;
  }

  resetAfterCut(): void {
    this.spoken = false;
    this.segMs = 0;
    this.trailingSilence = 0;
  }

  pushFrame(input: VoiceVadFrameInput): VoiceVadFrameDecision {
    const { level, frameMs } = input;
    const isSpeech = Number.isFinite(level) && level >= VOICE_YW_LEVEL_THRESH;

    if (isSpeech) {
      const startedSpeech = !this.spoken;
      this.spoken = true;
      this.utterSpoken = true;
      this.trailingSilence = 0;
      this.idleSilence = 0;
      this.segMs += frameMs;
      const cutKind: VoiceVadCutKind | null = this.segMs >= VOICE_MAX_SEG_MS ? 'max' : null;
      return {
        isSpeech: true,
        startedSpeech,
        cutKind,
        trailingSilenceMs: 0,
        segSpeechMs: this.segMs,
        idleSilenceMs: 0,
      };
    }

    if (!this.spoken) {
      this.segMs = 0;
      this.trailingSilence = 0;
      this.idleSilence += frameMs;
      return {
        isSpeech: false,
        startedSpeech: false,
        cutKind: null,
        trailingSilenceMs: 0,
        segSpeechMs: 0,
        idleSilenceMs: this.idleSilence,
      };
    }

    this.trailingSilence += frameMs;
    this.idleSilence += frameMs;
    this.segMs += frameMs;

    let cutKind: VoiceVadCutKind | null = null;
    if (this.segMs >= VOICE_MAX_SEG_MS) {
      cutKind = 'max';
    } else if (this.trailingSilence >= resolvePauseThresholdMs(this.segMs)) {
      cutKind = 'pause';
    }

    return {
      isSpeech: false,
      startedSpeech: false,
      cutKind,
      trailingSilenceMs: this.trailingSilence,
      segSpeechMs: this.segMs,
      idleSilenceMs: this.idleSilence,
    };
  }
}

import {
  concatInt16Chunks,
  sliceSegmentForCut,
  VOICE_TARGET_SAMPLE_RATE,
  type VoiceVadCutKind,
} from './voice-vad-segmenter';

export const VOICE_MAX_TOTAL_MS = 120_000;
export const VOICE_IDLE_SILENCE_STOP_MS = 120_000;
export const VOICE_MIN_RECORD_MS = 250;
export const VOICE_AUTO_MIN_VOICED_MS = 250;
export const VOICE_FINAL_MIN_VOICED_MS = 100;
export const VOICE_FINAL_TAIL_MIN_MS = VOICE_FINAL_MIN_VOICED_MS;
export const VOICE_LEVEL_TICK_MS = 50;

export interface VoiceSegmentPayload {
  recordSessionId: number;
  segSeq: number;
  audioB64: string;
  durationMs: number;
  seq: number;
  isFinal: boolean;
}

export interface VoiceRecorderStartOptions {
  deviceId?: string;
  deviceLabel?: string;
}

export interface VoiceRecorderCallbacks {
  onLevel?: (level: number) => void;
  onElapsed?: (elapsedMs: number, remainingMs: number) => void;
  onSegment?: (seg: VoiceSegmentPayload) => void | Promise<void>;
  onEmptyAudio?: (reason: 'too_short' | 'silent') => void;
  onAutoStop?: (reason: 'max_duration' | 'silence_timeout') => void;
  onDeviceFallback?: (message: string) => void;
  onError?: (message: string) => void;
}

export interface TranscribeSegmentResult {
  ok: boolean;
  text: string;
  latencyMs: number;
  error?: string;
  executedOnDeviceId?: string;
  failoverUsed?: boolean;
  failoverFromDeviceId?: string;
}

const POLYPHASE_PHASES = 64;

function floatToInt16Sample(sample: number): number {
  const safe = Number.isFinite(sample) ? sample : 0;
  const clamped = Math.max(-1, Math.min(1, safe));
  return clamped < 0 ? Math.round(clamped * 0x8000) : Math.round(clamped * 0x7fff);
}

function buildPolyphaseSincBank(ratio: number): { halfTaps: number; phases: Float32Array[] } {
  const fc = Math.min(0.45, 0.45 / ratio);
  const halfTaps = Math.max(8, Math.min(24, Math.ceil(4 * Math.max(1, ratio))));
  const tapCount = halfTaps * 2 + 1;
  const halfSpan = halfTaps + 0.5;
  const phases: Float32Array[] = new Array(POLYPHASE_PHASES);
  for (let p = 0; p < POLYPHASE_PHASES; p += 1) {
    const frac = p / POLYPHASE_PHASES;
    const coeffs = new Float32Array(tapCount);
    let sum = 0;
    for (let j = 0; j < tapCount; j += 1) {
      const x = j - halfTaps - frac;
      const arg = 2 * Math.PI * fc * x;
      const sinc = Math.abs(arg) < 1e-12 ? 1 : Math.sin(arg) / arg;
      const win = 0.54 + 0.46 * Math.cos((Math.PI * x) / halfSpan);
      const w = sinc * win;
      coeffs[j] = w;
      sum += w;
    }
    if (sum > 0) {
      for (let j = 0; j < tapCount; j += 1) coeffs[j] /= sum;
    }
    phases[p] = coeffs;
  }
  return { halfTaps, phases };
}

/**
 * BF-694 V-2: Stateful 64-phase polyphase Hamming-sinc anti-aliasing resampler.
 * Eliminates 8-24kHz stopband aliasing and 47Hz per-block sample-drop clicks across arbitrary block sizes.
 */
export class StreamingPcm16Resampler {
  private readonly targetSampleRate: number;
  private lastSrcRate = 0;
  private ratio = 1;
  private halfTaps = 0;
  private phases: Float32Array[] | null = null;
  private buf = new Float32Array(0);
  private pos = 0;
  private hasInput = false;

  constructor(targetSampleRate = VOICE_TARGET_SAMPLE_RATE) {
    this.targetSampleRate = Number.isFinite(targetSampleRate) && targetSampleRate > 0 ? targetSampleRate : VOICE_TARGET_SAMPLE_RATE;
  }

  reset(): void {
    this.lastSrcRate = 0;
    this.ratio = 1;
    this.halfTaps = 0;
    this.phases = null;
    this.buf = new Float32Array(0);
    this.pos = 0;
    this.hasInput = false;
  }

  private configure(srcRate: number): void {
    this.reset();
    this.lastSrcRate = srcRate;
    this.ratio = srcRate / this.targetSampleRate;
    const bank = buildPolyphaseSincBank(this.ratio);
    this.halfTaps = bank.halfTaps;
    this.phases = bank.phases;
    this.buf = new Float32Array(this.halfTaps);
    this.pos = this.halfTaps;
  }

  private runPolyphase(): Int16Array {
    const phases = this.phases;
    if (!phases || this.buf.length === 0) return new Int16Array(0);
    const halfTaps = this.halfTaps;
    const tapCount = halfTaps * 2 + 1;
    const maxOut = Math.max(0, Math.ceil((this.buf.length - halfTaps - 1 - this.pos) / this.ratio) + 1);
    const out = new Int16Array(maxOut);
    let outIdx = 0;
    while (Math.floor(this.pos) + halfTaps + 1 < this.buf.length) {
      let baseIdx = Math.floor(this.pos);
      const frac = this.pos - baseIdx;
      let p = frac < 1e-6 ? 0 : Math.round(frac * POLYPHASE_PHASES);
      if (p === POLYPHASE_PHASES) {
        p = 0;
        baseIdx += 1;
      }
      const coeffs = phases[p]!;
      const start = baseIdx - halfTaps;
      let acc = 0;
      for (let j = 0; j < tapCount; j += 1) acc += this.buf[start + j]! * coeffs[j]!;
      out[outIdx] = floatToInt16Sample(acc);
      outIdx += 1;
      this.pos += this.ratio;
    }
    const drop = Math.max(0, Math.floor(this.pos) - halfTaps);
    if (drop > 0) {
      this.buf = this.buf.subarray(drop).slice();
      this.pos -= drop;
    }
    return outIdx === out.length ? out : out.subarray(0, outIdx);
  }

  pushFloat32(input: Float32Array, inputSampleRate: number): Int16Array {
    if (input.length === 0) return new Int16Array(0);
    const srcRate = Number.isFinite(inputSampleRate) && inputSampleRate > 0 ? inputSampleRate : this.targetSampleRate;
    if (Math.abs(srcRate - this.targetSampleRate) < 1e-6) {
      if (this.lastSrcRate !== 0 && Math.abs(this.lastSrcRate - srcRate) >= 1e-6) this.reset();
      this.lastSrcRate = srcRate;
      const out = new Int16Array(input.length);
      for (let i = 0; i < input.length; i += 1) out[i] = floatToInt16Sample(input[i]!);
      return out;
    }
    if (Math.abs(this.lastSrcRate - srcRate) >= 1e-6 || !this.phases) this.configure(srcRate);
    const prevLen = this.buf.length;
    const next = new Float32Array(prevLen + input.length);
    next.set(this.buf, 0);
    for (let i = 0; i < input.length; i += 1) {
      const v = input[i]!;
      next[prevLen + i] = Number.isFinite(v) ? v : 0;
    }
    this.buf = next;
    this.hasInput = true;
    return this.runPolyphase();
  }

  flush(): Int16Array {
    if (!this.hasInput || !this.phases) {
      this.reset();
      return new Int16Array(0);
    }
    const pad = this.halfTaps + 1;
    const padded = new Float32Array(this.buf.length + pad);
    padded.set(this.buf, 0);
    this.buf = padded;
    const tail = this.runPolyphase();
    this.reset();
    return tail;
  }
}

export function downsampleFloat32ToInt16Pcm(
  input: Float32Array,
  inputSampleRate: number,
  targetSampleRate = VOICE_TARGET_SAMPLE_RATE,
): Int16Array {
  if (input.length === 0) return new Int16Array(0);
  const resampler = new StreamingPcm16Resampler(targetSampleRate);
  const main = resampler.pushFloat32(input, inputSampleRate);
  const tail = resampler.flush();
  if (tail.length === 0) return main;
  if (main.length === 0) return tail;
  const merged = new Int16Array(main.length + tail.length);
  merged.set(main, 0);
  merged.set(tail, main.length);
  return merged;
}

export function int16ToPcm16leBase64(samples: Int16Array): string {
  if (samples.length === 0) return '';
  const bytes = new Uint8Array(samples.length * 2);
  const view = new DataView(bytes.buffer);
  for (let i = 0; i < samples.length; i += 1) {
    view.setInt16(i * 2, samples[i]!, true);
  }
  const chunkSize = 0x8000;
  const parts: string[] = [];
  for (let i = 0; i < bytes.length; i += chunkSize) {
    parts.push(String.fromCharCode(...bytes.subarray(i, i + chunkSize)));
  }
  return typeof btoa === 'function' ? btoa(parts.join('')) : '';
}

export function pcm16leBase64ToInt16(base64: string): Int16Array {
  const clean = base64.trim();
  if (!clean || typeof atob !== 'function') return new Int16Array(0);
  const bin = atob(clean);
  const bytes = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i += 1) bytes[i] = bin.charCodeAt(i);
  const count = Math.floor(bytes.byteLength / 2);
  const out = new Int16Array(count);
  const view = new DataView(bytes.buffer, bytes.byteOffset, count * 2);
  for (let i = 0; i < count; i += 1) out[i] = view.getInt16(i * 2, true);
  return out;
}

export function computeInt16Peak(pcm16: Int16Array): number {
  let framePeak = 0;
  for (let i = 0; i < pcm16.length; i += 1) {
    const abs = Math.abs(pcm16[i]!);
    if (abs > framePeak) framePeak = abs;
  }
  return framePeak;
}

export function computeInt16Rms(pcm16: Int16Array): number {
  if (pcm16.length === 0) return 0;
  let sumSq = 0;
  for (let i = 0; i < pcm16.length; i += 1) {
    const norm = pcm16[i]! / 0x8000;
    sumSq += norm * norm;
  }
  return Math.sqrt(sumSq / pcm16.length);
}

export function trimInt16ChunksToTail(
  chunks: Int16Array[],
  totalSamples: number,
  maxSamples: number,
): number {
  if (totalSamples <= maxSamples) return totalSamples;
  let remaining = totalSamples;
  let toDrop = totalSamples - maxSamples;
  while (toDrop > 0 && chunks.length > 0) {
    const head = chunks[0]!;
    if (head.length <= toDrop) {
      chunks.shift();
      remaining -= head.length;
      toDrop -= head.length;
    } else {
      chunks[0] = head.subarray(toDrop);
      remaining -= toDrop;
      toDrop = 0;
    }
  }
  return remaining;
}

export interface EncodedVoiceCut {
  nextCarry: Int16Array;
  nextPrerollLimit: number;
  durationMs: number;
  audioB64: string;
  tooShort: boolean;
}

export function encodeVoiceSegmentCut(
  capturedChunks: readonly Int16Array[],
  sampleCount: number,
  kind: VoiceVadCutKind | 'final',
  trailingSilenceMs: number,
  minRecordMs = VOICE_MIN_RECORD_MS,
): EncodedVoiceCut {
  const allSamples = concatInt16Chunks(capturedChunks, sampleCount);
  const { sendSamples, nextCarry, nextPrerollLimit } = sliceSegmentForCut(
    allSamples,
    kind,
    trailingSilenceMs,
    VOICE_TARGET_SAMPLE_RATE,
  );
  const durationMs = Math.round((sendSamples.length / VOICE_TARGET_SAMPLE_RATE) * 1000);
  const minSamples = Math.round((minRecordMs / 1000) * VOICE_TARGET_SAMPLE_RATE);
  if (sendSamples.length < minSamples || durationMs < minRecordMs) {
    return { nextCarry, nextPrerollLimit, durationMs, audioB64: '', tooShort: true };
  }
  return {
    nextCarry,
    nextPrerollLimit,
    durationMs,
    audioB64: int16ToPcm16leBase64(sendSamples),
    tooShort: false,
  };
}

export interface RawTranscribeRpcResponse {
  ok?: boolean;
  text?: string;
  latency_ms?: number;
  error?: string;
  message?: string;
  executed_on_device_id?: string;
  failover_used?: boolean;
  failover_from_device_id?: string;
}

export function normalizeTranscribeResponse(res: RawTranscribeRpcResponse): TranscribeSegmentResult {
  const errMsg =
    typeof res.error === 'string' && res.error.trim()
      ? res.error.trim()
      : typeof res.message === 'string' && res.message.trim()
        ? res.message.trim()
        : '';
  const executedOnDeviceId =
    typeof res.executed_on_device_id === 'string' && res.executed_on_device_id.trim()
      ? res.executed_on_device_id.trim()
      : undefined;
  const failoverFromDeviceId =
    typeof res.failover_from_device_id === 'string' && res.failover_from_device_id.trim()
      ? res.failover_from_device_id.trim()
      : undefined;
  return {
    ok: res.ok !== false,
    text: typeof res.text === 'string' ? res.text.trim() : '',
    latencyMs: Number(res.latency_ms ?? 0),
    ...(errMsg ? { error: errMsg } : {}),
    ...(executedOnDeviceId ? { executedOnDeviceId } : {}),
    ...(res.failover_used === true ? { failoverUsed: true } : {}),
    ...(failoverFromDeviceId ? { failoverFromDeviceId } : {}),
  };
}

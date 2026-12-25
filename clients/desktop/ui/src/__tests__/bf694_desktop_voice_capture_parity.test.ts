import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  BASE_AUDIO_CONSTRAINTS, createVoiceAudioContext, hasVoiceAudioContext, openMicStreamWithFallback,
} from '../lib/voice-input-devices';
import { computeInt16Rms, downsampleFloat32ToInt16Pcm, StreamingPcm16Resampler } from '../lib/voice-vad-pcm';
import { VoiceRecorderController } from '../lib/voice-recorder';

function makeSine(sampleRate: number, freqHz: number, length: number, amp = 0.7, phaseOffset = 0): Float32Array {
  const out = new Float32Array(length);
  const w = (2 * Math.PI * freqHz) / sampleRate;
  for (let i = 0; i < length; i += 1) out[i] = Math.sin(w * i + phaseOffset) * amp;
  return out;
}

function concatInt16(chunks: readonly Int16Array[]): Int16Array {
  const total = chunks.reduce((s, c) => s + c.length, 0);
  const out = new Int16Array(total);
  let off = 0;
  for (const c of chunks) {
    out.set(c, off);
    off += c.length;
  }
  return out;
}

/** Fit A*cos(w*n) + B*sin(w*n) by least squares on steady-state region and return SNR in dB. */
function measureSineSnrDb(pcm: Int16Array, sampleRate: number, freqHz: number, trim = 64): number {
  const start = trim;
  const end = pcm.length - trim;
  const w = (2 * Math.PI * freqHz) / sampleRate;
  let cc = 0; let ss = 0; let cs = 0; let yc = 0; let ys = 0;
  for (let n = start; n < end; n += 1) {
    const y = pcm[n]! / 0x8000;
    const c = Math.cos(w * n);
    const s = Math.sin(w * n);
    cc += c * c; ss += s * s; cs += c * s; yc += y * c; ys += y * s;
  }
  const det = cc * ss - cs * cs;
  const a = (ss * yc - cs * ys) / det;
  const b = (cc * ys - cs * yc) / det;
  let sigPow = 0;
  let errPow = 0;
  for (let n = start; n < end; n += 1) {
    const y = pcm[n]! / 0x8000;
    const ref = a * Math.cos(w * n) + b * Math.sin(w * n);
    const err = y - ref;
    sigPow += ref * ref;
    errPow += err * err;
  }
  return errPow <= 1e-18 ? 120 : 10 * Math.log10(sigPow / errPow);
}

describe('BF-694: 1:1 Yiwei_C desktop voice capture parity (0 WebRTC double-DSP + 64-phase polyphase Sinc)', () => {
  afterEach(() => {
    vi.restoreAllMocks();
  });

  it('V-1: BASE_AUDIO_CONSTRAINTS disables WebRTC DSP, openDefaultMicStream degrades 3-tier, and createVoiceAudioContext prefers 16kHz', async () => {
    expect(BASE_AUDIO_CONSTRAINTS).toEqual({
      channelCount: 1,
      sampleRate: 16_000,
      echoCancellation: false,
      noiseSuppression: false,
      autoGainControl: false,
    });

    const origAudioCtx = window.AudioContext;
    const ctorCalls: unknown[][] = [];
    try {
      // 1) Prefers { sampleRate: 16_000 }
      Object.defineProperty(window, 'AudioContext', {
        configurable: true,
        value: class MockAudioCtx {
          sampleRate: number;
          constructor(opts?: AudioContextOptions) {
            ctorCalls.push(opts ? [opts] : []);
            this.sampleRate = opts?.sampleRate ?? 48_000;
          }
        },
      });
      expect(hasVoiceAudioContext()).toBe(true);
      const ctx16 = createVoiceAudioContext(16_000);
      expect(ctx16?.sampleRate).toBe(16_000);
      expect(ctorCalls).toEqual([[{ sampleRate: 16_000 }]]);

      // 2) Falls back to parameterless AudioContext when { sampleRate } throws
      ctorCalls.length = 0;
      Object.defineProperty(window, 'AudioContext', {
        configurable: true,
        value: class RejectRateAudioCtx {
          sampleRate = 48_000;
          constructor(opts?: AudioContextOptions) {
            ctorCalls.push(opts ? [opts] : []);
            if (opts?.sampleRate) throw new Error('unsupported_rate');
          }
        },
      });
      const ctxFb = createVoiceAudioContext(16_000);
      expect(ctxFb?.sampleRate).toBe(48_000);
      expect(ctorCalls).toEqual([[{ sampleRate: 16_000 }], []]);

      // 3) Missing AudioContext fails BEFORE opening mic (NO_AUDIO_CTX guard)
      Object.defineProperty(window, 'AudioContext', { configurable: true, value: undefined });
      expect(hasVoiceAudioContext()).toBe(false);
      expect(createVoiceAudioContext(16_000)).toBeNull();
      const gumSpy = vi.fn();
      const origMedia = navigator.mediaDevices;
      Object.defineProperty(navigator, 'mediaDevices', {
        configurable: true,
        value: { getUserMedia: gumSpy },
      });
      try {
        const rec = new VoiceRecorderController({});
        await expect(rec.start()).rejects.toThrow();
        expect(gumSpy).not.toHaveBeenCalled();

        // 4) openDefaultMicStream 3-tier fallback on OverconstrainedError
        const overErr = Object.assign(new Error('overconstrained'), { name: 'OverconstrainedError' });
        const attempts: unknown[] = [];
        gumSpy.mockImplementation(async (c: MediaStreamConstraints) => {
          attempts.push(c.audio);
          if (attempts.length < 3) throw overErr;
          const track = { stop: vi.fn(), getSettings: () => ({ deviceId: 'sys-def' }) };
          return { getTracks: () => [track], getAudioTracks: () => [track] };
        });
        const res = await openMicStreamWithFallback({ deviceId: '' });
        expect(res.actualDeviceId).toBe('sys-def');
        expect(attempts).toEqual([
          BASE_AUDIO_CONSTRAINTS,
          { echoCancellation: false, noiseSuppression: false, autoGainControl: false },
          true,
        ]);
      } finally {
        Object.defineProperty(navigator, 'mediaDevices', { configurable: true, value: origMedia });
      }
    } finally {
      Object.defineProperty(window, 'AudioContext', { configurable: true, value: origAudioCtx });
    }
  });

  it('V-2 (48kHz->16kHz): attenuates 12kHz stopband >=35dB, preserves zero-click continuity across 48x1024 blocks & exact 16384 flush', () => {
    // 1) 12kHz alias tone at 48kHz (maps to 4kHz without LPF) must attenuate >= 35dB
    const tone12k = makeSine(48_000, 12_000, 4800, 0.8);
    const inRms = Math.sqrt(tone12k.reduce((s, v) => s + v * v, 0) / tone12k.length);
    const out12k = downsampleFloat32ToInt16Pcm(tone12k, 48_000, 16_000);
    const steady = out12k.subarray(32, out12k.length - 32);
    const outRms = computeInt16Rms(steady);
    const attenDb = outRms <= 1e-9 ? 120 : 20 * Math.log10(inRms / outRms);
    expect(attenDb).toBeGreaterThanOrEqual(35);

    // 2) 48 blocks x 1024 samples = 49,152 samples (1.024s) of 1kHz sine -> causal delay <= 16, flush => ~16,384, 0 clicks
    const full1k = makeSine(48_000, 1_000, 48 * 1024, 0.7);
    const resampler = new StreamingPcm16Resampler(16_000);
    const streamedChunks: Int16Array[] = [];
    for (let b = 0; b < 48; b += 1) {
      streamedChunks.push(resampler.pushFloat32(full1k.subarray(b * 1024, (b + 1) * 1024), 48_000));
    }
    const streamedLen = streamedChunks.reduce((s, c) => s + c.length, 0);
    expect(16_384 - streamedLen).toBeGreaterThanOrEqual(0);
    expect(16_384 - streamedLen).toBeLessThanOrEqual(16);

    const flushed = resampler.flush();
    const totalPcm = concatInt16([...streamedChunks, flushed]);
    expect(Math.abs(totalPcm.length - 16_384)).toBeLessThanOrEqual(2);
    expect(measureSineSnrDb(totalPcm, 16_000, 1_000)).toBeGreaterThanOrEqual(45);

    // Zero block-boundary spikes: max first-difference in steady state matches analytical 2*pi*1000/16000 * 0.7 * 32768 (~9000)
    const analyticalMaxDiff = Math.ceil(2 * Math.sin((Math.PI * 1_000) / 16_000) * 0.7 * 32768 * 1.15);
    let maxDiff = 0;
    for (let i = 32; i < totalPcm.length - 32; i += 1) {
      const d = Math.abs(totalPcm[i]! - totalPcm[i - 1]!);
      if (d > maxDiff) maxDiff = d;
    }
    expect(maxDiff).toBeLessThanOrEqual(analyticalMaxDiff);
  });

  it('V-2 (44.1kHz->16kHz & 8kHz->16kHz): non-integer 4kHz SNR >=40dB with block continuity & 8kHz upsample >=35dB SNR', () => {
    // 1) 44.1kHz -> 16kHz non-integer ratio at 4kHz across 1024-sample blocks
    const n44 = 44 * 1024;
    const sine4k = makeSine(44_100, 4_000, n44, 0.7);
    const rs44 = new StreamingPcm16Resampler(16_000);
    const parts44: Int16Array[] = [];
    for (let off = 0; off < n44; off += 1024) {
      parts44.push(rs44.pushFloat32(sine4k.subarray(off, off + 1024), 44_100));
    }
    parts44.push(rs44.flush());
    const pcm44 = concatInt16(parts44);
    expect(Math.abs(pcm44.length - Math.round((n44 * 16_000) / 44_100))).toBeLessThanOrEqual(2);
    expect(measureSineSnrDb(pcm44, 16_000, 4_000)).toBeGreaterThanOrEqual(40);

    // 2) 8kHz -> 16kHz upsample (Bluetooth HFP) at 1kHz -> >=35dB SNR, no Nyquist overshoot
    const n8 = 8 * 512;
    const sine1k8 = makeSine(8_000, 1_000, n8, 0.7);
    const rs8 = new StreamingPcm16Resampler(16_000);
    const parts8: Int16Array[] = [];
    for (let off = 0; off < n8; off += 512) {
      parts8.push(rs8.pushFloat32(sine1k8.subarray(off, off + 512), 8_000));
    }
    parts8.push(rs8.flush());
    const pcm8 = concatInt16(parts8);
    expect(Math.abs(pcm8.length - n8 * 2)).toBeLessThanOrEqual(2);
    expect(measureSineSnrDb(pcm8, 16_000, 1_000)).toBeGreaterThanOrEqual(35);
  });

  it('V-2 guards: invalid/<=0/NaN sample rates, non-finite samples & dynamic 48kHz->44.1kHz switch stay finite without throwing', () => {
    const rs = new StreamingPcm16Resampler(16_000);
    const dirty = new Float32Array([0, Number.NaN, Number.POSITIVE_INFINITY, Number.NEGATIVE_INFINITY, 0.5, -0.5]);

    for (const badRate of [0, -48_000, Number.NaN, Number.POSITIVE_INFINITY]) {
      const out = rs.pushFloat32(dirty, badRate);
      expect(out.length).toBe(dirty.length);
      expect(out[1]).toBe(0);
      expect(out[2]).toBe(0);
      expect(out[3]).toBe(0);
    }

    // Dynamic mid-stream switch 48kHz -> 44.1kHz resets filter cleanly without NaN/throw
    const out48 = rs.pushFloat32(makeSine(48_000, 1_000, 1024, 0.5), 48_000);
    expect(out48.length).toBeGreaterThan(300);
    const out44 = rs.pushFloat32(makeSine(44_100, 1_000, 1024, 0.5), 44_100);
    expect(out44.length).toBeGreaterThan(300);
    const tail = rs.flush();
    for (const arr of [out48, out44, tail]) {
      for (let i = 0; i < arr.length; i += 1) {
        expect(Number.isFinite(arr[i]!)).toBe(true);
      }
    }
  });
});

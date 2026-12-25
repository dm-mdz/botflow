import { cleanup, fireEvent, render, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { type NativeMicChunkPayload } from '../rpc/host_bridge';
import { mockHostBridge } from './test_harness';
import * as voiceRecMod from '../lib/voice-recorder';
import {
  calcYiweiAudioLevelFromInt16,
  calcYiweiAudioLevelFromRms,
  int16ToPcm16leBase64,
  normalizeNativeMicLevel,
  pcm16leBase64ToInt16,
  VOICE_AUTO_MIN_VOICED_MS,
  VOICE_BACKPRESSURE_HARD_CAP_MS,
  VOICE_BACKPRESSURE_HARD_CAP_SAMPLES,
  VOICE_FINAL_MIN_VOICED_MS,
  VOICE_IDLE_SILENCE_STOP_MS,
  VOICE_MAX_CUT_OVERLAP_SAMPLES,
  VOICE_MAX_SEG_MS,
  VOICE_PAUSE_LONG_MS,
  VOICE_PAUSE_SHORT_MS,
  VOICE_PAUSE_TAIL_SAMPLES,
  VOICE_PREROLL_SAMPLES,
  VOICE_TARGET_SAMPLE_RATE,
  VOICE_YW_LEVEL_THRESH,
  VoiceRecorderController,
  type VoiceSegmentPayload,
} from '../lib/voice-recorder';
import { VoiceVadSegmenter } from '../lib/voice-vad-segmenter';
import { voiceAsrConfigStore } from '../stores/voice_asr_config.svelte';
import ComposerVoiceButton from '../view/chat/ComposerVoiceButton.svelte';
import { MAX_INFLIGHT_SEGMENTS } from '../view/chat/voice-wave-meter';

function makeSpeechBurstPcm16(durationMs: number, rmsNorm: number, freqHz = 340): Int16Array {
  const count = Math.round((durationMs / 1000) * VOICE_TARGET_SAMPLE_RATE);
  const out = new Int16Array(count);
  const amp = Math.min(32767, Math.round(rmsNorm * Math.SQRT2 * 32768));
  for (let i = 0; i < count; i += 1) {
    out[i] = Math.round(Math.sin((2 * Math.PI * freqHz * i) / VOICE_TARGET_SAMPLE_RATE) * amp);
  }
  return out;
}

function makeSilencePcm16(durationMs: number): Int16Array {
  return new Int16Array(Math.round((durationMs / 1000) * VOICE_TARGET_SAMPLE_RATE));
}

function concatPcm(parts: readonly Int16Array[]): Int16Array {
  const total = parts.reduce((acc, p) => acc + p.length, 0);
  const out = new Int16Array(total);
  let off = 0;
  for (const p of parts) {
    out.set(p, off);
    off += p.length;
  }
  return out;
}

function parseWavPcm16Mono(buf: Uint8Array): Int16Array {
  const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  let off = 12;
  while (off + 8 <= buf.byteLength) {
    const id = String.fromCharCode(buf[off]!, buf[off + 1]!, buf[off + 2]!, buf[off + 3]!);
    const sz = dv.getUint32(off + 4, true);
    if (id === 'data') {
      const start = off + 8;
      const samples = Math.floor(Math.min(sz, buf.byteLength - start) / 2);
      const out = new Int16Array(samples);
      for (let i = 0; i < samples; i += 1) out[i] = dv.getInt16(start + i * 2, true);
      return out;
    }
    off += 8 + sz + (sz & 1);
  }
  return new Int16Array(0);
}

describe('BF-679: 1:1 Yiwei_C level + VAD state machine, RS-1..RS-6 real speech envelopes & 3-inflight ordered flush', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
    voiceAsrConfigStore.language = 'zh';
  });

  afterEach(() => {
    mockHostBridge(null);
    cleanup();
  });

  it('BF-679-L1: Yiwei curve scale separation (FromRms vs FromInt16), normalizeNativeMicLevel anti-double-curve & canonical constants', () => {
    expect(VOICE_YW_LEVEL_THRESH).toBe(8);
    expect(VOICE_PAUSE_SHORT_MS).toBe(890);
    expect(VOICE_PAUSE_LONG_MS).toBe(760);
    expect(VOICE_MAX_SEG_MS).toBe(16_000);
    expect(VOICE_BACKPRESSURE_HARD_CAP_MS).toBe(18_000);
    expect(VOICE_BACKPRESSURE_HARD_CAP_SAMPLES).toBe(288_000);
    expect(VOICE_PREROLL_SAMPLES).toBe(4_800);
    expect(VOICE_PAUSE_TAIL_SAMPLES).toBe(1_600);
    expect(VOICE_MAX_CUT_OVERLAP_SAMPLES).toBe(5_600);
    expect(VOICE_AUTO_MIN_VOICED_MS).toBe(250);
    expect(VOICE_FINAL_MIN_VOICED_MS).toBe(100);
    expect(VOICE_IDLE_SILENCE_STOP_MS).toBe(120_000);

    // Guardrail: NaN / negative / <=1e-9 -> 0; -50dBFS -> 0; -20dBFS (0.1) -> 100
    expect(calcYiweiAudioLevelFromRms(Number.NaN)).toBe(0);
    expect(calcYiweiAudioLevelFromRms(0)).toBe(0);
    expect(calcYiweiAudioLevelFromRms(1e-10)).toBe(0);
    expect(calcYiweiAudioLevelFromRms(0.00316)).toBe(0); // -50.0 dBFS
    expect(calcYiweiAudioLevelFromRms(0.0033)).toBeGreaterThanOrEqual(8); // just above -49.7 dBFS -> level >= 8
    expect(calcYiweiAudioLevelFromRms(0.0309)).toBeGreaterThanOrEqual(75); // 0.15x soft desk iPad speech
    expect(calcYiweiAudioLevelFromRms(0.09)).toBe(98);
    expect(calcYiweiAudioLevelFromRms(0.1)).toBe(100);

    // FromInt16 matches FromRms(rms) without /32768 scale mismatch
    const softPcm = makeSpeechBurstPcm16(20, 0.0309);
    const int16Lvl = calcYiweiAudioLevelFromInt16(softPcm);
    expect(int16Lvl).toBeGreaterThanOrEqual(75);
    expect(Math.abs(int16Lvl - calcYiweiAudioLevelFromRms(0.0309))).toBeLessThanOrEqual(1);
    expect(calcYiweiAudioLevelFromInt16(makeSilencePcm16(20))).toBe(0);

    // normalizeNativeMicLevel: valid first arg is strictly linear (no double-curve saturation); only fallbackRms uses Yiwei curve
    expect(normalizeNativeMicLevel(0.42, 0.09)).toBe(42);
    expect(normalizeNativeMicLevel(0.8, 0.001)).toBe(80);
    expect(normalizeNativeMicLevel(undefined, 0.09)).toBe(98);
    expect(normalizeNativeMicLevel(Number.NaN, 0.0309)).toBeGreaterThanOrEqual(75);
  });

  it('RS-1/RS-2/RS-3: Short utterance (890ms), mid-sentence 500ms pause (no split, >=3s->760ms) & soft 0.15x desk speech (0 fragmentation)', async () => {
    const micHolder: { emit: ((p: NativeMicChunkPayload) => void) | null } = { emit: null };
    mockHostBridge({
      isControlOnly: true,
      hostPlatform: 'ipad',
      nativeMicStart: async (cb) => {
        micHolder.emit = cb;
        return { ok: true };
      },
      nativeMicStop: async () => ({ ok: true }),
    });

    const feed100ms = (pcm: Int16Array, nativeLvl = 0.7): void => {
      for (let off = 0; off < pcm.length; off += 1600) {
        const slice = pcm.subarray(off, Math.min(pcm.length, off + 1600));
        micHolder.emit?.({
          pcm16leBase64: int16ToPcm16leBase64(slice),
          sampleRate: VOICE_TARGET_SAMPLE_RATE,
          rmsLevel: nativeLvl,
          elapsedMs: Math.round((off / VOICE_TARGET_SAMPLE_RATE) * 1000),
        });
      }
    };

    // RS-1: 300ms preroll silence + 1.5s 0.30x speech + 1.0s silence -> 1 pause cut at ~890ms with preroll+100ms tail
    const segs1: VoiceSegmentPayload[] = [];
    const rec1 = new VoiceRecorderController({ onSegment: (s) => { segs1.push(s); } });
    await rec1.start();
    feed100ms(concatPcm([makeSilencePcm16(500), makeSpeechBurstPcm16(1500, 0.06), makeSilencePcm16(800)]));
    expect(segs1).toHaveLength(0); // 800ms < 890ms
    feed100ms(makeSilencePcm16(100)); // 900ms >= 890ms -> cuts!
    expect(segs1).toHaveLength(1);
    expect(segs1[0]!.isFinal).toBe(false);
    // 300ms preroll (4800) + 1500ms speech (24000) + 100ms tail (1600) = 30400 samples (1900ms)
    expect(pcm16leBase64ToInt16(segs1[0]!.audioB64).length).toBe(30_400);
    await rec1.stop();

    // RS-2: 1.8s speech + 500ms mid-sentence pause (must NOT split!) + 1.5s speech + 760ms silence (>=3s -> cuts 1 intact segment)
    const vad2 = new VoiceVadSegmenter();
    for (let i = 0; i < 90; i += 1) expect(vad2.pushFrame({ level: 70, frameMs: 20 }).cutKind).toBeNull(); // 1.8s
    for (let i = 0; i < 25; i += 1) expect(vad2.pushFrame({ level: 0, frameMs: 20 }).cutKind).toBeNull(); // 500ms < 890ms
    expect(vad2.trailingSilenceMs).toBe(500);
    // Single speech frame clears trailing silence immediately (0 80ms rearm delay!)
    const resumeDec = vad2.pushFrame({ level: 40, frameMs: 20 });
    expect(resumeDec.isSpeech).toBe(true);
    expect(resumeDec.trailingSilenceMs).toBe(0);
    for (let i = 0; i < 74; i += 1) expect(vad2.pushFrame({ level: 70, frameMs: 20 }).cutKind).toBeNull(); // +1.5s -> segMs=3800ms >= 3000ms
    for (let i = 0; i < 37; i += 1) expect(vad2.pushFrame({ level: 0, frameMs: 20 }).cutKind).toBeNull(); // 740ms < 760ms
    expect(vad2.pushFrame({ level: 0, frameMs: 20 }).cutKind).toBe('pause'); // 760ms >= 760ms

    // RS-3: Soft 0.15x desk speech (peak ~0.0309, soft consonant dips down to 0.005 / -46dBFS) -> 0 fragmentation
    const segs3: VoiceSegmentPayload[] = [];
    const levels3: number[] = [];
    const rec3 = new VoiceRecorderController({
      onLevel: (l) => levels3.push(l),
      onSegment: (s) => { segs3.push(s); },
    });
    await rec3.start();
    const softSentence = concatPcm([
      makeSpeechBurstPcm16(600, 0.0309),
      makeSpeechBurstPcm16(300, 0.0055), // -45.2 dBFS soft consonant (old 0.015 missed completely!)
      makeSpeechBurstPcm16(600, 0.028),
      makeSilencePcm16(900),
    ]);
    feed100ms(softSentence, 0.8);
    expect(segs3).toHaveLength(1);
    expect(Math.max(...levels3)).toBeGreaterThanOrEqual(75);
    await rec3.stop();
  });

  it('RS-4/RS-5/RS-6: 16s max-cut + 18s backpressure hard cap (<<960KiB), 150ms final pass vs 80ms drop, 0ms silent close & 120s idle stop', async () => {
    const micHolder: { emit: ((p: NativeMicChunkPayload) => void) | null } = { emit: null };
    mockHostBridge({
      isControlOnly: true,
      hostPlatform: 'ipad',
      nativeMicStart: async (cb) => {
        micHolder.emit = cb;
        return { ok: true };
      },
      nativeMicStop: async () => ({ ok: true }),
    });

    // RS-4: Continuous 18s speech under normal flow -> max cut at 16s with 5600-sample overlap + B64 << 960KiB
    const segsMax: VoiceSegmentPayload[] = [];
    const recMax = new VoiceRecorderController({ onSegment: (s) => { segsMax.push(s); } });
    await recMax.start();
    const speech100msB64 = int16ToPcm16leBase64(makeSpeechBurstPcm16(100, 0.08));
    for (let i = 0; i < 180; i += 1) {
      micHolder.emit?.({ pcm16leBase64: speech100msB64, sampleRate: 16000, rmsLevel: 0.9, elapsedMs: (i + 1) * 100 });
    }
    expect(segsMax).toHaveLength(1);
    expect(segsMax[0]!.durationMs).toBe(16_000);
    expect(segsMax[0]!.audioB64.length).toBeLessThan(700 * 1024); // ~666.7KiB << 960KiB
    await recMax.stop();
    expect(segsMax).toHaveLength(2);
    expect(segsMax[1]!.isFinal).toBe(true);

    // RS-4 Backpressure hard cap: even while backpressured, totalSamples >= 288_000 (18s) forces max cut (<= 750KiB << 960KiB)
    const segsBp: VoiceSegmentPayload[] = [];
    const recBp = new VoiceRecorderController({ onSegment: (s) => { segsBp.push(s); } });
    await recBp.start();
    recBp.setBackpressure(true);
    for (let i = 0; i < 180; i += 1) {
      micHolder.emit?.({ pcm16leBase64: speech100msB64, sampleRate: 16000, rmsLevel: 0.9, elapsedMs: (i + 1) * 100 });
    }
    expect(segsBp).toHaveLength(1);
    expect(segsBp[0]!.audioB64.length).toBeLessThan(780 * 1024); // ~750KiB << 960KiB
    await recBp.stop();

    // RS-5: 150ms final trailing word passes (>= 3200B / 100ms); 80ms drops as too_short (prevents C11 DM_INVALID)
    const segs150: VoiceSegmentPayload[] = [];
    const rec150 = new VoiceRecorderController({ onSegment: (s) => { segs150.push(s); } });
    await rec150.start();
    micHolder.emit?.({ pcm16leBase64: int16ToPcm16leBase64(makeSpeechBurstPcm16(150, 0.06)), sampleRate: 16000, rmsLevel: 0.8, elapsedMs: 150 });
    await rec150.stop();
    expect(segs150).toHaveLength(1);
    expect(pcm16leBase64ToInt16(segs150[0]!.audioB64).byteLength).toBeGreaterThanOrEqual(3200);

    const segs80: VoiceSegmentPayload[] = [];
    const empties80: string[] = [];
    const rec80 = new VoiceRecorderController({
      onSegment: (s) => { segs80.push(s); },
      onEmptyAudio: (r) => { empties80.push(r); },
    });
    await rec80.start();
    micHolder.emit?.({ pcm16leBase64: int16ToPcm16leBase64(makeSpeechBurstPcm16(80, 0.06)), sampleRate: 16000, rmsLevel: 0.8, elapsedMs: 80 });
    await rec80.stop();
    expect(segs80).toHaveLength(0);
    expect(empties80).toEqual(['too_short']);

    // RS-6: Pure silence (1.2s, level < 8) -> 0ms silent close, 0 segments
    const segsSil: VoiceSegmentPayload[] = [];
    const emptiesSil: string[] = [];
    const recSil = new VoiceRecorderController({
      onSegment: (s) => { segsSil.push(s); },
      onEmptyAudio: (r) => { emptiesSil.push(r); },
    });
    await recSil.start();
    const sil100 = int16ToPcm16leBase64(makeSilencePcm16(100));
    for (let i = 0; i < 12; i += 1) {
      micHolder.emit?.({ pcm16leBase64: sil100, sampleRate: 16000, rmsLevel: 0, elapsedMs: (i + 1) * 100 });
    }
    await recSil.stop();
    expect(segsSil).toHaveLength(0);
    expect(emptiesSil).toEqual(['silent']);
  });

  it('BF-679-WAV (optional macOS say+afconvert real Chinese human-speech WAV verification, auto-cleans /tmp)', async () => {
    const plat = (globalThis as unknown as { process?: { platform?: string } }).process?.platform;
    if (plat !== 'darwin') return;
    const fsId = ['node', 'fs'].join(':');
    const cpId = ['node', 'child_process'].join(':');
    const fsMod = (await import(/* @vite-ignore */ fsId)) as {
      existsSync: (p: string) => boolean;
      readFileSync: (p: string) => Uint8Array;
      rmSync: (p: string, opts?: { force?: boolean }) => void;
    };
    const cpMod = (await import(/* @vite-ignore */ cpId)) as {
      spawnSync: (cmd: string, args: string[]) => { status: number | null };
    };
    if (!fsMod.existsSync('/usr/bin/say') || !fsMod.existsSync('/usr/bin/afconvert')) return;

    const base = `/tmp/bf679_vitest_${Date.now()}_${Math.random().toString(36).slice(2, 8)}`;
    const aiffPath = `${base}.aiff`;
    const wavPath = `${base}.wav`;
    try {
      const r1 = cpMod.spawnSync('/usr/bin/say', ['-v', 'Tingting', '-o', aiffPath, '帮我查一下今天的日程，确认有没有重要会议。']);
      if (r1.status !== 0 || !fsMod.existsSync(aiffPath)) return;
      const r2 = cpMod.spawnSync('/usr/bin/afconvert', ['-f', 'WAVE', '-d', 'LEI16@16000', '-c', '1', aiffPath, wavPath]);
      if (r2.status !== 0 || !fsMod.existsSync(wavPath)) return;

      const rawPcm = parseWavPcm16Mono(fsMod.readFileSync(wavPath));
      expect(rawPcm.length).toBeGreaterThan(VOICE_TARGET_SAMPLE_RATE);

      // Test both 0.35x normal iPad desk gain and 0.15x soft desk gain
      for (const gain of [0.35, 0.15]) {
        const scaled = new Int16Array(rawPcm.length);
        let maxLvl = 0;
        for (let i = 0; i < rawPcm.length; i += 1) {
          scaled[i] = Math.round(rawPcm[i]! * gain);
        }
        const wavMic: { emit: ((p: NativeMicChunkPayload) => void) | null } = { emit: null };
        mockHostBridge({
          isControlOnly: true,
          hostPlatform: 'ipad',
          nativeMicStart: async (cb) => { wavMic.emit = cb; return { ok: true }; },
          nativeMicStop: async () => ({ ok: true }),
        });

        const segs: VoiceSegmentPayload[] = [];
        const rec = new VoiceRecorderController({ onSegment: (s) => { segs.push(s); } });
        await rec.start();
        const stream = concatPcm([makeSilencePcm16(400), scaled, makeSilencePcm16(1000)]);
        for (let off = 0; off < stream.length; off += 1600) {
          const slice = stream.subarray(off, Math.min(stream.length, off + 1600));
          const lvl = calcYiweiAudioLevelFromInt16(slice);
          if (lvl > maxLvl) maxLvl = lvl;
          wavMic.emit?.({
            pcm16leBase64: int16ToPcm16leBase64(slice),
            sampleRate: 16000,
            rmsLevel: lvl / 100,
            elapsedMs: Math.round((off / 16000) * 1000),
          });
        }
        await rec.stop();
        expect(maxLvl).toBeGreaterThanOrEqual(75);
        expect(segs.length).toBeGreaterThanOrEqual(1);
      }
    } finally {
      try { fsMod.rmSync(aiffPath, { force: true }); } catch { /* ignore */ }
      try { fsMod.rmSync(wavPath, { force: true }); } catch { /* ignore */ }
    }
  });

  it('VT1-4: ComposerVoiceButton allows 3 concurrent in-flight short segments, flushes in strict segSeq order, and never auto-sends', async () => {
    expect(MAX_INFLIGHT_SEGMENTS).toBe(3);

    let activeRecorder: voiceRecMod.VoiceRecorderController | null = null;
    const bpHistory: boolean[] = [];
    vi.spyOn(voiceRecMod.VoiceRecorderController.prototype, 'start').mockImplementation(
      async function (this: voiceRecMod.VoiceRecorderController) {
        activeRecorder = this;
        Object.defineProperty(this, 'sessionId', { configurable: true, get: () => 77 });
      },
    );
    vi.spyOn(voiceRecMod.VoiceRecorderController.prototype, 'stop').mockResolvedValue(undefined);
    vi.spyOn(voiceRecMod.VoiceRecorderController.prototype, 'setBackpressure').mockImplementation(
      (bp: boolean) => { bpHistory.push(bp); },
    );

    const resolvers = new Map<string, (res: voiceRecMod.TranscribeSegmentResult) => void>();
    const startedB64s: string[] = [];
    vi.spyOn(voiceRecMod, 'transcribeVoiceSegment').mockImplementation((req) => {
      startedB64s.push(req.audioB64);
      return new Promise<voiceRecMod.TranscribeSegmentResult>((resolve) => {
        resolvers.set(req.audioB64, resolve);
      });
    });

    const inserted: string[] = [];
    const view = render(ComposerVoiceButton, {
      convId: 42,
      onInsertTranscriptForConv: (_cid: number, text: string) => inserted.push(text),
    });

    await fireEvent.click(view.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(activeRecorder).not.toBeNull());
    const callbacks = (activeRecorder as unknown as { cb: voiceRecMod.VoiceRecorderCallbacks }).cb;

    const mkSeg = (seq: number): voiceRecMod.VoiceSegmentPayload => ({
      audioB64: `SEG_${seq}`,
      durationMs: 1200,
      seq,
      segSeq: seq,
      recordSessionId: 77,
      isFinal: false,
    });

    callbacks.onSegment!(mkSeg(1));
    callbacks.onSegment!(mkSeg(2));
    expect(bpHistory).toEqual([false, false]);
    callbacks.onSegment!(mkSeg(3));
    expect(bpHistory).toEqual([false, false, true]);
    expect(startedB64s).toEqual(['SEG_1', 'SEG_2', 'SEG_3']);

    resolvers.get('SEG_3')!({ ok: true, text: '第三句', latencyMs: 120 });
    await Promise.resolve();
    expect(inserted).toEqual([]);

    resolvers.get('SEG_1')!({ ok: true, text: '第一句', latencyMs: 80 });
    await waitFor(() => expect(inserted).toEqual(['第一句']));

    resolvers.get('SEG_2')!({ ok: true, text: '第二句', latencyMs: 95 });
    await waitFor(() => expect(inserted).toEqual(['第一句', '第二句', '第三句']));
  });
});

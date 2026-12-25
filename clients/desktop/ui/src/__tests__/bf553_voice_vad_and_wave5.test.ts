import { render, screen } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';

async function readUiText(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}
import {
  resolvePauseThresholdMs,
  sliceSegmentForCut,
  VOICE_MAX_CUT_OVERLAP_SAMPLES,
  VOICE_MAX_SEG_MS,
  VOICE_PAUSE_LONG_MS,
  VOICE_PAUSE_SHORT_MS,
  VOICE_PAUSE_TAIL_SAMPLES,
  VOICE_PREROLL_SAMPLES,
  VOICE_SEG_LONG_MS,
  VOICE_TARGET_SAMPLE_RATE,
  VOICE_YW_LEVEL_THRESH,
  VoiceVadSegmenter,
} from '../lib/voice-vad-segmenter';
import VoiceWaveBars from '../view/chat/VoiceWaveBars.svelte';
import { IDLE_BARS } from '../view/chat/voice-wave-meter';

describe('BF-553 + BF-679: 1:1 Yiwei two-tier VAD (890/760ms) + 16s direct 5600-sample overlap + 5 rounded-cap bars + 20px glow', () => {
  it('TC-W4-553-L1-01: 1:1 Yiwei pause thresholds (890/760ms) & 16s direct 5600-sample overlap', () => {
    expect(VOICE_YW_LEVEL_THRESH).toBe(8);
    expect(VOICE_SEG_LONG_MS).toBe(3_000);
    expect(VOICE_MAX_SEG_MS).toBe(16_000);
    expect(VOICE_PAUSE_SHORT_MS).toBe(890);
    expect(VOICE_PAUSE_LONG_MS).toBe(760);
    expect(VOICE_PREROLL_SAMPLES).toBe(4_800);
    expect(VOICE_PAUSE_TAIL_SAMPLES).toBe(1_600);
    expect(VOICE_MAX_CUT_OVERLAP_SAMPLES).toBe(5_600);
    expect(resolvePauseThresholdMs(1_200)).toBe(890);
    expect(resolvePauseThresholdMs(2_999)).toBe(890);
    expect(resolvePauseThresholdMs(3_000)).toBe(760);
    expect(resolvePauseThresholdMs(8_200)).toBe(760);

    // 1) Short utterance (<3s): 500ms silence must NOT cut early; 890ms cuts 'pause'
    const vadShort = new VoiceVadSegmenter();
    for (let i = 0; i < 12; i += 1) {
      expect(vadShort.pushFrame({ level: 70, frameMs: 100 }).cutKind).toBeNull();
    }
    for (let i = 0; i < 5; i += 1) {
      expect(vadShort.pushFrame({ level: 0, frameMs: 100 }).cutKind).toBeNull(); // 500ms < 890ms
    }
    expect(vadShort.pushFrame({ level: 0, frameMs: 380 }).cutKind).toBeNull(); // 880ms < 890ms
    expect(vadShort.pushFrame({ level: 0, frameMs: 20 }).cutKind).toBe('pause'); // 900ms >= 890ms

    // 2) Long utterance (>=3s): 740ms silence does NOT cut; 760ms cuts 'pause'
    const vadLong = new VoiceVadSegmenter();
    for (let i = 0; i < 35; i += 1) {
      expect(vadLong.pushFrame({ level: 75, frameMs: 100 }).cutKind).toBeNull();
    }
    for (let i = 0; i < 37; i += 1) {
      expect(vadLong.pushFrame({ level: 0, frameMs: 20 }).cutKind).toBeNull(); // 740ms < 760ms
    }
    expect(vadLong.pushFrame({ level: 0, frameMs: 20 }).cutKind).toBe('pause'); // 760ms >= 760ms

    // 3) Continuous 16s non-stop speech -> max cut with direct trailing 0.35s (5600 samples) overlap
    const vadMax = new VoiceVadSegmenter();
    let maxCut: string | null = null;
    for (let i = 0; i < 160; i += 1) {
      const dec = vadMax.pushFrame({ level: 85, frameMs: 100 });
      if (dec.cutKind) {
        maxCut = dec.cutKind;
        break;
      }
    }
    expect(maxCut).toBe('max');

    // Direct trailing overlap without valley search: sends all samples & keeps exact trailing 5600 samples
    const pcm = new Int16Array(VOICE_TARGET_SAMPLE_RATE * 2);
    for (let i = 0; i < pcm.length; i += 1) pcm[i] = i % 1000;
    const sliced = sliceSegmentForCut(pcm, 'max', 0, VOICE_TARGET_SAMPLE_RATE);
    expect(sliced.sendSamples.length).toBe(pcm.length);
    expect(sliced.nextCarry.length).toBe(VOICE_MAX_CUT_OVERLAP_SAMPLES);
    expect(sliced.nextCarry[0]).toBe(pcm[pcm.length - VOICE_MAX_CUT_OVERLAP_SAMPLES]);
  });

  it('TC-W4-553-L1-02: VoiceWaveBars renders 5 rounded-cap <line> with IDLE_BARS=[0.16,0.19,0.22,0.19,0.16] & composer-bar.css binds 20px glow only on active voice classes', async () => {
    expect(IDLE_BARS).toEqual([0.16, 0.19, 0.22, 0.19, 0.16]);

    const view = render(VoiceWaveBars, { mode: 'wave', bars: IDLE_BARS });
    const svg = screen.getByTestId('composer-voice-wave');
    expect(svg.querySelectorAll('rect').length).toBe(0);
    const lines = svg.querySelectorAll('line');
    expect(lines.length).toBe(5);
    expect(Array.from(lines).map((l) => l.getAttribute('x1'))).toEqual(['2.2', '5.6', '9', '12.4', '15.8']);
    for (const l of lines) {
      expect(l.getAttribute('stroke-linecap')).toBe('round');
      expect(l.getAttribute('stroke-width')).toBe('1.85');
    }
    view.unmount();

    const composerBarCssSrc = `${await readUiText('src/view/chat/composer-bar.css')}\n${await readUiText('src/view/chat/composer-bar-popovers.css')}`;
    // CSS contract: @property --bf-voice-angle, 20px chamfered ring, idle content: none & animation: none, reduced-motion guard
    expect(composerBarCssSrc).toContain('@property --bf-voice-angle');
    expect(composerBarCssSrc).toContain('border-radius: 20px;');
    expect(composerBarCssSrc).toContain('content: none;');
    expect(composerBarCssSrc).toContain('.bf-cp-box.is-voice-listening::before');
    expect(composerBarCssSrc).toContain('.bf-cp-box.is-voice-speaking::before');
    expect(composerBarCssSrc).toContain('.bf-cp-box.is-voice-transcribing::before');
    expect(composerBarCssSrc).toContain('@media (prefers-reduced-motion: reduce)');
    // BF-567: zero ::after bloom bleed-in & zero --bf-bloom-alpha
    expect(composerBarCssSrc).not.toMatch(/\.bf-cp-box\.is-voice-[a-z-]+::after/);
    expect(composerBarCssSrc).not.toContain('--bf-bloom-alpha');
  });
});

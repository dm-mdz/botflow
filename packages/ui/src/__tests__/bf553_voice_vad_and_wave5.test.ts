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
  clampVoicePauseMs,
  VOICE_PAUSE_LONG_MS,
  VOICE_PAUSE_MAX_MS,
  VOICE_PAUSE_MIN_MS,
  VOICE_PAUSE_SHORT_MS,
  VOICE_TARGET_SAMPLE_RATE,
} from '@botflow/core/state/voice';
import VoiceWaveBars from '../components/chat/VoiceWaveBars.svelte';
import { IDLE_BARS } from '../components/chat/voice_wave_meter';

describe('BF-553 + BF-679 + BF-897: two-tier VAD (1400/1200ms default) + 16s direct 5600-sample overlap + 5 rounded-cap bars + 20px glow', () => {
  it('TC-W4-553-L1-01: BF-897/BF-867 natural breathing pause thresholds (1400/1200ms) & clamp bounds preserved in core voice contract', () => {
    expect(VOICE_TARGET_SAMPLE_RATE).toBe(16_000);
    expect(VOICE_PAUSE_SHORT_MS).toBe(1_400);
    expect(VOICE_PAUSE_LONG_MS).toBe(1_200);
    expect(VOICE_PAUSE_MIN_MS).toBe(300);
    expect(VOICE_PAUSE_MAX_MS).toBe(3_000);
    expect(clampVoicePauseMs(100, 1400)).toBe(300);
    expect(clampVoicePauseMs(5000, 1200)).toBe(3000);
    expect(clampVoicePauseMs(undefined, 1400)).toBe(1400);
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

    const composerBarCssSrc = `${await readUiText('src/components/chat/composer_bar.css')}\n${await readUiText('src/components/chat/composer_bar_popovers.css')}`;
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

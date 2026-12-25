import { fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { VOICE_LEVEL_TICK_MS } from '../lib/voice-recorder';
import { draftsStore } from '../stores/drafts.svelte';
import { voiceAsrConfigStore } from '../stores/voice_asr_config.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import ComposerBar from '../view/chat/ComposerBar.svelte';
import ComposerVoiceButton from '../view/chat/ComposerVoiceButton.svelte';
import { createVoiceWaveMeter, type VoiceVisualState } from '../view/chat/voice-wave-meter';
import { mockRpcTransport } from './test_harness';

async function readUiFile(relPath: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

let activeCallbacks: {
  onLevel?: (lvl: number) => void;
  onSegment?: (seg: {
    recordSessionId: number;
    segSeq: number;
    audioB64: string;
    durationMs: number;
    seq: number;
    isFinal: boolean;
  }) => void;
  onAutoStop?: (reason: 'max_duration' | 'silence_timeout') => void;
  onError?: (msg: string) => void;
} = {};

let startResolve: (() => void) | null = null;
let holdStart = false;

vi.mock('../lib/voice-recorder', async (importOriginal) => {
  const actual = await importOriginal<typeof import('../lib/voice-recorder')>();
  class MockVoiceRecorderController {
    sessionId = 77;
    constructor(cbs: typeof activeCallbacks) {
      activeCallbacks = cbs;
    }
    async start(): Promise<void> {
      if (holdStart) {
        await new Promise<void>((r) => {
          startResolve = r;
        });
      }
    }
    async stop(): Promise<void> {}
    setBackpressure(): void {}
  }
  return {
    ...actual,
    VoiceRecorderController: MockVoiceRecorderController,
  };
});

describe('BF-541: Voice button no-tooltip, 30px 4-bar wave & composer dictation glow', () => {
  beforeEach(() => {
    holdStart = false;
    startResolve = null;
    activeCallbacks = {};
    draftsStore.clearAll();
    workspaceStore.bots = [];
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
    voiceAsrConfigStore.language = 'zh';
    voiceAsrConfigStore.formatBullets = false;
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.asr.transcribe') {
        return { ok: true, result: { text: '你好世界' } };
      }
      return { ok: true, result: { items: [] } };
    });
  });

  afterEach(() => {
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('TC-W3-541-L1-01 & L1-02 (BF-567): all states have title=null & aria-label non-empty, 30px circle & 5 SVG bars', async () => {
    const voiceBtnCss = await readUiFile('src/view/chat/composer-voice-btn.css');
    expect(voiceBtnCss).toMatch(/\.bf-voice-btn\s*\{[^}]*width:\s*30px;[^}]*height:\s*30px;[^}]*border-radius:\s*50%/s);

    const resolveAsrHolder: { fn: ((v: { ok: boolean; result?: unknown }) => void) | null } = { fn: null };
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.asr.transcribe') {
        return await new Promise((r) => {
          resolveAsrHolder.fn = r;
        });
      }
      return { ok: true, result: {} };
    });

    holdStart = true;
    render(ComposerVoiceButton, { convId: 5411 });
    const btn = screen.getByTestId('composer-voice-btn') as HTMLButtonElement;

    // 1. Idle (BF-567: no native title tooltip to avoid macOS Electron stuck tooltip)
    expect(btn.getAttribute('title')).toBeNull();
    expect(btn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    expect(btn.getAttribute('aria-pressed')).toBe('false');

    // 2. Starting
    await fireEvent.click(btn);
    await tick();
    expect(btn.getAttribute('title')).toBeNull();
    expect(btn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    expect(btn.getAttribute('aria-busy')).toBe('true');

    // 3. Recording -> 5 SVG <line stroke-linecap="round"> bars (BF-553)
    startResolve?.();
    await tick();
    await Promise.resolve();
    await tick();
    expect(btn.getAttribute('title')).toBeNull();
    expect(btn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    expect(btn.getAttribute('aria-pressed')).toBe('true');
    const waveSvg = screen.getByTestId('composer-voice-wave');
    expect(waveSvg.querySelectorAll('rect').length).toBe(0);
    const lines = waveSvg.querySelectorAll('line');
    expect(lines.length).toBe(5);
    for (const ln of lines) {
      expect(ln.getAttribute('stroke-linecap')).toBe('round');
      expect(ln.getAttribute('stroke-width')).toBe('1.85');
    }

    // 4. Segment in-flight + stop recording -> transcribing ring & title === null
    activeCallbacks.onSegment?.({
      recordSessionId: 77,
      segSeq: 1,
      audioB64: 'AAAA',
      durationMs: 600,
      seq: 1,
      isFinal: true,
    });
    await tick();
    await fireEvent.click(btn); // stop recording while ASR still in-flight
    await tick();
    expect(btn.getAttribute('title')).toBeNull();
    expect(btn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    expect(btn.getAttribute('aria-busy')).toBe('true');
    expect(screen.getByTestId('composer-voice-transcribing')).toBeTruthy();

    // 5. ASR completes -> back to idle (BF-567: title remains null, aria-label non-empty)
    resolveAsrHolder.fn?.({ ok: true, result: { text: '测试完成' } });
    await new Promise((r) => setTimeout(r, 10));
    await tick();
    expect(btn.getAttribute('title')).toBeNull();
    expect(btn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    expect(btn.getAttribute('aria-busy')).toBe('false');
  });

  it('TC-W3-541-L1-03 & L1-04: VOICE_LEVEL_TICK_MS===50, asymmetric envelope, and 5 rAF zeroing triggers + reduced-motion', () => {
    expect(VOICE_LEVEL_TICK_MS).toBe(50);

    let nextId = 1;
    const rafQueue = new Map<number, FrameRequestCallback>();
    const cancelled: number[] = [];
    vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
      const id = nextId++;
      rafQueue.set(id, cb);
      return id;
    });
    vi.stubGlobal('cancelAnimationFrame', (id: number) => {
      cancelled.push(id);
      rafQueue.delete(id);
    });

    const frames: Array<readonly [number, number, number, number, number]> = [];
    const meter = createVoiceWaveMeter({
      onBars: (b) => frames.push(b),
      isReducedMotion: () => false,
    });

    const flushFrame = (ts: number) => {
      const entries = [...rafQueue.entries()];
      rafQueue.clear();
      for (const [, cb] of entries) cb(ts);
    };

    meter.setActive(true);
    meter.pushLevel(80);
    for (let ts = 100; ts <= 400; ts += 30) flushFrame(ts);
    const maxCenter = Math.max(...frames.map((f) => f[2]));
    const maxOuter = Math.max(...frames.map((f) => f[0]));
    expect(maxCenter).toBeGreaterThan(0.6); // fast attack on center bar
    expect(maxCenter).toBeGreaterThan(maxOuter); // center leads outer across traveling wave

    // Drop level -> smooth decay, not instant cliff
    meter.pushLevel(0);
    flushFrame(440);
    const decayFrame = frames[frames.length - 1]!;
    expect(decayFrame[2]).toBeGreaterThan(0.2);

    // 1) Manual / autoStop / error -> setActive(false) cancels rAF & zeroes bars
    meter.setActive(false);
    expect(rafQueue.size).toBe(0);
    expect(cancelled.length).toBeGreaterThan(0);
    expect(frames[frames.length - 1]).toEqual([0.16, 0.19, 0.22, 0.19, 0.16]);

    // 2) visibilitychange hidden -> cancels rAF; visible -> restarts only while active
    meter.setActive(true);
    expect(rafQueue.size).toBe(1);
    Object.defineProperty(document, 'hidden', { value: true, configurable: true });
    document.dispatchEvent(new Event('visibilitychange'));
    expect(rafQueue.size).toBe(0);
    expect(frames[frames.length - 1]).toEqual([0.16, 0.19, 0.22, 0.19, 0.16]);

    Object.defineProperty(document, 'hidden', { value: false, configurable: true });
    document.dispatchEvent(new Event('visibilitychange'));
    expect(rafQueue.size).toBe(1);

    // 3) destroy() -> cancels rAF & stops listening
    meter.destroy();
    expect(rafQueue.size).toBe(0);

    // 4) prefers-reduced-motion -> never schedules rAF
    const rmMeter = createVoiceWaveMeter({
      onBars: () => {},
      isReducedMotion: () => true,
    });
    rmMeter.setActive(true);
    expect(rafQueue.size).toBe(0);
    rmMeter.destroy();
  });

  it('TC-W3-541-L1-05 & L1-06: ComposerBar 4 dictation state boundaries & discrete callback isolation', async () => {
    const events: VoiceVisualState[] = [];
    const { rerender } = render(ComposerBar, {
      convId: 801,
    });
    const box = screen.getByTestId('composer-bar');
    const voiceBtn = screen.getByTestId('composer-voice-btn');

    await fireEvent.click(voiceBtn);
    await tick();
    expect(box.getAttribute('data-voice-phase')).toBe('listening');

    // Same-phase level jitters should not spam discrete voice state transitions
    const standBtn = render(ComposerVoiceButton, {
      convId: 802,
      onVoiceStateChange: (s: VoiceVisualState) => events.push(s),
    });
    const btn2 = standBtn.getAllByTestId('composer-voice-btn')[1]!;
    await fireEvent.click(btn2);
    await tick();
    const beforeCount = events.length;
    for (let i = 0; i < 20; i += 1) {
      activeCallbacks.onLevel?.(40 + (i % 10));
    }
    await tick();
    expect(events.length - beforeCount).toBeLessThanOrEqual(1);
    standBtn.unmount();

    // Empty ASR / error never gets stuck in transcribing
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.asr.transcribe') return { ok: true, result: { text: '' } };
      return { ok: true, result: {} };
    });
    await fireEvent.click(voiceBtn); // stop
    await tick();
    expect(box.getAttribute('data-voice-phase')).toBe('idle');

    // Switching convId resets voice phase to idle with zero inheritance
    await fireEvent.click(voiceBtn); // start again on conv 801
    await tick();
    expect(box.getAttribute('data-voice-phase')).toBe('listening');
    await rerender({ convId: 809 });
    await tick();
    expect(box.getAttribute('data-voice-phase')).toBe('idle');
  });
});

import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { draftsStore } from '../bindings/drafts.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import ComposerVoiceButton from '../components/chat/ComposerVoiceButton.svelte';
import { createVoiceWaveMeter, type VoiceVisualState } from '../components/chat/voice_wave_meter';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { mockRpcTransport } from './test_harness';

async function readUiFile(relPath: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

describe('BF-541: Voice button no-tooltip, 30px 5-bar wave & composer dictation glow (BF-867 5724..5726)', () => {
  let pushSeq = 0;

  beforeEach(() => {
    pushSeq = 0;
    pushRouter.resetSeqs();
    draftsStore.clearAll();
    workspaceStore.bots = [];
    voiceAsrConfigStore.reset();
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
    voiceAsrConfigStore.language = 'zh';
    voiceAsrConfigStore.formatBullets = false;
  });

  afterEach(() => {
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('TC-W3-541-L1-01 & L1-02 (BF-567): all states have title=null & aria-label non-empty, 30px circle & 5 SVG bars', async () => {
    const voiceBtnCss = await readUiFile('src/components/chat/composer_voice_btn.css');
    expect(voiceBtnCss).toMatch(/\.bf-voice-btn\s*\{[^}]*width:\s*30px;[^}]*height:\s*30px;[^}]*border-radius:\s*50%/s);

    let resolveStart: ((v: { ok: boolean; result?: unknown }) => void) | null = null;
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') {
        return await new Promise((r) => {
          resolveStart = r;
        });
      }
      if (req.method === 'voice.session.stop') {
        return { ok: true, result: { ok: true, session_id: 77, state: 'asr' } };
      }
      return { ok: true, result: { ok: true, session_id: 77, state: 'idle' } };
    });

    render(ComposerVoiceButton, { convId: 5411 });
    const btn = screen.getByTestId('composer-voice-btn') as HTMLButtonElement;

    // 1. Idle (BF-567: no native title tooltip)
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
    resolveStart!({ ok: true, result: { ok: true, session_id: 77, mode: 'desktop_mic', state: 'rec', effective_device: 'Mic' } });
    await waitFor(() => expect(btn.getAttribute('aria-pressed')).toBe('true'));
    expect(btn.getAttribute('title')).toBeNull();
    expect(btn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    const waveSvg = screen.getByTestId('composer-voice-wave');
    expect(waveSvg.querySelectorAll('rect').length).toBe(0);
    const lines = waveSvg.querySelectorAll('line');
    expect(lines.length).toBe(5);
    for (const ln of lines) {
      expect(ln.getAttribute('stroke-linecap')).toBe('round');
      expect(ln.getAttribute('stroke-width')).toBe('1.85');
    }

    // 4. Stop recording -> backend returns state='asr' -> transcribing ring & title === null
    await fireEvent.click(btn);
    await waitFor(() => expect(screen.getByTestId('composer-voice-transcribing')).toBeTruthy());
    expect(btn.getAttribute('title')).toBeNull();
    expect(btn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    expect(btn.getAttribute('aria-busy')).toBe('true');

    // 5. TOPIC_VOICE(15) idle completes -> back to idle
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      seq: ++pushSeq,
      payload: { session_id: 77, conv_id: 5411, state: 'idle', level: 0, speech_active: false, seg_seq: 1, preview_text: '', final_text: '测试完成', warn_code: 0, err_code: 0, err_msg: '' },
    });
    await tick();
    expect(btn.getAttribute('title')).toBeNull();
    expect(btn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    expect(btn.getAttribute('aria-busy')).toBe('false');
  });

  it('TC-W3-541-L1-03 & L1-04: asymmetric envelope, 5 rAF zeroing triggers & reduced-motion', () => {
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
    expect(maxCenter).toBeGreaterThan(0.6);
    expect(maxCenter).toBeGreaterThan(maxOuter);

    meter.pushLevel(0);
    flushFrame(440);
    expect(frames[frames.length - 1]![2]).toBeGreaterThan(0.2);

    meter.setActive(false);
    expect(rafQueue.size).toBe(0);
    expect(cancelled.length).toBeGreaterThan(0);
    expect(frames[frames.length - 1]).toEqual([0.16, 0.19, 0.22, 0.19, 0.16]);

    meter.setActive(true);
    expect(rafQueue.size).toBe(1);
    Object.defineProperty(document, 'hidden', { value: true, configurable: true });
    document.dispatchEvent(new Event('visibilitychange'));
    expect(rafQueue.size).toBe(0);
    expect(frames[frames.length - 1]).toEqual([0.16, 0.19, 0.22, 0.19, 0.16]);

    Object.defineProperty(document, 'hidden', { value: false, configurable: true });
    document.dispatchEvent(new Event('visibilitychange'));
    expect(rafQueue.size).toBe(1);

    meter.destroy();
    expect(rafQueue.size).toBe(0);

    const rmMeter = createVoiceWaveMeter({ onBars: () => {}, isReducedMotion: () => true });
    rmMeter.setActive(true);
    expect(rafQueue.size).toBe(0);
    rmMeter.destroy();
  });

  it('TC-W3-541-L1-05 & L1-06: ComposerBar 4 dictation state boundaries & discrete callback isolation', async () => {
    let nextSid = 100;
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') {
        return { ok: true, result: { ok: true, session_id: ++nextSid, mode: 'desktop_mic', state: 'rec', effective_device: 'Mic' } };
      }
      if (req.method === 'voice.session.stop') {
        return { ok: true, result: { ok: true, session_id: nextSid, state: 'idle' } };
      }
      return { ok: true, result: { items: [] } };
    });

    const events: VoiceVisualState[] = [];
    const { rerender } = render(ComposerBar, { convId: 801 });
    const box = screen.getByTestId('composer-bar');
    const voiceBtn = screen.getByTestId('composer-voice-btn');

    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('listening'));

    const standBtn = render(ComposerVoiceButton, {
      convId: 802,
      onVoiceStateChange: (s: VoiceVisualState) => events.push(s),
    });
    const btn2 = standBtn.getAllByTestId('composer-voice-btn')[1]!;
    await fireEvent.click(btn2);
    await waitFor(() => expect(btn2.getAttribute('aria-pressed')).toBe('true'));
    const sid2 = nextSid;
    const beforeCount = events.length;
    for (let i = 0; i < 20; i += 1) {
      await pushRouter.handleMessage({
        topic: TOPICS.TOPIC_VOICE,
        seq: ++pushSeq,
        payload: { session_id: sid2, conv_id: 802, state: 'rec', level: 40 + (i % 10), speech_active: true, seg_seq: 0, preview_text: '', final_text: '', warn_code: 0, err_code: 0, err_msg: '' },
      });
    }
    await tick();
    expect(events.length - beforeCount).toBeLessThanOrEqual(1);
    standBtn.unmount();

    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('idle'));

    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('listening'));
    await rerender({ convId: 809 });
    await waitFor(() => expect(box.getAttribute('data-voice-phase')).toBe('idle'));
  });
});

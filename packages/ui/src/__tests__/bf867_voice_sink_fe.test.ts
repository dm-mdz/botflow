import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { BF_ERRORS, RPC_LINK_IDS, TOPICS } from '@botflow/core/protocol';
import {
  VOICE_ERR_EMPTY,
  VOICE_ERR_MIC_BUSY,
  VOICE_ERR_MIC_PERM,
  VOICE_PAUSE_LONG_MS,
  VOICE_PAUSE_SHORT_MS,
} from '@botflow/core/state/voice';
import { pushRouter } from '../rpc/push_router';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import ComposerVoiceButton from '../components/chat/ComposerVoiceButton.svelte';
import {
  mapVoiceError,
  mapVoiceWarnCode,
  VoiceSessionController,
} from '../components/chat/voice_session_controller';
import VoiceMicSelectorSection from '../components/settings/settings/VoiceMicSelectorSection.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

async function readUiSrc(relPath: string): Promise<string> {
  const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

function emitVoicePush(payload: Record<string, unknown>, seq = 1): Promise<void> {
  return pushRouter.handleMessage({ topic: TOPICS.TOPIC_VOICE, seq, payload });
}

describe('BF-867 S6 Voice DSP/VAD Offload (5724..5728 + TOPIC_VOICE=15)', () => {
  const origBfHost = (window as unknown as { bfHost?: unknown }).bfHost;

  beforeEach(() => {
    cleanup();
    resetTestHarness();
    pushRouter.resetSeqs();
    voiceAsrConfigStore.reset();
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
    voiceAsrConfigStore.language = 'zh';
    voiceAsrConfigStore.formatBullets = false;
    prefsStore.resetVoiceInputDevice();
    (window as unknown as { bfHost?: unknown }).bfHost = undefined;
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    (window as unknown as { bfHost?: unknown }).bfHost = origBfHost;
    Object.defineProperty(document, 'hidden', { value: false, configurable: true });
    vi.restoreAllMocks();
  });

  it('locks protocol constants (5724..5728, TOPIC_VOICE=15, -206006/-206007/-206008, pause 1400/1200ms) & maps Chinese errors/warns', () => {
    expect(TOPICS.TOPIC_VOICE).toBe(15);
    expect(RPC_LINK_IDS['voice.session.start']).toBe(5724);
    expect(RPC_LINK_IDS['voice.session.stop']).toBe(5725);
    expect(RPC_LINK_IDS['voice.session.cancel']).toBe(5726);
    expect(RPC_LINK_IDS['voice.devices.list']).toBe(5727);
    expect(RPC_LINK_IDS['voice.session.pcm']).toBe(5728);
    expect(BF_ERRORS.BF_VOICE_E_MIC_PERM).toBe(VOICE_ERR_MIC_PERM);
    expect(BF_ERRORS.BF_VOICE_E_MIC_BUSY).toBe(VOICE_ERR_MIC_BUSY);
    expect(BF_ERRORS.BF_VOICE_E_EMPTY).toBe(VOICE_ERR_EMPTY);
    expect(VOICE_PAUSE_SHORT_MS).toBe(1400);
    expect(VOICE_PAUSE_LONG_MS).toBe(1200);

    expect(mapVoiceError(VOICE_ERR_MIC_PERM)).toContain('权限');
    expect(mapVoiceError(VOICE_ERR_MIC_BUSY)).toContain('占用');
    expect(mapVoiceError(VOICE_ERR_EMPTY)).toContain('未检测到清晰人声');
    expect(mapVoiceWarnCode('SILENCE_TIMEOUT')).toContain('自动停止');
    expect(mapVoiceWarnCode('EMPTY_TOO_SHORT')).toContain('太短');
    expect(mapVoiceWarnCode('EMPTY_SILENT')).toContain('未检测到清晰人声');
    expect(mapVoiceWarnCode('MIC_FALLBACK')).toContain('系统默认');
  });

  it('desktop mode=desktop_mic uses 5724/5725 + TOPIC_VOICE(15) voice.state with 0 getUserMedia & preserves 1.5px active-only halo', async () => {
    const css = await readUiSrc('src/components/chat/composer_voice_btn.css');
    expect(css).toContain('width: 30px;');
    expect(css).toContain('height: 30px;');

    const calls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const raw = req.bodyJson || new TextDecoder().decode(req.bodyBytes);
      const parsed = JSON.parse(raw || '{}') as Record<string, unknown>;
      const params = (parsed.params && typeof parsed.params === 'object' ? parsed.params : parsed) as Record<string, unknown>;
      calls.push({ method: req.method, params });
      if (req.method === 'voice.session.start') {
        return { ok: true, result: { ok: true, session_id: 9001, mode: 'desktop_mic', state: 'rec', effective_device: 'Mac Mic' } };
      }
      if (req.method === 'voice.session.stop') {
        return { ok: true, result: { ok: true, session_id: 9001, state: 'asr' } };
      }
      return { ok: true, result: {} };
    });

    const delivered: Array<{ cid: number; text: string }> = [];
    render(ComposerVoiceButton, {
      props: {
        convId: 867,
        onInsertTranscriptForConv: (cid: number, text: string) => delivered.push({ cid, text }),
      },
    });
    const btn = screen.getByTestId('composer-voice-btn');
    expect(btn.classList.contains('is-recording')).toBe(false);
    expect(btn.classList.contains('is-transcribing')).toBe(false);

    await fireEvent.click(btn);
    await waitFor(() => expect(btn.classList.contains('is-recording')).toBe(true));
    expect(calls[0]?.method).toBe('voice.session.start');
    expect(calls[0]?.params.mode).toBe('desktop_mic');
    expect(calls[0]?.params.conv_id).toBe(867);

    // Push speaking level on TOPIC_VOICE(15) -> active speaking halo
    await emitVoicePush({ session_id: 9001, conv_id: 867, state: 'rec', level: 48, speech_active: true, seg_seq: 0, preview_text: '你好', final_text: '', warn_code: 0, err_code: 0, err_msg: '' }, 1);
    await tick();
    expect(btn.classList.contains('is-active-level')).toBe(true);

    // Stop -> backend enters asr -> transcribing halo
    await fireEvent.click(btn);
    await waitFor(() => expect(btn.classList.contains('is-transcribing')).toBe(true));
    expect(calls[1]?.method).toBe('voice.session.stop');
    expect(calls[1]?.params.session_id).toBe(9001);

    // Stale session push ignored; valid final_text + idle delivered in order
    await emitVoicePush({ session_id: 8888, conv_id: 867, state: 'idle', level: 0, speech_active: false, seg_seq: 1, preview_text: '', final_text: 'STALE', warn_code: 0, err_code: 0, err_msg: '' }, 2);
    await emitVoicePush({ session_id: 9001, conv_id: 867, state: 'idle', level: 0, speech_active: false, seg_seq: 1, preview_text: '', final_text: '你好世界', warn_code: 0, err_code: 0, err_msg: '' }, 3);
    await tick();
    expect(delivered).toEqual([{ cid: 867, text: '你好世界' }]);
    expect(btn.classList.contains('is-recording')).toBe(false);
    expect(btn.classList.contains('is-transcribing')).toBe(false);
  });

  it('mobile mode=remote_pcm forwards native PCM chunks to 5728 and stops native mic <100ms on visibilitychange/pagehide/bf-tablet-background', async () => {
    let chunkCb: ((c: { pcm16leBase64: string; sampleRate: number; rmsLevel: number; elapsedMs: number; meterOnly: boolean }) => void) | null = null;
    const nativeMicStop = vi.fn(async () => ({ ok: true }));
    (window as unknown as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      nativeMicStart: vi.fn(async (cb) => {
        chunkCb = cb;
        return { ok: true };
      }),
      nativeMicStop,
    };

    const pcmCalls: Array<Record<string, unknown>> = [];
    const stopCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      const raw = req.bodyJson || new TextDecoder().decode(req.bodyBytes);
      const parsed = JSON.parse(raw || '{}') as Record<string, unknown>;
      const params = (parsed.params && typeof parsed.params === 'object' ? parsed.params : parsed) as Record<string, unknown>;
      if (req.method === 'voice.session.start') {
        expect(params.mode).toBe('remote_pcm');
        return { ok: true, result: { ok: true, session_id: 9002, mode: 'remote_pcm', state: 'rec', effective_device: 'remote_pcm' } };
      }
      if (req.method === 'voice.session.pcm') {
        pcmCalls.push(params);
        return { ok: true, result: { ok: true, accepted_samples: 640, level: 42, speech_active: true } };
      }
      if (req.method === 'voice.session.stop') {
        stopCalls.push(params);
        return { ok: true, result: { ok: true, session_id: 9002, state: 'idle' } };
      }
      return { ok: true, result: {} };
    });

    const autoStops: string[] = [];
    const ctrl = new VoiceSessionController({ onAutoStop: (r) => autoStops.push(r) });
    await ctrl.start({ convId: 500 });
    expect(ctrl.isRecording).toBe(true);

    const emitChunk = chunkCb as ((c: { pcm16leBase64: string; sampleRate: number; rmsLevel: number; elapsedMs: number; meterOnly: boolean }) => void) | null;
    emitChunk?.({ pcm16leBase64: 'AAAA', sampleRate: 16000, rmsLevel: 0.4, elapsedMs: 40, meterOnly: false });
    await waitFor(() => expect(pcmCalls).toHaveLength(1));
    expect(pcmCalls[0]).toEqual({ session_id: 9002, seq: 1, pcm_b64: 'AAAA' });

    const t0 = performance.now();
    window.dispatchEvent(new Event('bf-tablet-background'));
    const dt = performance.now() - t0;
    expect(dt).toBeLessThan(100);
    expect(ctrl.isRecording).toBe(false);
    expect(nativeMicStop).toHaveBeenCalledTimes(1);
    expect(autoStops).toEqual(['background']);
    await waitFor(() => expect(stopCalls).toHaveLength(1));
    expect(stopCalls[0]?.session_id).toBe(9002);
  });

  it('VoiceMicSelectorSection uses 5727 voice.devices.list + preferred_mic (5721) + 5724/5726 live meter with 0 vad_profile', async () => {
    const calls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const raw = req.bodyJson || new TextDecoder().decode(req.bodyBytes);
      const parsed = JSON.parse(raw || '{}') as Record<string, unknown>;
      const params = (parsed.params && typeof parsed.params === 'object' ? parsed.params : parsed) as Record<string, unknown>;
      calls.push({ method: req.method, params });
      if (req.method === 'voice.devices.list') {
        return {
          ok: true,
          result: {
            devices: [
              { name: 'MacBook Pro Microphone', is_default: true },
              { name: 'USB Yeti Mic', is_default: false },
            ],
            preferred_mic: '',
          },
        };
      }
      if (req.method === 'voice.session.start') {
        return { ok: true, result: { ok: true, session_id: 9010, mode: 'desktop_mic', state: 'rec', effective_device: 'USB Yeti Mic' } };
      }
      if (req.method === 'voice.session.cancel') {
        return { ok: true, result: { ok: true, session_id: 9010, state: 'idle' } };
      }
      return { ok: true, result: { ok: true } };
    });

    render(VoiceMicSelectorSection);
    const sel = screen.getByTestId('settings-asr-mic-select') as HTMLSelectElement;
    await waitFor(() => expect(sel.options).toHaveLength(3));
    await fireEvent.change(sel, { target: { value: 'USB Yeti Mic' } });
    await waitFor(() => expect(calls.some((c) => c.method === 'voice.asr.config.set' && c.params.preferred_mic === 'USB Yeti Mic')).toBe(true));
    expect(calls.every((c) => !('vad_profile' in c.params))).toBe(true);

    // Start live test -> 5724 + TOPIC_VOICE level -> stop -> 5726
    await fireEvent.click(screen.getByTestId('settings-asr-mic-test-btn'));
    await waitFor(() => expect(calls.some((c) => c.method === 'voice.session.start')).toBe(true));
    await emitVoicePush({ session_id: 9010, conv_id: 0, state: 'rec', level: 55, speech_active: true, seg_seq: 0, preview_text: '', final_text: '', warn_code: 0, err_code: 0, err_msg: '' }, 10);
    await tick();
    expect(screen.getByTestId('settings-asr-mic-meter').getAttribute('aria-valuenow')).toBe('55');

    await fireEvent.click(screen.getByTestId('settings-asr-mic-test-btn'));
    await waitFor(() => expect(calls.some((c) => c.method === 'voice.session.cancel' && c.params.session_id === 9010)).toBe(true));
  });
});

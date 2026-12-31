import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import ComposerVoiceButton from '../components/chat/ComposerVoiceButton.svelte';
import { pushRouter, TOPICS } from '../rpc/push_router';
import type { NativeMicChunkPayload } from '../rpc/host_bridge';
import { mockRpcTransport, resetTestHarness } from './test_harness';

describe('BF-827 / BF-867: iOS WKWebView FE voice chain (remote_pcm 5724/5728/5725 + TOPIC_VOICE)', () => {
  const origBfHost = (window as unknown as { bfHost?: unknown }).bfHost;

  function setMockNativeMic(opts: {
    nativeMicStart: (onChunk: (c: NativeMicChunkPayload) => void) => Promise<{ ok: boolean; error?: string }>;
    nativeMicStop: () => Promise<{ ok: boolean; error?: string }>;
  }): void {
    (window as unknown as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      nativeMicStart: opts.nativeMicStart,
      nativeMicStop: opts.nativeMicStop,
    };
  }

  beforeEach(() => {
    resetTestHarness();
    pushRouter.resetSeqs();
    voiceAsrConfigStore.reset();
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
    voiceAsrConfigStore.language = 'zh';
    voiceAsrConfigStore.formatBullets = false;
    (window as unknown as { bfHost?: unknown }).bfHost = undefined;
  });

  afterEach(() => {
    cleanup();
    (window as unknown as { bfHost?: unknown }).bfHost = origBfHost;
    vi.restoreAllMocks();
  });

  it('BP-1/3/7: blurs active textarea, starts remote_pcm (5724), forwards native PCM to 5728, and delivers TOPIC_VOICE final_text', async () => {
    let chunkCb: ((c: NativeMicChunkPayload) => void) | null = null;
    let stopCalls = 0;
    const pcmCalls: Array<Record<string, unknown>> = [];

    setMockNativeMic({
      nativeMicStart: async (onChunk) => { chunkCb = onChunk; return { ok: true }; },
      nativeMicStop: async () => { stopCalls += 1; return { ok: true }; },
    });

    mockRpcTransport(async (req) => {
      const raw = req.bodyJson || new TextDecoder().decode(req.bodyBytes);
      const parsed = JSON.parse(raw || '{}') as Record<string, unknown>;
      const payload = (parsed.params && typeof parsed.params === 'object' ? parsed.params : parsed) as Record<string, unknown>;
      if (req.method === 'voice.session.start') {
        expect(payload.mode).toBe('remote_pcm');
        return { ok: true, result: { ok: true, session_id: 8271, mode: 'remote_pcm', state: 'rec', effective_device: 'remote_pcm' } };
      }
      if (req.method === 'voice.session.pcm') {
        pcmCalls.push(payload);
        return { ok: true, result: { ok: true, accepted_samples: 640, level: 50, speech_active: true } };
      }
      if (req.method === 'voice.session.stop') {
        return { ok: true, result: { ok: true, session_id: 8271, state: 'asr' } };
      }
      return { ok: true, result: {} };
    });

    const ta = document.createElement('textarea');
    document.body.appendChild(ta);
    ta.focus();
    expect(document.activeElement).toBe(ta);

    const inserted: Array<{ cid: number; txt: string }> = [];
    render(ComposerVoiceButton, {
      props: {
        convId: 827,
        onInsertTranscriptForConv: (cid: number, txt: string) => inserted.push({ cid, txt }),
      },
    });

    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(screen.getByTestId('composer-voice-btn').classList.contains('is-recording')).toBe(true));
    expect(document.activeElement).not.toBe(ta);

    const emitChunk = chunkCb as ((c: NativeMicChunkPayload) => void) | null;
    emitChunk?.({ pcm16leBase64: 'AAAABBBBCCCC', sampleRate: 16000, rmsLevel: 0.4, elapsedMs: 60, meterOnly: false });
    await waitFor(() => expect(pcmCalls).toHaveLength(1));
    expect(pcmCalls[0]).toEqual({ session_id: 8271, seq: 1, pcm_b64: 'AAAABBBBCCCC' });

    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      seq: 1,
      payload: { session_id: 8271, conv_id: 827, state: 'idle', level: 0, speech_active: false, seg_seq: 1, preview_text: '', final_text: '你好世界', warn_code: 0, err_code: 0, err_msg: '' },
    });
    await waitFor(() => expect(inserted).toEqual([{ cid: 827, txt: '你好世界' }]));
    expect(stopCalls).toBeGreaterThanOrEqual(1);
    ta.remove();
  });

  it('BP-2: surfaces hint on EMPTY_SILENT warn_code (never silent swallow)', async () => {
    setMockNativeMic({
      nativeMicStart: async () => ({ ok: true }),
      nativeMicStop: async () => ({ ok: true }),
    });
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: 8281, mode: 'remote_pcm', state: 'rec', effective_device: 'remote_pcm' } };
      return { ok: true, result: { ok: true, session_id: 8281, state: 'asr' } };
    });

    const hints: Array<string | null> = [];
    render(ComposerVoiceButton, { props: { convId: 828, onHint: (m: string | null) => hints.push(m) } });

    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(screen.getByTestId('composer-voice-btn').classList.contains('is-recording')).toBe(true));
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      seq: 1,
      payload: { session_id: 8281, conv_id: 828, state: 'idle', level: 0, speech_active: false, seg_seq: 0, preview_text: '', final_text: '', warn_code: 'EMPTY_SILENT', err_code: 0, err_msg: '' },
    });
    await waitFor(() => expect(hints.some((h) => typeof h === 'string' && h.length > 0)).toBe(true));
  });

  it('BP-5: surfaces preheat RPC failure via onError instead of false disabled tip even after prior loaded=true, enabled=false', async () => {
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = false;
    mockRpcTransport(async () => ({ ok: false, error: { code: -1, name: 'PRIMARY_UNREACHABLE', message: 'PRIMARY_UNREACHABLE' } }));

    const errors: Array<string | null> = [];
    render(ComposerVoiceButton, { props: { convId: 829, onError: (m: string | null) => errors.push(m) } });

    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(errors.some((e) => typeof e === 'string' && e.includes('PRIMARY_UNREACHABLE'))).toBe(true));
    expect(screen.queryByTestId('composer-voice-enable-tip')).toBeNull();
  });

  it('BP-4: tapping voice button while mic.start is pending cancels cleanly without leaking capture', async () => {
    let resolveStart: ((r: { ok: boolean }) => void) | null = null;
    let stopCalls = 0;
    let cancelCalls = 0;
    setMockNativeMic({
      nativeMicStart: () => new Promise<{ ok: boolean }>((res) => { resolveStart = res; }),
      nativeMicStop: async () => { stopCalls += 1; return { ok: true }; },
    });
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: 8301, mode: 'remote_pcm', state: 'rec', effective_device: 'remote_pcm' } };
      if (req.method === 'voice.session.cancel') { cancelCalls += 1; return { ok: true, result: { ok: true, session_id: 8301, state: 'idle' } }; }
      return { ok: true, result: {} };
    });

    render(ComposerVoiceButton, { props: { convId: 830 } });
    const btn = screen.getByTestId('composer-voice-btn');

    await fireEvent.click(btn);
    await tick();
    expect(btn.classList.contains('is-starting')).toBe(true);

    await fireEvent.click(btn);
    const finishStart = resolveStart as ((r: { ok: boolean }) => void) | null;
    finishStart?.({ ok: true });
    await waitFor(() => expect(stopCalls + cancelCalls).toBeGreaterThanOrEqual(1));
    await tick();
    expect(btn.classList.contains('is-recording')).toBe(false);
  });
});

import { cleanup, fireEvent, render, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  clampVoicePauseMs,
  VOICE_ERR_EMPTY,
  VOICE_PAUSE_LONG_MS,
  VOICE_PAUSE_MAX_MS,
  VOICE_PAUSE_MIN_MS,
  VOICE_PAUSE_SHORT_MS,
} from '@botflow/core/state/voice';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import ComposerVoiceButton from '../components/chat/ComposerVoiceButton.svelte';
import { MAX_INFLIGHT_SEGMENTS } from '../components/chat/voice_wave_meter';
import { mockHostBridge, mockRpcTransport } from './test_harness';

describe('BF-679 / BF-867: Core-offloaded voice pause constants, ordered TOPIC_VOICE(15) multi-segment landing & empty-audio hint', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
    voiceAsrConfigStore.language = 'zh';
  });

  afterEach(() => {
    mockHostBridge(null);
    mockRpcTransport(null);
    cleanup();
  });

  it('BF-679/BF-867: canonical pause constants (1400/1200ms, 300..5000ms clamp) live in @botflow/core/state/voice', () => {
    expect(VOICE_PAUSE_SHORT_MS).toBe(1_400);
    expect(VOICE_PAUSE_LONG_MS).toBe(1_200);
    expect(clampVoicePauseMs(100, 1_400)).toBe(VOICE_PAUSE_MIN_MS);
    expect(clampVoicePauseMs(9_999, 1_200)).toBe(VOICE_PAUSE_MAX_MS);
    expect(clampVoicePauseMs(undefined, 1_400)).toBe(1_400);
    expect(MAX_INFLIGHT_SEGMENTS).toBe(3);
  });

  it('VT1-4: ComposerVoiceButton lands sequential TOPIC_VOICE(15) segments in strict order without duplicates and never auto-sends', async () => {
    const called: string[] = [];
    mockRpcTransport(async (req) => {
      called.push(req.method);
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: 77 } };
      if (req.method === 'voice.session.stop') return { ok: true, result: { ok: true, session_id: 77, flushing: true } };
      return { ok: true, result: { ok: true } };
    });

    const inserted: string[] = [];
    const view = render(ComposerVoiceButton, {
      convId: 42,
      onInsertTranscriptForConv: (_cid: number, text: string) => inserted.push(text),
    });

    await fireEvent.click(view.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(called).toContain('voice.session.start'));

    // Push 3 sequential final_text segments (plus a duplicate seg_seq=2 that must be deduped)
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: 77, conv_id: 42, state: 'rec', level: 40, speech_active: true, seg_seq: 1, final_text: '第一句', warn_code: 0, err_code: 0 },
    });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: 77, conv_id: 42, state: 'rec', level: 45, speech_active: true, seg_seq: 2, final_text: '第二句', warn_code: 0, err_code: 0 },
    });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: 77, conv_id: 42, state: 'rec', level: 30, speech_active: false, seg_seq: 2, final_text: '第二句', warn_code: 0, err_code: 0 },
    });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: 77, conv_id: 42, state: 'idle', level: 0, speech_active: false, seg_seq: 3, final_text: '第三句', warn_code: 0, err_code: 0 },
    });

    await waitFor(() => expect(inserted).toEqual(['第一句', '第二句', '第三句']));
    expect(called).not.toContain('chat.msg.send');
  });

  it('RS-6: Core VOICE_ERR_EMPTY (-206008) push surfaces user hint without inserting garbage text', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: 78 } };
      if (req.method === 'voice.session.stop') return { ok: true, result: { ok: true, session_id: 78, flushing: true } };
      return { ok: true, result: { ok: true } };
    });

    const inserted: string[] = [];
    const hints: Array<string | null> = [];
    const view = render(ComposerVoiceButton, {
      convId: 42,
      onInsertTranscriptForConv: (_cid: number, text: string) => inserted.push(text),
      onHint: (m: string | null) => hints.push(m),
    });

    await fireEvent.click(view.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(view.getByTestId('composer-voice-btn').classList.contains('is-recording')).toBe(true));

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: 78, conv_id: 42, state: 'idle', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 0, err_code: VOICE_ERR_EMPTY },
    });

    await waitFor(() => expect(hints.some((h) => typeof h === 'string' && h.length > 0)).toBe(true));
    expect(inserted).toEqual([]);
  });
});

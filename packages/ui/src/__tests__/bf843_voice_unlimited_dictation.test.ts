import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { flushSync, tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { ZH_TO_EN_PHONE } from '../lib/i18n/i18n_dict_phone';
import {
  createActiveVoiceSession,
  flushOrderedVoiceSession,
  isVoiceSegmentCommitted,
  MAX_RETAINED_COMMITTED_SEQS,
} from '../components/chat/composer_voice_session';
import { VoiceSessionController } from '../components/chat/voice_session_controller';
import { secondClock } from '../bindings/second_clock.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { formatElapsedMmSs } from '../shells/compact/compact_types';
import { mockRpcTransport } from './test_harness';

describe('BF-843 / BF-867: Unlimited continuous dictation, SILENCE_TIMEOUT warn & O(1) session memory', () => {
  const origBfHost = window.bfHost;

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    pushRouter.resetSeqs();
    window.bfHost = origBfHost;
    voiceAsrConfigStore.reset();
  });

  it('VoiceSessionController delivers 12+ sequential chunks past 180s without cap and handles SILENCE_TIMEOUT auto-stop', async () => {
    pushRouter.resetSeqs();
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') {
        return { ok: true, result: { ok: true, session_id: 8430, mode: 'desktop_mic', state: 'rec', effective_device: 'Mic' } };
      }
      return { ok: true, result: { ok: true, session_id: 8430, state: 'idle' } };
    });

    const delivered: string[] = [];
    const autoStops: string[] = [];
    const hints: string[] = [];
    const ctrl = new VoiceSessionController({
      onDeliver: (_cid, txt) => delivered.push(txt),
      onAutoStop: (r) => autoStops.push(r),
      onHint: (m) => hints.push(m),
    });

    await ctrl.start({ convId: 843 });
    for (let seq = 1; seq <= 12; seq += 1) {
      await pushRouter.handleMessage({
        topic: TOPICS.TOPIC_VOICE,
        seq,
        payload: {
          session_id: 8430,
          conv_id: 843,
          state: 'rec',
          level: 45,
          speech_active: true,
          elapsed_ms: seq * 16_000,
          seg_seq: seq,
          preview_text: '',
          final_text: `seg-${seq}`,
          warn_code: 0,
          err_code: 0,
          err_msg: '',
        },
      });
    }
    expect(ctrl.isRecording).toBe(true);
    expect(delivered).toHaveLength(12);
    expect(autoStops).toEqual([]);

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      seq: 13,
      payload: {
        session_id: 8430,
        conv_id: 843,
        state: 'idle',
        level: 0,
        speech_active: false,
        seg_seq: 0,
        preview_text: '',
        final_text: '',
        warn_code: 'SILENCE_TIMEOUT',
        err_code: 0,
        err_msg: '',
      },
    });
    expect(ctrl.isRecording).toBe(false);
    expect(autoStops).toEqual(['silence_timeout']);
    expect(hints.some((h) => h.includes('自动停止'))).toBe(true);
  });

  it('prunes composer_voice_session committedSeqs to O(1) memory across 60 chunks and rejects stale duplicate seqs', () => {
    const session = createActiveVoiceSession({ epoch: 1, targetConvId: 901, language: 'zh', formatBullets: false });
    const delivered: string[] = [];

    for (let seq = 1; seq <= 60; seq += 1) {
      session.bufferedResults.set(seq, `chunk-${seq}`);
      flushOrderedVoiceSession(session, (_cid, txt) => delivered.push(txt));
      expect(session.committedSeqs.size).toBeLessThanOrEqual(MAX_RETAINED_COMMITTED_SEQS);
    }

    expect(delivered).toHaveLength(60);
    expect(session.nextCommitSeq).toBe(61);
    expect(session.committedSeqs.size).toBeLessThanOrEqual(MAX_RETAINED_COMMITTED_SEQS);
    expect(isVoiceSegmentCommitted(session, 1)).toBe(true);
    expect(isVoiceSegmentCommitted(session, 59)).toBe(true);
    expect(isVoiceSegmentCommitted(session, 61)).toBe(false);
  });

  it('formatElapsedMmSs renders uncapped mm:ss past 180s and EN i18n hint remains valid (CompactVoiceCommandSheet retired by BF-933)', () => {
    expect(formatElapsedMmSs(0)).toBe('00:00');
    expect(formatElapsedMmSs(75)).toBe('01:15');
    expect(formatElapsedMmSs(185)).toBe('03:05');
    expect(ZH_TO_EN_PHONE['正在聆听… 上滑取消，可连续说话（点击完成）']).toBe(
      'Listening... swipe up to cancel (continuous dictation)',
    );
  });
});

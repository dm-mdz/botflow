import { readFileSync } from 'node:fs';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { pushRouter, TOPICS } from '../rpc/push_router';
import {
  formatDeviceFallbackMessage,
  VoiceSessionController,
} from '../components/chat/voice_session_controller';
import { mockRpcTransport } from './test_harness';

describe('BF-694 / BF-867: Desktop voice capture offloaded to C11 native capture (0 WebAudio/getUserMedia DSP in FE)', () => {
  afterEach(() => {
    mockRpcTransport(null);
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('V-1: Desktop VoiceSessionController invokes 5724 mode=desktop_mic with zero getUserMedia/AudioContext calls and surfaces device fallback notice', async () => {
    const gumSpy = vi.fn();
    const origMedia = navigator.mediaDevices;
    Object.defineProperty(navigator, 'mediaDevices', {
      configurable: true,
      value: { getUserMedia: gumSpy },
    });

    const startReqs: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
        startReqs.push(parsed.params ?? {});
        return {
          ok: true,
          result: {
            ok: true,
            session_id: 6941,
            effective_device: 'MacBook Pro Microphone',
            device_fallback_from: 'USB Mic',
          },
        };
      }
      if (req.method === 'voice.session.stop') {
        return { ok: true, result: { ok: true, session_id: 6941, flushing: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    try {
      const levels: number[] = [];
      const fallbacks: string[] = [];
      const ctrl = new VoiceSessionController({
        onLevel: (lvl) => levels.push(lvl),
        onDeviceFallback: (msg) => fallbacks.push(msg),
      });
      await ctrl.start({ convId: 694, language: 'zh', deviceName: 'USB Mic' });

      expect(gumSpy).not.toHaveBeenCalled();
      expect(startReqs[0]).toMatchObject({
        mode: 'desktop_mic',
        conv_id: 694,
        device_name: 'USB Mic',
      });
      expect(fallbacks).toEqual([formatDeviceFallbackMessage('USB Mic')]);

      await pushRouter.handleMessage({
        topic: TOPICS.TOPIC_VOICE,
        payload: { session_id: 6941, conv_id: 694, state: 'rec', level: 64, speech_active: true, seg_seq: 0, final_text: '', warn_code: 0, err_code: 0 },
      });
      expect(levels).toEqual([64]);

      await ctrl.stop();
      ctrl.destroy();
    } finally {
      Object.defineProperty(navigator, 'mediaDevices', { configurable: true, value: origMedia });
    }
  });

  it('V-2: Frontend voice production modules contain zero WebAudio ScriptProcessorNode / getUserMedia DSP', () => {
    const files = [
      'src/components/chat/voice_session_controller.ts',
      'src/components/chat/ComposerVoiceButton.svelte',
      'src/components/settings/settings/VoiceMicSelectorSection.svelte',
    ];
    for (const rel of files) {
      const src = readFileSync(path.resolve(process.cwd(), rel), 'utf8');
      expect(src, `${rel} must not use getUserMedia`).not.toContain('getUserMedia');
      expect(src, `${rel} must not use createScriptProcessor`).not.toContain('createScriptProcessor');
      expect(src, `${rel} must not use StreamingPcm16Resampler`).not.toContain('StreamingPcm16Resampler');
    }
  });
});

import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { VOICE_PAUSE_SHORT_MS } from '@botflow/core/state/voice';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { VoiceSessionController } from '../components/chat/voice_session_controller';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { mockRpcTransport } from './test_harness';

async function readRepoText(relFromUiRoot: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relFromUiRoot, 'utf-8');
}

function int16ToPcm16leBase64(samples: Int16Array): string {
  const bytes = new Uint8Array(samples.buffer, samples.byteOffset, samples.byteLength);
  let bin = '';
  for (let i = 0; i < bytes.length; i += 1) bin += String.fromCharCode(bytes[i]!);
  return btoa(bin);
}

function makeTonePcm16(sampleCount: number, amplitude = 12000): Int16Array {
  const out = new Int16Array(sampleCount);
  for (let i = 0; i < sampleCount; i += 1) {
    out[i] = Math.round(Math.sin(i * 0.14) * amplitude);
  }
  return out;
}

interface ShimHarness {
  posted: Array<{ id: string; method: string; params: Record<string, unknown> }>;
  emitChunk: (chunk: Record<string, unknown>) => void;
  resolveNative: (id: string, ok: boolean, result?: unknown, error?: string | null) => void;
  cleanup: () => void;
}

async function installRealTabletShim(
  onMessage: (msg: { id: string; method: string; params: Record<string, unknown> }, h: ShimHarness) => void,
): Promise<ShimHarness> {
  const shimSource = await readRepoText('../../clients/mobile_shells/bridge/bf_mobile_host_shim.js');
  const w = window as unknown as Record<string, unknown>;
  const origBfHost = window.bfHost;
  const origBoot = w.__BF_TABLET_BOOT__;
  const origWebkit = w.webkit;
  const posted: Array<{ id: string; method: string; params: Record<string, unknown> }> = [];

  const harness: ShimHarness = {
    posted,
    emitChunk(chunk) {
      const fn = w.__bfTabletNativeMicChunk as ((c: Record<string, unknown>) => void) | undefined;
      fn?.(chunk);
    },
    resolveNative(id, ok, result = { ok: true }, error = null) {
      const fn = w.__bfTabletNativeResolve as
        | ((reqId: string, success: boolean, res: unknown, err: string | null) => void)
        | undefined;
      fn?.(id, ok, result, error);
    },
    cleanup() {
      window.bfHost = origBfHost;
      if (origBoot === undefined) delete w.__BF_TABLET_BOOT__;
      else w.__BF_TABLET_BOOT__ = origBoot;
      if (origWebkit === undefined) delete w.webkit;
      else w.webkit = origWebkit;
      delete w.__bfTabletNativeResolve;
      delete w.__bfTabletNativeMicChunk;
      delete w.__bfTabletSetKeyboardInset;
      delete w.__bfTabletApplyCredentials;
    },
  };

  w.__BF_TABLET_BOOT__ = { hostPlatform: 'ipad' };
  w.webkit = {
    messageHandlers: {
      bfTabletBridge: {
        postMessage(raw: string) {
          const parsed = JSON.parse(raw) as { id: string; method: string; params: Record<string, unknown> };
          posted.push(parsed);
          onMessage(parsed, harness);
        },
      },
    },
  };

  // Run the real tablet host shim in window scope
  new Function(shimSource)();
  return harness;
}

describe('BF-636: iPad VPIO AGC + cleanup DSP, stop-tail flush & speaking animation parity', () => {
  const origBfHost = window.bfHost;

  beforeEach(() => {
    window.bfHost = undefined;
    draftsStore.clearAll();
    workspaceStore.bots = [];
    routerStore.activePane = 'chat';
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
    voiceAsrConfigStore.language = 'zh';
    voiceAsrConfigStore.formatBullets = false;
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
  });

  afterEach(() => {
    window.bfHost = origBfHost;
    mockRpcTransport(null);
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('keeps activeMicChunkCb alive until mic.stop resolves and forwards flushed tail to 5728 before 5725 stop (no tail truncation)', async () => {
    const tail80ms = int16ToPcm16leBase64(makeTonePcm16(1280)); // 80ms @ 16kHz
    let stopReqCount = 0;
    const pcmChunks: string[] = [];
    const rpcOrder: string[] = [];

    mockRpcTransport(async (req) => {
      rpcOrder.push(req.method);
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: 6361 } };
      if (req.method === 'voice.session.pcm') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { pcm_b64?: string } };
        pcmChunks.push(String(parsed.params?.pcm_b64 ?? ''));
        return { ok: true, result: { ok: true, accepted_bytes: 3200 } };
      }
      if (req.method === 'voice.session.stop') {
        setTimeout(() => {
          void pushRouter.handleMessage({
            topic: TOPICS.TOPIC_VOICE,
            payload: { session_id: 6361, conv_id: 0, state: 'idle', level: 0, speech_active: false, seg_seq: 1, final_text: '尾音完整', warn_code: 0, err_code: 0 },
          });
        }, 0);
        return { ok: true, result: { ok: true, session_id: 6361, flushing: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    const shim = await installRealTabletShim((msg, h) => {
      if (msg.method === 'mic.start') {
        expect(msg.params).toEqual({ sampleRate: 16000, frameMs: 100 });
        queueMicrotask(() => h.resolveNative(msg.id, true, { ok: true }));
      } else if (msg.method === 'mic.stop') {
        stopReqCount += 1;
        // Mirror Swift FIFO main-queue order: flush tail chunk FIRST, THEN resolve mic.stop!
        queueMicrotask(() => {
          h.emitChunk({
            pcm16leBase64: tail80ms,
            sampleRate: 16000,
            rmsLevel: 0.52,
            elapsedMs: 280,
            meterOnly: false,
          });
          h.resolveNative(msg.id, true, { ok: true });
        });
      }
    });
    delete (window.bfHost as Record<string, unknown>).nativeHttpRequest;

    try {
      const finals: string[] = [];
      const ctrl = new VoiceSessionController({
        onDeliver: (_cid, txt) => finals.push(txt),
      });

      await ctrl.start({ convId: 0, language: 'zh' });
      const chunk100ms = int16ToPcm16leBase64(makeTonePcm16(1600));
      shim.emitChunk({ pcm16leBase64: chunk100ms, sampleRate: 16000, rmsLevel: 0.48, elapsedMs: 100, meterOnly: false });
      shim.emitChunk({ pcm16leBase64: chunk100ms, sampleRate: 16000, rmsLevel: 0.55, elapsedMs: 200, meterOnly: false });

      await ctrl.stop();
      await ctrl.waitForTerminal(500);
      expect(stopReqCount).toBe(1);
      expect(pcmChunks).toEqual([chunk100ms, chunk100ms, tail80ms]);
      expect(finals).toEqual(['尾音完整']);

      // After mic.stop resolved, stray late chunks must be ignored cleanly
      shim.emitChunk({ pcm16leBase64: chunk100ms, sampleRate: 16000, rmsLevel: 0.6, elapsedMs: 400, meterOnly: false });
      expect(pcmChunks).toHaveLength(3);
      expect(rpcOrder).toContain('voice.session.stop');
      ctrl.destroy();
    } finally {
      shim.cleanup();
    }
  });

  it('preserves multi-segment pause-cut + trailing clause via TOPIC_VOICE(15) pushes (BF-867 core VAD)', async () => {
    expect(VOICE_PAUSE_SHORT_MS).toBe(1_400);
    const flush40ms = int16ToPcm16leBase64(makeTonePcm16(640));
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: 6362 } };
      if (req.method === 'voice.session.pcm') return { ok: true, result: { ok: true, accepted_bytes: 1280 } };
      if (req.method === 'voice.session.stop') {
        setTimeout(() => {
          void pushRouter.handleMessage({
            topic: TOPICS.TOPIC_VOICE,
            payload: { session_id: 6362, conv_id: 0, state: 'idle', level: 0, speech_active: false, seg_seq: 2, final_text: '尾句', warn_code: 0, err_code: 0 },
          });
        }, 0);
        return { ok: true, result: { ok: true, session_id: 6362, flushing: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    const shim = await installRealTabletShim((msg, h) => {
      if (msg.method === 'mic.start') {
        queueMicrotask(() => h.resolveNative(msg.id, true, { ok: true }));
      } else if (msg.method === 'mic.stop') {
        queueMicrotask(() => {
          h.emitChunk({ pcm16leBase64: flush40ms, sampleRate: 16000, rmsLevel: 0.4, elapsedMs: 2140, meterOnly: false });
          h.resolveNative(msg.id, true, { ok: true });
        });
      }
    });
    delete (window.bfHost as Record<string, unknown>).nativeHttpRequest;

    try {
      const finals: string[] = [];
      const ctrl = new VoiceSessionController({
        onDeliver: (_cid, txt) => finals.push(txt),
      });
      await ctrl.start({ convId: 0, language: 'zh' });

      // Core pushes auto pause-cut seg 1 while session remains active
      await pushRouter.handleMessage({
        topic: TOPICS.TOPIC_VOICE,
        payload: { session_id: 6362, conv_id: 0, state: 'rec', level: 45, speech_active: true, seg_seq: 1, final_text: '前半句', warn_code: 0, err_code: 0 },
      });
      expect(finals).toEqual(['前半句']);

      await ctrl.stop();
      await ctrl.waitForTerminal(500);
      expect(finals).toEqual(['前半句', '尾句']);
      ctrl.destroy();
    } finally {
      shim.cleanup();
    }
  });

  it('drives iPad ComposerBar speaking animation (is-active-level + is-voice-speaking) on 52ms meter ticks and transcribes flushed tail via 5728/5725 + TOPIC_VOICE(15)', async () => {
    const pcmChunks: string[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: 6363 } };
      if (req.method === 'voice.session.pcm') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { pcm_b64?: string } };
        pcmChunks.push(String(parsed.params?.pcm_b64 ?? ''));
        return { ok: true, result: { ok: true, accepted_bytes: 3200 } };
      }
      if (req.method === 'voice.session.stop') {
        setTimeout(() => {
          void pushRouter.handleMessage({
            topic: TOPICS.TOPIC_VOICE,
            payload: { session_id: 6363, conv_id: 6361, state: 'idle', level: 0, speech_active: false, seg_seq: 1, final_text: '你好完整一句', warn_code: 0, err_code: 0 },
          });
        }, 0);
        return { ok: true, result: { ok: true, session_id: 6363, flushing: true } };
      }
      return { ok: true, result: { items: [] } };
    });

    const tail100ms = int16ToPcm16leBase64(makeTonePcm16(1600));
    const shim = await installRealTabletShim((msg, h) => {
      if (msg.method === 'asr.probe') {
        queueMicrotask(() =>
          h.resolveNative(msg.id, true, {
            supported: false,
            engine: 'none',
            supportsStreamingPartial: false,
            supportsOffline: false,
            reason: 'TEST_BACKEND_PCM_PATH',
          }),
        );
      } else if (msg.method === 'mic.start') {
        queueMicrotask(() => h.resolveNative(msg.id, true, { ok: true }));
      } else if (msg.method === 'mic.stop') {
        queueMicrotask(() => {
          h.emitChunk({ pcm16leBase64: tail100ms, sampleRate: 16000, rmsLevel: 0.58, elapsedMs: 300, meterOnly: false });
          h.resolveNative(msg.id, true, { ok: true });
        });
      }
    });
    delete (window.bfHost as Record<string, unknown>).nativeHttpRequest;

    try {
      const view = render(ComposerBar, { convId: 6361 });
      await tick();
      const box = screen.getByTestId('composer-bar');
      const voiceBtn = screen.getByTestId('composer-voice-btn');
      const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;

      await fireEvent.click(voiceBtn);
      await waitFor(() => {
        expect(box.getAttribute('data-voice-phase')).toBe('listening');
        expect(voiceBtn.classList.contains('is-recording')).toBe(true);
      });
      expect(screen.getByTestId('composer-voice-wave').querySelectorAll('line').length).toBe(5);

      // Conversational iPad speech RMS (~0.43 normalized -> 43 >= SPEAKING_HIGH 12) lights up full speaking animation
      shim.emitChunk({ pcm16leBase64: '', sampleRate: 16000, rmsLevel: 0.43, elapsedMs: 52, meterOnly: true });
      await tick();
      expect(box.getAttribute('data-voice-phase')).toBe('speaking');
      expect(box.classList.contains('is-voice-speaking')).toBe(true);
      expect(voiceBtn.classList.contains('is-active-level')).toBe(true);
      expect(screen.getByTestId('composer-voice-status').textContent).toContain('正在收音');

      // 200ms captured + 100ms flushed on stop = 3 chunks forwarded via 5728
      const chunk100ms = int16ToPcm16leBase64(makeTonePcm16(1600));
      shim.emitChunk({ pcm16leBase64: chunk100ms, sampleRate: 16000, rmsLevel: 0.5, elapsedMs: 100, meterOnly: false });
      shim.emitChunk({ pcm16leBase64: chunk100ms, sampleRate: 16000, rmsLevel: 0.56, elapsedMs: 200, meterOnly: false });

      await fireEvent.click(voiceBtn);
      await waitFor(() => {
        expect(textarea.value).toBe('你好完整一句');
      });
      expect(pcmChunks).toHaveLength(3);
      view.unmount();
    } finally {
      shim.cleanup();
    }
  });

  it('BF-827 + T4-ISS-01/14 (S1229-063852 & S1229-0725): enforces input-only AVAudioEngine + AVAudioConverter + .spokenAudio, <=550L/<=845L LOC caps, AppleNativeAsrCore & flushTail:true FIFO contracts', async () => {
    const micSwift = await readRepoText('../../clients/mobile_shells/ios/Bridges/TabletMicBridge.swift');
    const vcSwift = await readRepoText('../../clients/mobile_shells/ios/TabletWebViewController.swift');

    // Old: TabletMicBridge <= 490L & mode: .measurement (BF-827 / BF821_833_FE_FIX_LLD_R3.md §5).
    // New: TabletMicBridge <= 550L & mode: .spokenAudio + AppleNativeAsrCore wiring.
    // Basis: Boss S1229-063852 (T4-ISS-01 quiet-speech attenuation fix) + Boss S1229-0725 (T4-ISS-14 AppleNativeAsrCore.swift).
    expect(micSwift.split(/\r?\n/).length).toBeLessThanOrEqual(550);
    expect(vcSwift.split(/\r?\n/).length).toBeLessThanOrEqual(845);

    // BF-827 replaces legacy VoIP VoiceProcessingIO Bus-0 hack with input-only AVAudioEngine + AVAudioConverter;
    // T4-ISS-01 switches .measurement -> .spokenAudio while keeping speaker & Bluetooth HFP/A2DP options intact.
    expect(micSwift).toContain('AVAudioEngine');
    expect(micSwift).toContain('AVAudioConverter');
    expect(micSwift).not.toContain('kAudioUnitSubType_VoiceProcessingIO');
    expect(micSwift).toContain('setCategory(.playAndRecord, mode: .spokenAudio');
    expect(micSwift).not.toContain('mode: .measurement');
    expect(micSwift).toContain('.defaultToSpeaker');
    expect(micSwift).toContain('.allowBluetooth');
    expect(micSwift).toContain('.allowBluetoothA2DP');
    expect(micSwift).toContain('AppleNativeAsrCore');
    expect(vcSwift).toContain('dispatchNativeAsrBridgeCall');

    // Route-change debounce retry, iOS 17+ recordPermission, native error relay, 1600-sample frames & stopCapture(flushTail:)
    expect(micSwift).toContain('routeChangeNotification');
    expect(micSwift).toContain('maxRouteRetries');
    expect(micSwift).toContain('AVAudioApplication.shared.recordPermission');
    expect(micSwift).toContain('frameSamples: Int = 1600');
    expect(micSwift).toContain('func stopCapture(flushTail: Bool = false');
    expect(vcSwift).toContain('__bfTabletNativeMicError');

    // TabletWebViewController async permission + stopCapture(flushTail: true) FIFO completion before resolveJS
    expect(vcSwift).toContain('TabletMicBridge.ensureRecordPermission');
    expect(vcSwift).toContain('micBridge.stopCapture(flushTail: true)');
    const flushIdx = vcSwift.indexOf('micBridge.stopCapture(flushTail: true)');
    const resolveIdx = vcSwift.indexOf('resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)', flushIdx);
    expect(flushIdx).toBeGreaterThan(-1);
    expect(resolveIdx).toBeGreaterThan(flushIdx);
  });
});

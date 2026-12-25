import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  int16ToPcm16leBase64,
  pcm16leBase64ToInt16,
  VOICE_PAUSE_TAIL_SAMPLES,
  VOICE_TARGET_SAMPLE_RATE,
  VoiceRecorderController,
  type VoiceSegmentPayload,
} from '../lib/voice-recorder';
import { sliceSegmentForCut } from '../lib/voice-vad-segmenter';
import { draftsStore } from '../stores/drafts.svelte';
import { routerStore } from '../stores/router.svelte';
import { voiceAsrConfigStore } from '../stores/voice_asr_config.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import ComposerBar from '../view/chat/ComposerBar.svelte';
import { mockRpcTransport } from './test_harness';

async function readRepoText(relFromUiRoot: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relFromUiRoot, 'utf-8');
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
  const shimSource = await readRepoText('../../tablet_shell/bridge/bf_tablet_host_shim.js');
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

  it('keeps activeMicChunkCb alive until mic.stop resolves and awaits nativeMicStop before final cut (no tail truncation)', async () => {
    const tail80ms = int16ToPcm16leBase64(makeTonePcm16(1280)); // 80ms @ 16kHz
    let stopReqCount = 0;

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

    try {
      const segs: VoiceSegmentPayload[] = [];
      const emptyReasons: string[] = [];
      const ctrl = new VoiceRecorderController({
        onSegment: (seg) => {
          segs.push(seg);
        },
        onEmptyAudio: (r) => {
          emptyReasons.push(r);
        },
      });

      await ctrl.start();
      // Only 200ms arrived before user taps Stop (below 250ms VOICE_MIN_RECORD_MS on its own!)
      const chunk100ms = int16ToPcm16leBase64(makeTonePcm16(1600));
      shim.emitChunk({ pcm16leBase64: chunk100ms, sampleRate: 16000, rmsLevel: 0.48, elapsedMs: 100, meterOnly: false });
      shim.emitChunk({ pcm16leBase64: chunk100ms, sampleRate: 16000, rmsLevel: 0.55, elapsedMs: 200, meterOnly: false });
      expect(ctrl.bufferedSamples).toBe(3200);

      await ctrl.stop();
      expect(stopReqCount).toBe(1);
      expect(emptyReasons).toEqual([]);
      expect(segs).toHaveLength(1);
      expect(segs[0]?.isFinal).toBe(true);
      expect(segs[0]?.durationMs).toBe(280);
      expect(pcm16leBase64ToInt16(segs[0]!.audioB64).length).toBe(4480); // 200ms + 80ms flushed tail

      // After mic.stop resolved, stray late chunks must be ignored cleanly
      shim.emitChunk({ pcm16leBase64: chunk100ms, sampleRate: 16000, rmsLevel: 0.6, elapsedMs: 400, meterOnly: false });
      expect(segs).toHaveLength(1);
    } finally {
      shim.cleanup();
    }
  });

  it('preserves a short trailing spoken clause after an auto pause-cut and keeps 100ms Yiwei pause tail', async () => {
    expect(VOICE_PAUSE_TAIL_SAMPLES).toBe(1_600);

    // Pause slice retains 100ms natural tail out of 900ms trailing silence
    const speechPlusSilence = new Int16Array(VOICE_TARGET_SAMPLE_RATE * 2); // 2.0s
    const sliced = sliceSegmentForCut(speechPlusSilence, 'pause', 900, VOICE_TARGET_SAMPLE_RATE);
    // 900ms silence (14400) - 100ms tail (1600) = 12800 trimmed -> 19200 kept (1.2s)
    expect(sliced.sendSamples.length).toBe(19_200);
    expect(sliced.nextCarry.length).toBe(0);

    const flush40ms = int16ToPcm16leBase64(makeTonePcm16(640));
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

    try {
      const segs: VoiceSegmentPayload[] = [];
      const ctrl = new VoiceRecorderController({
        onSegment: (seg) => {
          segs.push(seg);
        },
      });
      await ctrl.start();

      const speech100ms = int16ToPcm16leBase64(makeTonePcm16(1600));
      const silence100ms = int16ToPcm16leBase64(new Int16Array(1600));
      // 1.0s speech + 0.9s silence -> auto pause-cut seq=1
      for (let i = 0; i < 10; i += 1) {
        shim.emitChunk({ pcm16leBase64: speech100ms, sampleRate: 16000, rmsLevel: 0.5, elapsedMs: (i + 1) * 100, meterOnly: false });
      }
      for (let i = 0; i < 9; i += 1) {
        shim.emitChunk({ pcm16leBase64: silence100ms, sampleRate: 16000, rmsLevel: 0.01, elapsedMs: 1000 + (i + 1) * 100, meterOnly: false });
      }
      expect(segs).toHaveLength(1);
      expect(segs[0]?.isFinal).toBe(false);

      // User adds one quick 100ms final word + 40ms flushed tail on stop (140ms < 250ms standalone min)
      shim.emitChunk({ pcm16leBase64: speech100ms, sampleRate: 16000, rmsLevel: 0.52, elapsedMs: 2100, meterOnly: false });
      await ctrl.stop();

      expect(segs).toHaveLength(2);
      expect(segs[1]?.isFinal).toBe(true);
      expect(segs[1]?.durationMs).toBe(140);
    } finally {
      shim.cleanup();
    }
  });

  it('drives iPad ComposerBar speaking animation (is-active-level + is-voice-speaking) on 52ms meter ticks and transcribes flushed tail', async () => {
    const decodedLengths: number[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.asr.transcribe') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { audio_b64?: string } };
        const pcm = pcm16leBase64ToInt16(parsed.params?.audio_b64 ?? '');
        decodedLengths.push(pcm.length);
        return { ok: true, result: { ok: true, text: '你好完整一句', latency_ms: 15 } };
      }
      return { ok: true, result: { items: [] } };
    });

    const tail100ms = int16ToPcm16leBase64(makeTonePcm16(1600));
    const shim = await installRealTabletShim((msg, h) => {
      if (msg.method === 'mic.start') {
        queueMicrotask(() => h.resolveNative(msg.id, true, { ok: true }));
      } else if (msg.method === 'mic.stop') {
        queueMicrotask(() => {
          h.emitChunk({ pcm16leBase64: tail100ms, sampleRate: 16000, rmsLevel: 0.58, elapsedMs: 300, meterOnly: false });
          h.resolveNative(msg.id, true, { ok: true });
        });
      }
    });
    // Let mockRpcTransport intercept voice.asr.transcribe while mic uses the real tablet shim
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

      // Conversational iPad VPIO speech RMS (~0.43 normalized -> 43 >= SPEAKING_HIGH 12) lights up full speaking animation
      shim.emitChunk({ pcm16leBase64: '', sampleRate: 16000, rmsLevel: 0.43, elapsedMs: 52, meterOnly: true });
      await tick();
      expect(box.getAttribute('data-voice-phase')).toBe('speaking');
      expect(box.classList.contains('is-voice-speaking')).toBe(true);
      expect(voiceBtn.classList.contains('is-active-level')).toBe(true);
      expect(screen.getByTestId('composer-voice-status').textContent).toContain('正在收音');

      // 200ms captured + 100ms flushed on stop = 300ms (4800 samples)
      const chunk100ms = int16ToPcm16leBase64(makeTonePcm16(1600));
      shim.emitChunk({ pcm16leBase64: chunk100ms, sampleRate: 16000, rmsLevel: 0.5, elapsedMs: 100, meterOnly: false });
      shim.emitChunk({ pcm16leBase64: chunk100ms, sampleRate: 16000, rmsLevel: 0.56, elapsedMs: 200, meterOnly: false });

      await fireEvent.click(voiceBtn);
      await waitFor(() => {
        expect(textarea.value).toBe('你好完整一句');
      });
      expect(decodedLengths).toEqual([4800]);
      view.unmount();
    } finally {
      shim.cleanup();
    }
  });

  it('enforces iPad Swift 1:1 Afar_C direct CoreAudio VPIO + RemoteIO fallback, 48kHz DSP, lock-free SPSC & anti-UAF tail-flush contracts', async () => {
    const micSwift = await readRepoText('../../tablet_shell/ios/Bridges/TabletMicBridge.swift');
    const vcSwift = await readRepoText('../../tablet_shell/ios/TabletWebViewController.swift');

    expect(micSwift.split(/\r?\n/).length).toBeLessThanOrEqual(550);
    expect(vcSwift.split(/\r?\n/).length).toBeLessThanOrEqual(710);

    // 1:1 Afar_C AVAudioSession: .playAndRecord + .default + [.defaultToSpeaker, .allowBluetoothA2DP], 0 .allowBluetoothHFP, 0 .measurement
    expect(micSwift).not.toMatch(/mode:\s*\.measurement/);
    expect(micSwift).not.toContain('.allowBluetoothHFP');
    expect(micSwift).not.toContain('AVAudioEngine');
    expect(micSwift).not.toContain('AVAudioConverter');
    expect(micSwift).not.toContain('Synchronization');
    expect(micSwift).toContain('.defaultToSpeaker');
    expect(micSwift).toContain('.allowBluetoothA2DP');
    expect(micSwift).toContain('setCategory(.playAndRecord, mode: .default');

    // Direct CoreAudio VoiceProcessingIO + Bus 0 silence callback + RemoteIO fallback + VPIO properties
    expect(micSwift).toContain('kAudioUnitSubType_VoiceProcessingIO');
    expect(micSwift).toContain('kAudioUnitSubType_RemoteIO');
    expect(micSwift).toContain('unitRenderAction_OutputIsSilence');
    expect(micSwift).toContain('kAUVoiceIOProperty_BypassVoiceProcessing');
    expect(micSwift).toContain('kAUVoiceIOProperty_VoiceProcessingEnableAGC');
    expect(micSwift).toContain('kAUVoiceIOProperty_MuteOutput');
    expect(micSwift).toContain('kAUVoiceIOProperty_OtherAudioDuckingConfiguration');
    expect(micSwift).toContain('mDuckingLevel: .min');

    // Unmanaged MicRtContext + Darwin OSMemoryBarrier SPSC + 5-step anti-UAF teardown + guarded flushTail drain + 0 deinit queue sync
    expect(micSwift).toContain('MicRtContext');
    expect(micSwift).toContain('OSMemoryBarrier()');
    expect(micSwift).toContain('AudioOutputUnitStop(unit)');
    expect(micSwift).toContain('if flushTail { self.drainRingOnMicQueue(flushPartial: true) }');
    expect(micSwift).not.toMatch(/deinit\s*\{[\s\S]*?lifecycleQueue\.sync/);

    // 48kHz Afar unity-gain cleanup DSP (0.9896365f HPF + tanh 0.90/0.08) + Yiwei calcYiweiLevel + 3 session notifications
    expect(micSwift).toContain('hpfAlpha: Float = 0.9896365');
    expect(micSwift).toContain('limitThresh: Float = 0.90');
    expect(micSwift).toContain('limitHeadroom: Float = 0.08');
    expect(micSwift).toContain('tanhf(excess)');
    expect(micSwift).toContain('calcYiweiLevel');
    expect(micSwift).toContain('interruptionNotification');
    expect(micSwift).toContain('routeChangeNotification');
    expect(micSwift).toContain('mediaServicesWereResetNotification');
    expect(micSwift).toContain('frameSamples: Int = 1600');
    expect(micSwift).toContain('func stopCapture(flushTail: Bool = false');

    // TabletWebViewController async permission + stopCapture(flushTail: true) FIFO completion before resolveJS
    expect(vcSwift).toContain('TabletMicBridge.ensureRecordPermission');
    expect(vcSwift).toContain('micBridge.stopCapture(flushTail: true)');
    const flushIdx = vcSwift.indexOf('micBridge.stopCapture(flushTail: true)');
    const resolveIdx = vcSwift.indexOf('resolveJS(reqId: reqId, ok: true, result: ["ok": true], error: nil)', flushIdx);
    expect(flushIdx).toBeGreaterThan(-1);
    expect(resolveIdx).toBeGreaterThan(flushIdx);
  });
});

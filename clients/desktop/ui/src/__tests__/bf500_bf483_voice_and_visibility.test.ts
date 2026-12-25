import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { RPC_LINK_IDS } from '../gen/rpc.gen';
import { FRAME_FLAGS } from '../gen/wire.gen';
import {
  VOICE_MAX_TOTAL_MS,
  VOICE_TARGET_SAMPLE_RATE,
  VoiceRecorderController,
  downsampleFloat32ToInt16Pcm,
  int16ToPcm16leBase64,
  mapVoiceRecorderError,
  type VoiceSegmentPayload,
} from '../lib/voice-recorder';
import { catalogStore } from '../stores/catalog.svelte';
import { draftsStore } from '../stores/drafts.svelte';
import { routerStore } from '../stores/router.svelte';
import { voiceAsrConfigStore } from '../stores/voice_asr_config.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import ComposerBar from '../view/chat/ComposerBar.svelte';
import ComposerModelPopover from '../view/chat/ComposerModelPopover.svelte';
import ComposerVoiceButton from '../view/chat/ComposerVoiceButton.svelte';
import type { ComposerVendorCapability } from '../view/chat/composer-selection';
import PrefsSettingsPane from '../view/settings/PrefsSettingsPane.svelte';
import { mockRpcTransport } from './test_harness';

function decodeParams(bytes: Uint8Array): Record<string, unknown> {
  if (!bytes || bytes.byteLength === 0) return {};
  const parsed = JSON.parse(new TextDecoder().decode(bytes)) as { params?: Record<string, unknown> };
  return parsed.params ?? {};
}

interface FakeAudioEnv {
  emitPcmFrame: (amplitude: number, sampleCount?: number) => void;
  trackStop: ReturnType<typeof vi.fn>;
  ctxClose: ReturnType<typeof vi.fn>;
  restore: () => void;
}

function installFakeAudioEnv(sampleRate = 16_000): FakeAudioEnv {
  const origMediaDevices = navigator.mediaDevices;
  const origAudioCtx = window.AudioContext;
  const trackStop = vi.fn();
  const ctxClose = vi.fn(async () => undefined);
  let audioHandler: ((ev: AudioProcessingEvent) => void) | null = null;

  Object.defineProperty(navigator, 'mediaDevices', {
    configurable: true,
    value: {
      getUserMedia: vi.fn(async () => ({
        getTracks: () => [{ stop: trackStop }],
      })),
    },
  });

  class FakeAudioContext {
    sampleRate = sampleRate;
    state = 'running';
    destination = {};
    async resume() {}
    async close() {
      await ctxClose();
    }
    createMediaStreamSource() {
      return { connect: vi.fn(), disconnect: vi.fn() };
    }
    createScriptProcessor() {
      const node = {
        connect: vi.fn(),
        disconnect: vi.fn(),
        set onaudioprocess(fn: ((ev: AudioProcessingEvent) => void) | null) {
          audioHandler = fn;
        },
        get onaudioprocess() {
          return audioHandler;
        },
      };
      return node;
    }
    createGain() {
      return { gain: { value: 0 }, connect: vi.fn(), disconnect: vi.fn() };
    }
  }

  Object.defineProperty(window, 'AudioContext', {
    configurable: true,
    value: FakeAudioContext,
  });

  return {
    emitPcmFrame(amplitude: number, sampleCount = 4000) {
      const data = new Float32Array(sampleCount);
      data.fill(amplitude);
      audioHandler?.({
        inputBuffer: { getChannelData: () => data },
      } as unknown as AudioProcessingEvent);
    },
    trackStop,
    ctxClose,
    restore() {
      Object.defineProperty(navigator, 'mediaDevices', {
        configurable: true,
        value: origMediaDevices,
      });
      Object.defineProperty(window, 'AudioContext', {
        configurable: true,
        value: origAudioCtx,
      });
    },
  };
}

describe('BF-500 & BF-483: Voice ASR settings/recorder/composer & cross-device hidden model filtering', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    catalogStore.hiddenModelKeys = [];
    draftsStore.clear(8801);
    voiceAsrConfigStore.reset();
    routerStore.settingsOpen = false;
    routerStore.settingsTab = 'prefs';
  });

  it('BF-500 / BF-510: VoiceAsrSettingsCard collapses when disabled, auto-saves toggle, uses empty default local model, tucks secondary fields in advanced details, saves cloud API key via 5721 SENSITIVE without echoing plaintext, and tests 5722', async () => {
    const rpcLog: Array<{ method: string; linkId: number; flags: number; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      rpcLog.push({ method: req.method, linkId: req.linkId, flags: req.frameFlags, params });
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        return {
          ok: true,
          result: {
            enabled: false,
            mode: 'local',
            endpoint_url: 'http://127.0.0.1:8765/v1/audio/transcriptions',
            model: '',
            language: 'auto',
            format_bullets: true,
            has_api_key: false,
          },
        };
      }
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.set']) {
        return { ok: true, result: { ok: true, has_api_key: Boolean(params.api_key) } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.asr.test']) {
        return { ok: true, result: { ok: true, latency_ms: 42, message: 'ok' } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(PrefsSettingsPane);
    expect(screen.getByTestId('settings-prefs-pane')).toBeTruthy();
    expect(screen.getByTestId('settings-asr-card')).toBeTruthy();

    const enabledToggle = screen.getByTestId('settings-asr-enabled-toggle') as HTMLInputElement;
    await waitFor(() => {
      expect(rpcLog.some((c) => c.linkId === RPC_LINK_IDS['voice.asr.config.get'])).toBe(true);
      expect(enabledToggle.disabled).toBe(false);
    });

    // Disabled state collapses entire form body and shows subtle '已关闭' status
    expect(screen.getByTestId('settings-asr-off-badge').textContent).toContain('已关闭');
    expect(screen.queryByTestId('settings-asr-endpoint')).toBeNull();
    expect(screen.queryByTestId('settings-asr-save-btn')).toBeNull();

    // Flipping toggle ON immediately auto-saves via 5721 SENSITIVE with empty local model
    await fireEvent.click(enabledToggle);
    await waitFor(() => {
      const setCalls = rpcLog.filter((c) => c.linkId === RPC_LINK_IDS['voice.asr.config.set']);
      expect(setCalls.length).toBeGreaterThanOrEqual(1);
      expect(setCalls[0]?.flags).toBe(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);
      expect(setCalls[0]?.params).toMatchObject({
        enabled: true,
        mode: 'local',
        model: '',
      });
    });

    // Local mode keeps advanced details collapsed by default & model input empty
    const advEl = screen.getByTestId('settings-asr-advanced') as HTMLDetailsElement;
    expect(advEl.open).toBe(false);
    const modelInput = screen.getByTestId('settings-asr-model') as HTMLInputElement;
    expect(modelInput.value).toBe('');

    // Switch to cloud mode -> defaults model to whisper-1 & auto-opens advanced so API Key is accessible
    await fireEvent.click(screen.getByTestId('settings-asr-mode-cloud'));
    expect(advEl.open).toBe(true);
    expect(modelInput.value).toBe('whisper-1');
    const keyInput = screen.getByTestId('settings-asr-api-key') as HTMLInputElement;
    expect(keyInput.type).toBe('password');
    keyInput.value = 'sk-asr-secret-999';

    await fireEvent.click(screen.getByTestId('settings-asr-save-btn'));
    await waitFor(() => {
      const setCalls = rpcLog.filter((c) => c.linkId === RPC_LINK_IDS['voice.asr.config.set']);
      expect(setCalls.length).toBeGreaterThanOrEqual(2);
      expect(screen.getByTestId('settings-asr-feedback').textContent).toContain('语音输入配置已保存');
    });

    const setCalls = rpcLog.filter((c) => c.linkId === RPC_LINK_IDS['voice.asr.config.set']);
    const lastSetCall = setCalls[setCalls.length - 1];
    expect(lastSetCall).toBeDefined();
    expect(lastSetCall?.flags).toBe(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);
    expect(lastSetCall?.params).toMatchObject({
      enabled: true,
      mode: 'cloud',
      model: 'whisper-1',
      api_key: 'sk-asr-secret-999',
    });
    // Secret input must be wiped immediately and never echoed back into DOM
    expect(keyInput.value).toBe('');
    expect(keyInput.placeholder).toContain('已由内核保险箱托管');
    expect(view.container.textContent).not.toContain('sk-asr-secret-999');

    // Test connection via 5722
    await fireEvent.click(screen.getByTestId('settings-asr-test-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-feedback').textContent).toContain('连通 · 42ms');
    });
    expect(rpcLog.some((c) => c.linkId === RPC_LINK_IDS['voice.asr.test'])).toBe(true);
    view.unmount();
  });

  // BF-536 (04_w1_test_cases.md §0.2 approved expectation update):
  // Replaces single-shot 120s buffering with adaptive pause-cut (0.90s/0.75s) + 20s max-cut + silence timeout.
  it('BF-500 / BF-536: voice-recorder splits on adaptive pause & 20s ceiling with consume-and-trim, skips digital silence, and auto-stops after 120s idle silence', async () => {
    // 1. 16kHz PCM16LE downsample & base64 encoding
    const pcm2s = downsampleFloat32ToInt16Pcm(
      new Float32Array(VOICE_TARGET_SAMPLE_RATE * 2).fill(0.25),
      VOICE_TARGET_SAMPLE_RATE,
      VOICE_TARGET_SAMPLE_RATE,
    );
    expect(pcm2s.length).toBe(32_000);
    const b64_2s = int16ToPcm16leBase64(pcm2s);
    expect(b64_2s.length).toBeGreaterThan(80_000);

    // Error mapping
    expect(mapVoiceRecorderError(Object.assign(new Error('denied'), { name: 'NotAllowedError' }))).toContain('麦克风权限');
    expect(mapVoiceRecorderError(Object.assign(new Error('missing'), { name: 'NotFoundError' }))).toContain('未检测到');

    // 2. Adaptive pause split (<3s speech -> 0.90s pause) + 20s max cut (0.35s overlap) + 120s silence timeout
    vi.useFakeTimers();
    const audioEnv = installFakeAudioEnv(16_000);
    const segments: VoiceSegmentPayload[] = [];
    const emptyReasons: string[] = [];
    const autoStops: string[] = [];

    try {
      const ctrl = new VoiceRecorderController({
        onSegment: (seg) => {
          segments.push(seg);
        },
        onEmptyAudio: (reason) => {
          emptyReasons.push(reason);
        },
        onAutoStop: (reason) => {
          autoStops.push(reason);
        },
      });

      await ctrl.start();
      expect(ctrl.isRecording).toBe(true);

      // (a) Short utterance (~0.5s speech) + >=0.89s silence -> cuts seq=1 & keeps <=0.30s preroll
      audioEnv.emitPcmFrame(0.12, 4000);
      audioEnv.emitPcmFrame(0.12, 4000);
      for (let i = 0; i < 4; i += 1) audioEnv.emitPcmFrame(0.0001, 4000); // 1.0s silence
      expect(segments).toHaveLength(1);
      expect(segments[0]?.seq).toBe(1);
      expect(segments[0]?.isFinal).toBe(false);
      expect(ctrl.bufferedSamples).toBeLessThanOrEqual(4800);

      // (b) Continuous speech reaching 16s (64 * 0.25s, BF-679) -> forces seq=2 cut & keeps >=0.35s (5600 samples) overlap
      for (let i = 0; i < 64; i += 1) audioEnv.emitPcmFrame(0.1, 4000);
      expect(segments).toHaveLength(2);
      expect(segments[1]?.seq).toBe(2);
      expect(segments[1]?.durationMs).toBeGreaterThanOrEqual(16_000);
      expect(ctrl.bufferedSamples).toBeGreaterThanOrEqual(5600);
      expect(ctrl.isRecording).toBe(true);

      // (c) Advance clock 120s with no further speech -> auto-stops silently and cleans up hardware
      await vi.advanceTimersByTimeAsync(VOICE_MAX_TOTAL_MS + 250);
      expect(ctrl.isRecording).toBe(false);
      expect(autoStops).toEqual(['silence_timeout']);
      expect(audioEnv.trackStop).toHaveBeenCalledTimes(1);
      expect(audioEnv.ctxClose).toHaveBeenCalledTimes(1);

      // (d) Pure digital silence (muted mic) -> skips sending and notifies onEmptyAudio('silent')
      await ctrl.start();
      audioEnv.emitPcmFrame(0, 8000);
      await ctrl.stop();
      expect(segments).toHaveLength(2);
      expect(emptyReasons).toEqual(['silent']);
    } finally {
      audioEnv.restore();
    }
  });

  it('BF-500: ComposerVoiceButton prompts Settings when disabled, and inserts 5723 transcript at ComposerBar cursor without auto-sending', async () => {
    // 1. Disabled ASR -> shows tip and routes to Settings -> prefs
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        return { ok: true, result: { enabled: false } };
      }
      return { ok: true, result: { ok: true } };
    });
    const tipView = render(ComposerVoiceButton, { onInsertTranscript: () => {} });
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    const openBtn = await screen.findByTestId('composer-voice-open-settings');
    await fireEvent.click(openBtn);
    expect(routerStore.settingsOpen).toBe(true);
    expect(routerStore.settingsTab).toBe('prefs');
    tipView.unmount();
    voiceAsrConfigStore.reset();

    // 2. Enabled ASR inside ComposerBar -> transcribes via 5723 and inserts right at cursor without sending message
    const audioEnv = installFakeAudioEnv(16_000);
    const rpcMethods: string[] = [];
    mockRpcTransport(async (req) => {
      rpcMethods.push(req.method);
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        return { ok: true, result: { enabled: true, language: 'zh', format_bullets: false } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.asr.transcribe']) {
        const params = decodeParams(req.bodyBytes);
        expect(params.format).toBe('pcm16le');
        expect(params.sample_rate).toBe(16_000);
        return { ok: true, result: { ok: true, text: '语音插字', latency_ms: 18 } };
      }
      return { ok: true, result: { ok: true } };
    });

    workspaceStore.bots = [
      {
        id: 881,
        projId: 1,
        groupId: null,
        name: 'VoiceBot',
        role: '助手',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: false,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-1',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
    draftsStore.setText(8801, '前半句 后半句');

    try {
      const bar = render(ComposerBar, { convId: 8801, botId: 881 });
      const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
      // Allow BF-485 initial mount tick+rAF tail-cursor sync to complete first
      await new Promise((r) => setTimeout(r, 25));
      // Place cursor right after '前半句 ' (index 4)
      textarea.setSelectionRange(4, 4);

      // Start recording -> compact lit-up mic button (NO bloated timer capsule)
      await fireEvent.click(screen.getByTestId('composer-voice-btn'));
      await waitFor(() => {
        const btn = screen.getByTestId('composer-voice-btn');
        expect(btn.getAttribute('aria-pressed')).toBe('true');
        expect(btn.classList.contains('is-recording')).toBe(true);
      });
      expect(screen.queryByTestId('composer-voice-timer')).toBeNull();

      // Emit speech and stop recording to trigger final segment transcription
      audioEnv.emitPcmFrame(0.15, 8000);
      await fireEvent.click(screen.getByTestId('composer-voice-btn'));

      await waitFor(() => {
        expect(textarea.value).toBe('前半句 语音插字后半句');
      });
      expect(rpcMethods).toContain('voice.asr.transcribe');
      expect(rpcMethods).not.toContain('chat.msg.send');
      bar.unmount();
    } finally {
      audioEnv.restore();
    }
  });

  it('BF-483: catalogStore syncs hidden_model_keys via 7938 and ComposerModelPopover filters hidden models while preserving the active selection', async () => {
    let persistedHidden: string[] = ['claude:claude-haiku-4-5'];
    let failNextSet = false;
    const setPayloads: Array<Record<string, unknown>> = [];

    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['catalog.list']) {
        return {
          ok: true,
          result: {
            vendors: [{ id: 'claude', models_live: true, default_model: 'claude-sonnet-4-5' }],
            models: [
              { vendor: 'claude', id: 'claude-sonnet-4-5', display_name: 'Claude Sonnet 4.5' },
              { vendor: 'claude', id: 'claude-haiku-4-5', display_name: 'Claude Haiku 4.5' },
              { vendor: 'claude', id: 'claude-opus-4-1', display_name: 'Claude Opus 4.1' },
            ],
            hidden_model_keys: persistedHidden,
          },
        };
      }
      if (req.linkId === RPC_LINK_IDS['catalog.hidden_models.set']) {
        const params = decodeParams(req.bodyBytes);
        setPayloads.push(params);
        if (failNextSet) {
          return { ok: false, error: { code: -1, name: 'ERR_IO', message: 'save failed' } };
        }
        persistedHidden = Array.isArray(params.keys)
          ? params.keys.map(String)
          : [];
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { items: [], harnesses: [] } };
    });

    await catalogStore.refreshCatalog();
    expect(catalogStore.hiddenModelKeys).toEqual(['claude:claude-haiku-4-5']);
    expect(catalogStore.isModelVisible('claude', 'claude-haiku-4-5')).toBe(false);
    expect(catalogStore.isModelVisible('claude', 'claude-sonnet-4-5')).toBe(true);

    // Hide currently selected model claude-sonnet-4-5 via 7938 catalog.hidden_models.set
    await catalogStore.setModelVisible('claude', 'claude-sonnet-4-5', false);
    expect(setPayloads[0]).toEqual({
      keys: ['claude:claude-haiku-4-5', 'claude:claude-sonnet-4-5'],
    });
    expect(catalogStore.isModelVisible('claude', 'claude-sonnet-4-5')).toBe(false);

    // Failed 7938 write rolls back optimistic state
    failNextSet = true;
    await expect(catalogStore.setModelVisible('claude', 'claude-opus-4-1', false)).rejects.toThrow();
    expect(catalogStore.isModelVisible('claude', 'claude-opus-4-1')).toBe(true);
    failNextSet = false;

    const claudeCap: ComposerVendorCapability = {
      id: 'claude',
      label: 'Claude',
      shortLabel: 'Claude',
      reserved: false,
      exeAvailable: true,
      modelsLive: true,
      models: ['claude-sonnet-4-5', 'claude-haiku-4-5', 'claude-opus-4-1'],
      modelLabels: {
        'claude-sonnet-4-5': 'Claude Sonnet 4.5',
        'claude-haiku-4-5': 'Claude Haiku 4.5',
        'claude-opus-4-1': 'Claude Opus 4.1',
      },
      defaultModel: 'claude-sonnet-4-5',
      reasoningTiers: ['medium', 'high'],
      defaultTier: 'medium',
      permModes: [],
      defaultPermMode: 'default',
      supportsFast: false,
      capAudio: false,
    };

    // Popover hides non-selected claude-haiku-4-5, keeps visible claude-opus-4-1,
    // AND preserves currently selected claude-sonnet-4-5 with '已隐藏' badge so selection never dangles!
    const pop = render(ComposerModelPopover, {
      open: true,
      catalog: [claudeCap],
      currentVendor: claudeCap,
      selectedVendor: 'claude',
      selectedModel: 'claude-sonnet-4-5',
      selectedTier: 'medium',
      onPickModel: () => {},
    });
    expect(screen.queryByTestId('composer-model-item-claude-claude-haiku-4-5')).toBeNull();
    expect(screen.getByTestId('composer-model-item-claude-claude-opus-4-1')).toBeTruthy();
    const curBtn = screen.getByTestId('composer-model-item-claude-claude-sonnet-4-5');
    expect(curBtn).toBeTruthy();
    expect(screen.getByTestId('composer-model-hidden-badge').textContent?.trim()).toBe('已隐藏');
    pop.unmount();

    // When all models are hidden and selectedModel is not in the vendor's list, shows all-hidden guidance
    catalogStore.hiddenModelKeys = [
      'claude:claude-sonnet-4-5',
      'claude:claude-haiku-4-5',
      'claude:claude-opus-4-1',
    ];
    const emptyPop = render(ComposerModelPopover, {
      open: true,
      catalog: [claudeCap],
      currentVendor: claudeCap,
      selectedVendor: 'codex',
      selectedModel: 'gpt-6.2-sol',
      selectedTier: 'medium',
      onPickModel: () => {},
    });
    expect(screen.getByTestId('composer-model-all-hidden').textContent).toContain('所有模型均已隐藏');
    emptyPop.unmount();
  });
});

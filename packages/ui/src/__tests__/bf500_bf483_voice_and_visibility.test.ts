import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { RPC_LINK_IDS } from '@botflow/core/protocol';
import { FRAME_FLAGS } from '@botflow/core/protocol';
import {
  VOICE_ERR_EMPTY,
  VOICE_ERR_MIC_BUSY,
  VOICE_ERR_MIC_PERM,
  VOICE_PAUSE_LONG_MS,
  VOICE_PAUSE_SHORT_MS,
} from '@botflow/core/state/voice';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { mapVoiceError, VoiceSessionController } from '../components/chat/voice_session_controller';
import { catalogStore } from '../bindings/catalog.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import ComposerModelPopover from '../components/chat/ComposerModelPopover.svelte';
import ComposerVoiceButton from '../components/chat/ComposerVoiceButton.svelte';
import type { ComposerVendorCapability } from '../components/chat/composer_selection';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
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

  // BF-536 + BF-867: DSP/VAD/silence-timeout offloaded to C11 core via 5724..5726 + TOPIC_VOICE(15).
  it('BF-500 / BF-536 / BF-867: VoiceSessionController maps core voice errors, tracks multi-segment TOPIC_VOICE(15) pushes, and surfaces empty-audio/silence_timeout cleanly', async () => {
    expect(VOICE_PAUSE_SHORT_MS).toBe(1400);
    expect(VOICE_PAUSE_LONG_MS).toBe(1200);
    expect(mapVoiceError(VOICE_ERR_MIC_PERM)).toContain('麦克风权限');
    expect(mapVoiceError(VOICE_ERR_MIC_BUSY)).toContain('占用');
    expect(mapVoiceError(VOICE_ERR_EMPTY)).toContain('未检测到清晰人声');

    const finals: string[] = [];
    const hints: string[] = [];
    const autoStops: string[] = [];
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.session.start']) {
        return { ok: true, result: { ok: true, session_id: 5001 } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.session.stop']) {
        return { ok: true, result: { ok: true, session_id: 5001, state: 'asr' } };
      }
      return { ok: true, result: { ok: true } };
    });

    const ctrl = new VoiceSessionController({
      onDeliver: (_cid, txt) => finals.push(txt),
      onHint: (msg) => hints.push(msg),
      onAutoStop: (reason) => autoStops.push(reason),
    });

    await ctrl.start({ convId: 8801, language: 'zh', formatBullets: true });
    expect(ctrl.isRecording).toBe(true);

    // Core pushes seg 1 + seg 2 + silence_timeout terminal idle
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: 5001, conv_id: 8801, state: 'rec', level: 42, speech_active: true, seg_seq: 1, final_text: '第一句', warn_code: 0, err_code: 0 },
    });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: 5001, conv_id: 8801, state: 'idle', level: 0, speech_active: false, seg_seq: 2, final_text: '第二句', warn_code: 'SILENCE_TIMEOUT', err_code: 0 },
    });
    expect(finals).toEqual(['第一句', '第二句']);
    expect(autoStops).toEqual(['silence_timeout']);
    expect(ctrl.isRecording).toBe(false);

    // Pure silence -> core pushes VOICE_ERR_EMPTY (-206008)
    hints.length = 0;
    await ctrl.start({ convId: 8801, language: 'zh', formatBullets: true });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: 5001, conv_id: 8801, state: 'idle', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 0, err_code: VOICE_ERR_EMPTY },
    });
    expect(hints.some((h) => h.includes('未检测到清晰人声'))).toBe(true);
    expect(ctrl.isRecording).toBe(false);
    ctrl.destroy();
  });

  it('BF-500 / BF-867: ComposerVoiceButton prompts Settings when disabled, and inserts TOPIC_VOICE(15) final_text at ComposerBar cursor without auto-sending', async () => {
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

    // 2. Enabled ASR inside ComposerBar -> 5724/5725 + TOPIC_VOICE(15) inserts right at cursor without sending message
    const rpcMethods: string[] = [];
    mockRpcTransport(async (req) => {
      rpcMethods.push(req.method);
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        return { ok: true, result: { enabled: true, language: 'zh', format_bullets: false } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.session.start']) {
        const params = decodeParams(req.bodyBytes);
        expect(params.mode).toBe('desktop_mic');
        return { ok: true, result: { ok: true, session_id: 5002 } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.session.stop']) {
        setTimeout(() => {
          void pushRouter.handleMessage({
            topic: TOPICS.TOPIC_VOICE,
            payload: { session_id: 5002, conv_id: 8801, state: 'idle', level: 0, speech_active: false, seg_seq: 1, final_text: '语音插字', warn_code: 0, err_code: 0 },
          });
        }, 0);
        return { ok: true, result: { ok: true, session_id: 5002, flushing: true } };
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

    // Stop recording to trigger 5725 + TOPIC_VOICE(15) final_text
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));

    await waitFor(() => {
      expect(textarea.value).toBe('前半句 语音插字后半句');
    });
    expect(rpcMethods).toContain('voice.session.start');
    expect(rpcMethods).toContain('voice.session.stop');
    expect(rpcMethods).not.toContain('chat.msg.send');
    bar.unmount();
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

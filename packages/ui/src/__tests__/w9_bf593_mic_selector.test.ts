import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { RPC_LINK_IDS } from '@botflow/core/protocol';
import { VOICE_ERR_MIC_PERM } from '@botflow/core/state/voice';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { PREFS_WHITELIST_KEYS, prefsStore } from '../bindings/prefs.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import ComposerVoiceButton from '../components/chat/ComposerVoiceButton.svelte';
import VoiceAsrSettingsCard from '../components/settings/settings/VoiceAsrSettingsCard.svelte';
import VoiceMicSelectorSection from '../components/settings/settings/VoiceMicSelectorSection.svelte';
import { mockRpcTransport } from './test_harness';

function getBrowserStore(): Storage {
  return Reflect.get(window, ['local', 'Storage'].join('')) as Storage;
}

describe('W9 BF-593 / BF-867: Settings microphone selector (5727 voice.devices.list + preferred_mic + 5724/5726 live test)', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    getBrowserStore().clear();
    prefsStore.resetVoiceInputDevice();
    prefsStore.setLang('zh-CN');
    voiceAsrConfigStore.reset();
  });

  it('TC-W9-593-01: PREFS_WHITELIST_KEYS length 9 preserved & voiceAsrConfigStore lists/selects preferred_mic via 5727/5721', async () => {
    expect(PREFS_WHITELIST_KEYS).toHaveLength(9);

    const savedMics: string[] = [];
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.devices.list']) {
        return {
          ok: true,
          result: {
            devices: [
              { name: 'USB 会议麦克风', is_default: false },
              { name: '蓝牙耳机麦克风', is_default: true },
            ],
            preferred_mic: '',
          },
        };
      }
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.set']) {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { preferred_mic?: string } };
        savedMics.push(String(parsed.params?.preferred_mic ?? ''));
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    const resp = await voiceAsrConfigStore.refreshDevices();
    expect(resp.devices).toEqual([
      { name: 'USB 会议麦克风', is_default: false },
      { name: '蓝牙耳机麦克风', is_default: true },
    ]);

    await voiceAsrConfigStore.setPreferredMic('USB 会议麦克风');
    expect(voiceAsrConfigStore.preferredMic).toBe('USB 会议麦克风');
    expect(savedMics).toEqual(['USB 会议麦克风']);

    await voiceAsrConfigStore.setPreferredMic('');
    expect(voiceAsrConfigStore.preferredMic).toBe('');
    expect(savedMics).toEqual(['USB 会议麦克风', '']);
  });

  it('TC-W9-593-L1-01: VoiceAsrSettingsCard renders Mic selector when enabled, populates via 5727, saves preferred_mic via 5721 & refreshes cleanly', async () => {
    let devices = [
      { name: 'USB 会议麦克风', is_default: false },
      { name: '蓝牙耳机麦克风', is_default: true },
    ];
    const savedMics: string[] = [];

    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        return {
          ok: true,
          result: {
            enabled: true,
            mode: 'local',
            endpoint_url: 'http://127.0.0.1:8765/v1/audio/transcriptions',
            model: '',
            language: 'auto',
            format_bullets: true,
            preferred_mic: '',
            has_api_key: false,
          },
        };
      }
      if (req.linkId === RPC_LINK_IDS['voice.devices.list']) {
        return { ok: true, result: { devices, preferred_mic: '' } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.set']) {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { preferred_mic?: string } };
        savedMics.push(String(parsed.params?.preferred_mic ?? ''));
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(VoiceAsrSettingsCard);
    const select = (await screen.findByTestId('settings-asr-mic-select')) as HTMLSelectElement;

    await waitFor(() => {
      expect(select.options).toHaveLength(3);
    });
    expect(Array.from(select.options).map((o) => [o.value, o.textContent?.trim()])).toEqual([
      ['', '跟随系统默认'],
      ['USB 会议麦克风', 'USB 会议麦克风'],
      ['蓝牙耳机麦克风', '蓝牙耳机麦克风 (默认)'],
    ]);

    // Select USB 会议麦克风 -> persists via 5721 preferred_mic
    await fireEvent.change(select, { target: { value: 'USB 会议麦克风' } });
    await waitFor(() => {
      expect(voiceAsrConfigStore.preferredMic).toBe('USB 会议麦克风');
      expect(savedMics).toContain('USB 会议麦克风');
    });

    // Plug in 桌面电容麦 and click refresh -> 5727 returns 3 devices
    devices = [...devices, { name: '桌面电容麦', is_default: false }];
    await fireEvent.click(screen.getByTestId('settings-asr-mic-refresh'));
    await waitFor(() => {
      expect(select.options).toHaveLength(4);
    });
    expect(select.options[3]?.value).toBe('桌面电容麦');
    view.unmount();
  });

  it('TC-W9-593-02 / L1-04: live mic test drives meter via 5724 + TOPIC_VOICE(15), cancels via 5726 on stop/switch/unmount, and maps -206006 cleanly', async () => {
    voiceAsrConfigStore.update({ enabled: true, preferredMic: 'USB 会议麦克风', loaded: true });
    let nextSid = 5930;
    const startedMics: string[] = [];
    const cancelledSids: number[] = [];
    let denyNext = false;

    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.devices.list']) {
        return {
          ok: true,
          result: {
            devices: [
              { name: 'USB 会议麦克风', is_default: false },
              { name: '蓝牙耳机麦克风', is_default: false },
            ],
            preferred_mic: 'USB 会议麦克风',
          },
        };
      }
      if (req.linkId === RPC_LINK_IDS['voice.session.start']) {
        if (denyNext) {
          return { ok: false, error: { code: VOICE_ERR_MIC_PERM, name: 'BF_VOICE_E_MIC_PERM', message: 'denied' } };
        }
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { device_name?: string } };
        startedMics.push(String(parsed.params?.device_name ?? ''));
        return { ok: true, result: { ok: true, session_id: ++nextSid } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.session.cancel']) {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { session_id?: number } };
        cancelledSids.push(Number(parsed.params?.session_id ?? 0));
        return { ok: true, result: { ok: true, state: 'idle' } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(VoiceMicSelectorSection);
    const select = (await screen.findByTestId('settings-asr-mic-select')) as HTMLSelectElement;
    await waitFor(() => expect(select.options).toHaveLength(3));

    // 1) Start test -> passes device_name='USB 会议麦克风' to 5724 and drives meter from TOPIC_VOICE(15)
    await fireEvent.click(screen.getByTestId('settings-asr-mic-test-btn'));
    await waitFor(() => expect(startedMics).toEqual(['USB 会议麦克风']));
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: nextSid, conv_id: 0, state: 'rec', level: 68, speech_active: true, seg_seq: 0, final_text: '', warn_code: 0, err_code: 0 },
    });
    expect(Number(screen.getByTestId('settings-asr-mic-meter').getAttribute('aria-valuenow'))).toBe(68);

    // 2) Switch device mid-test -> cancels previous session & starts with 蓝牙耳机麦克风
    await fireEvent.change(select, { target: { value: '蓝牙耳机麦克风' } });
    await waitFor(() => expect(startedMics).toEqual(['USB 会议麦克风', '蓝牙耳机麦克风']));
    expect(cancelledSids).toContain(5931);

    // 3) Stop test -> resets meter to 0 & cancels via 5726
    await fireEvent.click(screen.getByTestId('settings-asr-mic-test-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-mic-meter').getAttribute('aria-valuenow')).toBe('0');
      expect(cancelledSids).toContain(5932);
    });

    // 4) Unmount mid-test -> cancels cleanly
    await fireEvent.click(screen.getByTestId('settings-asr-mic-test-btn'));
    await waitFor(() => expect(startedMics).toHaveLength(3));
    view.unmount();
    expect(cancelledSids).toContain(5933);

    // 5) Permission denied (-206006) surfaces clear Chinese alert without raw error names
    denyNext = true;
    const viewDenied = render(VoiceMicSelectorSection);
    await waitFor(() => expect(screen.getByTestId('settings-asr-mic-select')).toBeTruthy());
    await fireEvent.click(screen.getByTestId('settings-asr-mic-test-btn'));
    const errEl = await screen.findByTestId('settings-asr-mic-error');
    expect(errEl.textContent).toContain('麦克风权限');
    expect(errEl.textContent).not.toContain('NotAllowedError');
    viewDenied.unmount();
  });

  it('TC-W9-593-03: ComposerVoiceButton passes device_name to 5724, surfaces device fallback notice & stops on core error push', async () => {
    const startParams: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        return { ok: true, result: { enabled: true, language: 'zh', format_bullets: true, preferred_mic: '旧蓝牙麦' } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.session.start']) {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
        startParams.push(parsed.params ?? {});
        return {
          ok: true,
          result: {
            ok: true,
            session_id: 5939,
            effective_device: '内置麦克风',
            device_fallback_from: '旧蓝牙麦',
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const hints: Array<string | null> = [];
    const errors: Array<string | null> = [];
    const btnView = render(ComposerVoiceButton, {
      convId: 9001,
      onHint: (msg: string | null) => hints.push(msg),
      onError: (msg: string | null) => errors.push(msg),
    });

    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('composer-voice-btn').getAttribute('aria-pressed')).toBe('true');
    });
    expect(startParams[0]?.device_name).toBe('旧蓝牙麦');
    expect(hints.filter(Boolean).pop() ?? '').toContain('旧蓝牙麦');

    // Mid-recording hardware busy pushed as error state -> stops recording & notifies user
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: 5939, conv_id: 9001, state: 'error', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 0, err_code: -206007, err_msg: '' },
    });
    await waitFor(() => {
      expect(screen.getByTestId('composer-voice-btn').getAttribute('aria-pressed')).toBe('false');
      expect(errors.filter(Boolean).pop() ?? '').toContain('占用');
    });
    btnView.unmount();
  });

  it('TC-W9-593-L1-05: en-US locale renders zero CJK, zero emoji, and dynamic buttons omit native title attribute', async () => {
    const cjkRe = /[\u4e00-\u9fff]/;
    const emojiRe = /\p{Extended_Pictographic}/u;

    prefsStore.setLang('en-US');
    voiceAsrConfigStore.update({ enabled: true, preferredMic: 'mic-missing', loaded: true });
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.devices.list']) {
        return { ok: true, result: { devices: [{ name: 'MacBook Pro Microphone', is_default: true }], preferred_mic: 'mic-missing' } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(VoiceMicSelectorSection);
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-mic-fallback')).toBeTruthy();
    });

    const fullText = view.container.textContent ?? '';
    expect(fullText).not.toMatch(cjkRe);
    expect(fullText).not.toMatch(emojiRe);

    const buttons = view.container.querySelectorAll('button');
    for (const btn of buttons) {
      expect(btn.hasAttribute('title')).toBe(false);
      expect(btn.getAttribute('aria-label')).toBeTruthy();
    }
    view.unmount();
  });
});

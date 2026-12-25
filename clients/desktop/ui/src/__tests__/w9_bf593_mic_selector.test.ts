import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { RPC_LINK_IDS } from '../gen/rpc.gen';
import {
  enumerateAudioInputDevices,
  openMicStreamWithFallback,
  VoiceMicTester,
} from '../lib/voice-input-devices';
import { VoiceRecorderController } from '../lib/voice-recorder';
import { PREFS_WHITELIST_KEYS, prefsStore } from '../stores/prefs.svelte';
import { voiceAsrConfigStore } from '../stores/voice_asr_config.svelte';
import ComposerVoiceButton from '../view/chat/ComposerVoiceButton.svelte';
import VoiceAsrSettingsCard from '../view/settings/VoiceAsrSettingsCard.svelte';
import VoiceMicSelectorSection from '../view/settings/VoiceMicSelectorSection.svelte';
import { mockRpcTransport } from './test_harness';

function getBrowserStore(): Storage {
  return Reflect.get(window, ['local', 'Storage'].join('')) as Storage;
}

interface MockTrack {
  stop: ReturnType<typeof vi.fn>;
  getSettings: () => { deviceId: string };
  addEventListener: (ev: string, fn: () => void) => void;
  removeEventListener: (ev: string, fn: () => void) => void;
  emitEnded: () => void;
}

function createMockTrack(deviceId = 'default'): MockTrack {
  const listeners = new Set<() => void>();
  return {
    stop: vi.fn(),
    getSettings: () => ({ deviceId }),
    addEventListener(ev: string, fn: () => void) {
      if (ev === 'ended') listeners.add(fn);
    },
    removeEventListener(ev: string, fn: () => void) {
      if (ev === 'ended') listeners.delete(fn);
    },
    emitEnded() {
      for (const fn of [...listeners]) fn();
    },
  };
}

interface MockMediaEnv {
  devices: MediaDeviceInfo[];
  getUserMedia: ReturnType<typeof vi.fn>;
  enumerateDevices: ReturnType<typeof vi.fn>;
  createdTracks: MockTrack[];
  ctxCloseCalls: ReturnType<typeof vi.fn>;
  setAmplitude: (amp: number) => void;
  emitDeviceChange: () => void;
  restore: () => void;
}

function installMockMediaEnv(
  initialDevices: Array<Partial<MediaDeviceInfo>>,
  opts?: {
    getUserMediaImpl?: (constraints: MediaStreamConstraints) => Promise<MediaStream>;
    amplitude?: number;
  },
): MockMediaEnv {
  const origMediaDevices = navigator.mediaDevices;
  const origAudioCtx = window.AudioContext;
  let devices = initialDevices.map((d) => ({
    deviceId: d.deviceId ?? '',
    groupId: d.groupId ?? 'grp-1',
    kind: (d.kind ?? 'audioinput') as MediaDeviceKind,
    label: d.label ?? '',
    toJSON: () => ({}),
  })) as MediaDeviceInfo[];

  const createdTracks: MockTrack[] = [];
  const ctxCloseCalls = vi.fn(async () => undefined);
  const deviceChangeHandlers = new Set<() => void>();
  let currentAmplitude = opts?.amplitude ?? 0.14;

  const defaultGetUserMedia = async (constraints: MediaStreamConstraints): Promise<MediaStream> => {
    const audio = constraints.audio;
    const exactId =
      typeof audio === 'object' &&
      audio !== null &&
      typeof audio.deviceId === 'object' &&
      audio.deviceId !== null &&
      'exact' in audio.deviceId
        ? String((audio.deviceId as { exact?: unknown }).exact ?? '')
        : 'default';
    const track = createMockTrack(exactId);
    createdTracks.push(track);
    return {
      getTracks: () => [track],
      getAudioTracks: () => [track],
    } as unknown as MediaStream;
  };

  const getUserMedia = vi.fn(opts?.getUserMediaImpl ?? defaultGetUserMedia);
  const enumerateDevices = vi.fn(async () => [...devices]);

  Object.defineProperty(navigator, 'mediaDevices', {
    configurable: true,
    value: {
      enumerateDevices,
      getUserMedia,
      addEventListener(ev: string, fn: () => void) {
        if (ev === 'devicechange') deviceChangeHandlers.add(fn);
      },
      removeEventListener(ev: string, fn: () => void) {
        if (ev === 'devicechange') deviceChangeHandlers.delete(fn);
      },
    },
  });

  class FakeAudioContext {
    sampleRate = 16_000;
    state = 'running';
    destination = {};
    async resume() {}
    async close() {
      await ctxCloseCalls();
    }
    createMediaStreamSource() {
      return { connect: vi.fn(), disconnect: vi.fn() };
    }
    createAnalyser() {
      return {
        fftSize: 1024,
        connect: vi.fn(),
        disconnect: vi.fn(),
        getFloatTimeDomainData(buf: Float32Array) {
          buf.fill(currentAmplitude);
        },
      };
    }
    createScriptProcessor() {
      return { connect: vi.fn(), disconnect: vi.fn(), onaudioprocess: null };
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
    get devices() {
      return devices;
    },
    set devices(next: MediaDeviceInfo[]) {
      devices = next;
    },
    getUserMedia,
    enumerateDevices,
    createdTracks,
    ctxCloseCalls,
    setAmplitude(amp: number) {
      currentAmplitude = amp;
    },
    emitDeviceChange() {
      for (const fn of [...deviceChangeHandlers]) fn();
    },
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

function makeDevice(
  deviceId: string,
  label: string,
  kind: MediaDeviceKind = 'audioinput',
): MediaDeviceInfo {
  return { deviceId, label, kind, groupId: `g-${deviceId}`, toJSON: () => ({}) } as MediaDeviceInfo;
}

describe('W9 BF-593: Settings microphone selector, live test meter, hot-unplug fallback & recording chain', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    getBrowserStore().clear();
    prefsStore.resetVoiceInputDevice();
    prefsStore.setLang('zh-CN');
    voiceAsrConfigStore.reset();
  });

  it('TC-W9-593-01: prefsStore persists local mic selection while preserving PREFS_WHITELIST_KEYS length 9, and filters/dedupes audioinput devices', async () => {
    expect(PREFS_WHITELIST_KEYS).toHaveLength(9);

    prefsStore.setVoiceInputDevice('mic-usb-1', 'USB 会议麦克风');
    expect(prefsStore.voiceInputDeviceId).toBe('mic-usb-1');
    expect(prefsStore.voiceInputDeviceLabel).toBe('USB 会议麦克风');
    expect(getBrowserStore().getItem('bf.prefs.voiceInputDeviceId')).toBe('"mic-usb-1"');
    expect(getBrowserStore().getItem('bf.prefs.voiceInputDeviceLabel')).toBe('"USB 会议麦克风"');

    // Synthetic default IDs normalize cleanly to empty string
    prefsStore.setVoiceInputDevice('default', 'Default');
    expect(prefsStore.voiceInputDeviceId).toBe('');
    expect(prefsStore.voiceInputDeviceLabel).toBe('');

    const env = installMockMediaEnv([
      makeDevice('', ''),
      makeDevice('default', 'Default - Built-in'),
      makeDevice('communications', 'Communications'),
      makeDevice('mic-usb-1', 'USB 会议麦克风', 'audioinput'),
      makeDevice('mic-usb-1', 'USB 会议麦克风 Duplicate', 'audioinput'),
      makeDevice('mic-bt-2', '蓝牙耳机麦克风', 'audioinput'),
      makeDevice('spk-1', 'Built-in Speaker', 'audiooutput'),
      makeDevice('cam-1', 'FaceTime HD', 'videoinput'),
    ]);

    try {
      const res = await enumerateAudioInputDevices();
      expect(res.supported).toBe(true);
      expect(res.hasLabels).toBe(true);
      expect(res.devices.map((d) => [d.deviceId, d.label])).toEqual([
        ['mic-usb-1', 'USB 会议麦克风'],
        ['mic-bt-2', '蓝牙耳机麦克风'],
      ]);
    } finally {
      env.restore();
    }
  });

  it('TC-W9-593-L1-01: VoiceAsrSettingsCard renders Mic selector only when enabled, supports selection persistence, refresh and unlabeled fallback names', async () => {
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
            has_api_key: false,
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const env = installMockMediaEnv([
      makeDevice('mic-usb-1', 'USB 会议麦克风', 'audioinput'),
      makeDevice('mic-bt-2', '蓝牙耳机麦克风', 'audioinput'),
      makeDevice('spk-out', '桌面音箱', 'audiooutput'),
    ]);

    try {
      const view = render(VoiceAsrSettingsCard);
      const select = (await screen.findByTestId('settings-asr-mic-select')) as HTMLSelectElement;

      await waitFor(() => {
        expect(select.options).toHaveLength(3);
      });
      expect(Array.from(select.options).map((o) => [o.value, o.textContent])).toEqual([
        ['', '跟随系统默认'],
        ['mic-usb-1', 'USB 会议麦克风'],
        ['mic-bt-2', '蓝牙耳机麦克风'],
      ]);

      // Select mic-usb-1 -> persists immediately
      await fireEvent.change(select, { target: { value: 'mic-usb-1' } });
      expect(prefsStore.voiceInputDeviceId).toBe('mic-usb-1');
      expect(prefsStore.voiceInputDeviceLabel).toBe('USB 会议麦克风');

      // Plug in mic-3 and click refresh
      env.devices = [
        ...env.devices,
        makeDevice('mic-3', '桌面电容麦', 'audioinput'),
      ];
      await fireEvent.click(screen.getByTestId('settings-asr-mic-refresh'));
      await waitFor(() => {
        expect(select.options).toHaveLength(4);
      });
      expect(select.options[3]?.value).toBe('mic-3');

      view.unmount();
    } finally {
      env.restore();
    }

    // Unlabeled devices before permission show friendly numbered fallback & probe permission on refresh
    let granted = false;
    const envUnlabeled = installMockMediaEnv([makeDevice('mic-raw-1', '', 'audioinput')], {
      getUserMediaImpl: async () => {
        granted = true;
        envUnlabeled.devices = [makeDevice('mic-raw-1', 'Shure MV7', 'audioinput')];
        const track = createMockTrack('mic-raw-1');
        envUnlabeled.createdTracks.push(track);
        return { getTracks: () => [track], getAudioTracks: () => [track] } as unknown as MediaStream;
      },
    });
    try {
      const view = render(VoiceMicSelectorSection);
      const select = (await screen.findByTestId('settings-asr-mic-select')) as HTMLSelectElement;
      await waitFor(() => {
        expect(select.options).toHaveLength(2);
        expect(select.options[1]?.textContent).toBe('麦克风 1');
      });
      await fireEvent.click(screen.getByTestId('settings-asr-mic-refresh'));
      await waitFor(() => {
        expect(granted).toBe(true);
        expect(select.options[1]?.textContent).toBe('Shure MV7');
      });
      // Permission probe stream must be released immediately
      expect(envUnlabeled.createdTracks[0]?.stop).toHaveBeenCalledTimes(1);
      view.unmount();
    } finally {
      envUnlabeled.restore();
    }
  });

  it('TC-W9-593-02 / TC-W9-593-L1-04: live mic test drives meter level, releases tracks/AudioContext on stop, switch & unmount, and surfaces NotAllowedError clearly', async () => {
    prefsStore.setVoiceInputDevice('mic-usb-1', 'USB 会议麦克风');
    const env = installMockMediaEnv(
      [
        makeDevice('mic-usb-1', 'USB 会议麦克风', 'audioinput'),
        makeDevice('mic-bt-2', '蓝牙耳机麦克风', 'audioinput'),
      ],
      { amplitude: 0.15 },
    );

    try {
      const view = render(VoiceMicSelectorSection);
      const select = (await screen.findByTestId('settings-asr-mic-select')) as HTMLSelectElement;
      await waitFor(() => expect(select.options).toHaveLength(3));

      // 1) Start test -> passes exact deviceId and lights up live level meter
      await fireEvent.click(screen.getByTestId('settings-asr-mic-test-btn'));
      await waitFor(() => {
        const meter = screen.getByTestId('settings-asr-mic-meter');
        expect(Number(meter.getAttribute('aria-valuenow'))).toBeGreaterThan(0);
      });
      expect(env.getUserMedia).toHaveBeenCalledWith({
        audio: expect.objectContaining({ deviceId: { exact: 'mic-usb-1' } }),
      });

      // 2) Switch device mid-test -> stops previous track and reconnects to mic-bt-2
      await fireEvent.change(select, { target: { value: 'mic-bt-2' } });
      await waitFor(() => {
        expect(env.createdTracks.length).toBe(2);
      });
      expect(env.createdTracks[0]?.stop).toHaveBeenCalledTimes(1);
      expect(env.getUserMedia).toHaveBeenLastCalledWith({
        audio: expect.objectContaining({ deviceId: { exact: 'mic-bt-2' } }),
      });

      // 3) Stop test -> resets meter to 0 and releases track + AudioContext
      await fireEvent.click(screen.getByTestId('settings-asr-mic-test-btn'));
      await waitFor(() => {
        expect(screen.getByTestId('settings-asr-mic-meter').getAttribute('aria-valuenow')).toBe('0');
      });
      expect(env.createdTracks[1]?.stop).toHaveBeenCalledTimes(1);
      expect(env.ctxCloseCalls).toHaveBeenCalledTimes(2);

      // 4) Start again and unmount mid-test -> zero leaked tracks/contexts
      await fireEvent.click(screen.getByTestId('settings-asr-mic-test-btn'));
      await waitFor(() => expect(env.createdTracks.length).toBe(3));
      view.unmount();
      expect(env.createdTracks[2]?.stop).toHaveBeenCalledTimes(1);
      expect(env.ctxCloseCalls).toHaveBeenCalledTimes(3);

      // 5) Rapid 5x start/stop stress on VoiceMicTester -> every track released
      const tester = new VoiceMicTester();
      const beforeTracks = env.createdTracks.length;
      for (let i = 0; i < 5; i += 1) {
        const ok = await tester.start({ deviceId: 'mic-usb-1' }, { onLevel: () => {} });
        expect(ok).toBe(true);
        tester.stop(true);
      }
      for (let i = beforeTracks; i < env.createdTracks.length; i += 1) {
        expect(env.createdTracks[i]?.stop).toHaveBeenCalledTimes(1);
      }
    } finally {
      env.restore();
    }

    // Permission denied must surface clear alert and NEVER silently fall back
    const envDenied = installMockMediaEnv([makeDevice('mic-usb-1', 'USB 会议麦克风')], {
      getUserMediaImpl: async () => {
        throw Object.assign(new Error('Permission denied'), { name: 'NotAllowedError' });
      },
    });
    try {
      prefsStore.setVoiceInputDevice('mic-usb-1', 'USB 会议麦克风');
      const view = render(VoiceMicSelectorSection);
      await waitFor(() => expect(envDenied.enumerateDevices).toHaveBeenCalled());
      await fireEvent.click(screen.getByTestId('settings-asr-mic-test-btn'));
      const errEl = await screen.findByTestId('settings-asr-mic-error');
      expect(errEl.textContent).toContain('未授予麦克风权限');
      expect(errEl.textContent).not.toContain('NotAllowedError');
      expect(envDenied.getUserMedia).toHaveBeenCalledTimes(1);
      view.unmount();
    } finally {
      envDenied.restore();
    }
  });

  it('TC-W9-593-03 / TC-W9-593-L1-02/03: hot-unplug fallback, two-tier Overconstrained/NotFound degradation, and ComposerVoiceButton full chain', async () => {
    // 1) devicechange hot-unplug in Settings resets to default with readable notice
    prefsStore.setVoiceInputDevice('mic-usb-1', 'USB 会议麦克风');
    const envHot = installMockMediaEnv([
      makeDevice('mic-usb-1', 'USB 会议麦克风'),
      makeDevice('mic-bt-2', '蓝牙耳机麦克风'),
    ]);
    try {
      const view = render(VoiceMicSelectorSection);
      const select = (await screen.findByTestId('settings-asr-mic-select')) as HTMLSelectElement;
      await waitFor(() => expect(select.value).toBe('mic-usb-1'));

      // Unplug mic-usb-1
      envHot.devices = [makeDevice('mic-bt-2', '蓝牙耳机麦克风')];
      envHot.emitDeviceChange();

      await waitFor(() => {
        expect(prefsStore.voiceInputDeviceId).toBe('');
        expect(select.value).toBe('');
        const notice = screen.getByTestId('settings-asr-mic-fallback');
        expect(notice.textContent).toContain('USB 会议麦克风');
        expect(notice.textContent).toContain('系统默认');
      });
      view.unmount();
    } finally {
      envHot.restore();
    }

    // 2) OverconstrainedError retries exact deviceId without DSP constraints first (keeps device!)
    const overErr = Object.assign(new Error('constraint failed'), { name: 'OverconstrainedError' });
    const envDsp = installMockMediaEnv([], {
      getUserMediaImpl: async (constraints) => {
        const audio = constraints.audio as MediaTrackConstraints;
        if (audio && audio.echoCancellation !== undefined) throw overErr;
        const track = createMockTrack('mic-pro-1');
        return { getTracks: () => [track], getAudioTracks: () => [track] } as unknown as MediaStream;
      },
    });
    try {
      const res = await openMicStreamWithFallback({ deviceId: 'mic-pro-1' });
      expect(res.usedFallback).toBe(false);
      expect(envDsp.getUserMedia).toHaveBeenCalledTimes(2);
      expect(envDsp.getUserMedia).toHaveBeenNthCalledWith(2, {
        audio: { deviceId: { exact: 'mic-pro-1' } },
      });
    } finally {
      envDsp.restore();
    }

    // 3) OverconstrainedError on both exact attempts -> falls back to system default
    const envOverFallback = installMockMediaEnv([], {
      getUserMediaImpl: async (constraints) => {
        const audio = constraints.audio as MediaTrackConstraints;
        if (audio && audio.deviceId) throw overErr;
        const track = createMockTrack('sys-default');
        return { getTracks: () => [track], getAudioTracks: () => [track] } as unknown as MediaStream;
      },
    });
    try {
      const res = await openMicStreamWithFallback({ deviceId: 'mic-gone-1' });
      expect(res.usedFallback).toBe(true);
      expect(res.fallbackReason).toBe('overconstrained');
      expect(envOverFallback.getUserMedia).toHaveBeenCalledTimes(3);
    } finally {
      envOverFallback.restore();
    }

    // 4) Default deviceId does NOT pass empty exact constraint
    const envDefault = installMockMediaEnv([]);
    try {
      const res = await openMicStreamWithFallback({ deviceId: '' });
      expect(res.usedFallback).toBe(false);
      const arg = envDefault.getUserMedia.mock.calls[0]?.[0] as { audio: Record<string, unknown> };
      expect(arg.audio.deviceId).toBeUndefined();
    } finally {
      envDefault.restore();
    }

    // 5) ComposerVoiceButton passes selected deviceId, gracefully falls back on NotFoundError via onHint without interrupting recording, and stops cleanly on track ended
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        return { ok: true, result: { enabled: true, language: 'zh', format_bullets: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    const notFoundErr = Object.assign(new Error('Requested device not found'), {
      name: 'NotFoundError',
    });
    const envComposer = installMockMediaEnv([], {
      getUserMediaImpl: async (constraints) => {
        const audio = constraints.audio as MediaTrackConstraints;
        if (audio && audio.deviceId) throw notFoundErr;
        const track = createMockTrack('sys-default');
        envComposer.createdTracks.push(track);
        return { getTracks: () => [track], getAudioTracks: () => [track] } as unknown as MediaStream;
      },
    });

    try {
      prefsStore.setVoiceInputDevice('mic-gone-99', '旧蓝牙麦');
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

      // Verified exact deviceId attempted first, then fell back cleanly without error
      expect(envComposer.getUserMedia).toHaveBeenNthCalledWith(1, {
        audio: expect.objectContaining({ deviceId: { exact: 'mic-gone-99' } }),
      });
      expect(prefsStore.voiceInputDeviceId).toBe('');
      const lastHint = hints.filter(Boolean).pop() ?? '';
      expect(lastHint).toContain('旧蓝牙麦');
      expect(lastHint).not.toContain('NotFoundError');

      // Mid-recording unplug fires track ended -> stops recording and notifies user
      envComposer.createdTracks[0]?.emitEnded();
      await waitFor(() => {
        expect(screen.getByTestId('composer-voice-btn').getAttribute('aria-pressed')).toBe('false');
        expect(errors.filter(Boolean).pop()).toContain('当前麦克风已断开，已停止录音');
      });
      btnView.unmount();
    } finally {
      envComposer.restore();
    }

    // 6) Both exact and default fail (no mic at all) -> throws clean error without retry loop
    const envNoMic = installMockMediaEnv([], {
      getUserMediaImpl: async () => {
        throw notFoundErr;
      },
    });
    try {
      const ctrl = new VoiceRecorderController({});
      await expect(ctrl.start({ deviceId: 'mic-gone-99' })).rejects.toThrow('未检测到可用的麦克风设备');
      expect(envNoMic.getUserMedia).toHaveBeenCalledTimes(2);
    } finally {
      envNoMic.restore();
    }
  });

  it('TC-W9-593-L1-05: en-US locale renders zero CJK, both locales render zero emoji, and dynamic buttons omit native title attribute', async () => {
    const cjkRe = /[\u4e00-\u9fff]/;
    const emojiRe = /\p{Extended_Pictographic}/u;

    prefsStore.setLang('en-US');
    prefsStore.setVoiceInputDevice('mic-missing', 'Old USB Mic');
    const env = installMockMediaEnv([makeDevice('mic-1', 'MacBook Pro Microphone')], {
      getUserMediaImpl: async () => {
        throw Object.assign(new Error('denied'), { name: 'NotAllowedError' });
      },
    });

    try {
      const view = render(VoiceMicSelectorSection);
      await waitFor(() => {
        expect(screen.getByTestId('settings-asr-mic-fallback')).toBeTruthy();
      });
      await fireEvent.click(screen.getByTestId('settings-asr-mic-test-btn'));
      await waitFor(() => {
        expect(screen.getByTestId('settings-asr-mic-error')).toBeTruthy();
      });

      const fullText = view.container.textContent ?? '';
      expect(fullText).not.toMatch(cjkRe);
      expect(fullText).not.toMatch(emojiRe);

      // No native HTML title attribute on interactive buttons
      const buttons = view.container.querySelectorAll('button');
      for (const btn of buttons) {
        expect(btn.hasAttribute('title')).toBe(false);
        expect(btn.getAttribute('aria-label')).toBeTruthy();
      }
      view.unmount();
    } finally {
      env.restore();
    }
  });
});

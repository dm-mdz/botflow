import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  HybridVoiceSessionController,
  prepareVoiceStartConfig,
  resetNativeAsrProbeCache,
} from '../bindings/actions/voice_native_asr';
import { prefsStore } from '../bindings/prefs.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { rpcClient } from '../rpc/client';
import VoiceAsrSettingsCard from '../components/settings/settings/VoiceAsrSettingsCard.svelte';
import { resetTestHarness } from './test_harness';

describe('P0 BF-1107 / BF-1102: Mobile Remote Voice/ASR Config, Zero Premature 127.0.0.1 Save & Persisted Engine Routing', () => {
  beforeEach(() => {
    resetTestHarness();
    resetNativeAsrProbeCache();
    prefsStore.setLang('zh-CN');
    prefsStore.setVoiceAsrPreferredEngine('native');
    prefsStore.setVoiceNativeAsrEnabled(true);
  });

  afterEach(() => {
    resetNativeAsrProbeCache();
    delete window.bfHost;
    vi.restoreAllMocks();
  });

  function mockMobileNativeHost(): { asrStart: ReturnType<typeof vi.fn> } {
    const asrStart = vi.fn(async () => ({ ok: true, sessionId: 'mob-1', engine: 'android_speech_recognizer' as const }));
    window.bfHost = {
      hostPlatform: 'android',
      isControlOnly: true,
      asrProbe: vi.fn(async () => ({
        supported: true,
        engine: 'android_speech_recognizer' as const,
        platform: 'android' as const,
        supportsStreamingPartial: true,
        supportsOffline: false,
      })),
      asrStart,
      asrStop: vi.fn(async () => ({ ok: true })),
      asrCancel: vi.fn(async () => ({ ok: true })),
      onAsrEvent: () => () => undefined,
    };
    return { asrStart };
  }

  it('(a) opening remote config does NOT auto-save 127.0.0.1 and keeps native badge truthfully visible until Save', async () => {
    const { asrStart } = mockMobileNativeHost();
    const setPayloads: Array<Record<string, unknown>> = [];

    vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'voice.asr.config.get') {
        return { enabled: false, mode: 'local', endpoint_url: '' } as never;
      }
      if (method === 'voice.session.start') return { ok: true, session_id: 7101 } as never;
      if (method === 'voice.session.cancel') return { ok: true } as never;
      return {} as never;
    });
    vi.spyOn(rpcClient, 'callSensitive').mockImplementation(async (method, params) => {
      if (method === 'voice.asr.config.set') {
        setPayloads.push((params ?? {}) as Record<string, unknown>);
        return { ok: true, has_api_key: false } as never;
      }
      return {} as never;
    });

    const view = render(VoiceAsrSettingsCard);
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-remote-toggle')).toBeTruthy();
      expect(screen.getByTestId('settings-asr-native-active-badge')).toBeTruthy();
    });

    // Opening remote config reveals form WITHOUT calling voice.asr.config.set (0 premature 127.0.0.1 save!)
    await fireEvent.click(screen.getByTestId('settings-asr-remote-toggle'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-endpoint')).toBeTruthy();
    });
    expect(setPayloads).toHaveLength(0);
    // Native badge stays truthfully visible while voiceNativeAsrEnabled === true
    expect(screen.getByTestId('settings-asr-native-active-badge')).toBeTruthy();

    // Enter real LAN URL & explicitly click Save -> persists enabled=true AND switches routing to remote (0 Mic hijack!)
    const endpointInput = screen.getByTestId('settings-asr-endpoint') as HTMLInputElement;
    await fireEvent.input(endpointInput, { target: { value: 'http://192.168.50.7:8765/v1/audio/transcriptions' } });
    await fireEvent.click(screen.getByTestId('settings-asr-save-btn'));
    await waitFor(() => {
      expect(setPayloads).toHaveLength(1);
      expect(setPayloads[0]?.enabled).toBe(true);
      expect(setPayloads[0]?.endpoint_url).toBe('http://192.168.50.7:8765/v1/audio/transcriptions');
      expect(prefsStore.voiceAsrPreferredEngine).toBe('remote');
      expect(prefsStore.voiceNativeAsrEnabled).toBe(false);
      expect(screen.queryByTestId('settings-asr-native-active-badge')).toBeNull();
    });

    // Tapping Mic now routes directly to remote backend (NEVER hijacks back to native asrStart)
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
    const prep = await prepareVoiceStartConfig(false);
    expect(prep.nativeSupported).toBe(false);
    expect(prep.ready).toBe(true);
    const ctrl = new HybridVoiceSessionController({});
    await ctrl.start({ convId: 88 });
    expect(ctrl.isNativeMode).toBe(false);
    expect(asrStart).not.toHaveBeenCalled();
    await ctrl.cancel();

    // EN mode renders zero untranslated CJK in native/remote controls
    prefsStore.setLang('en-US');
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-native-section').textContent).toContain('Configure remote ASR');
      expect(screen.getByTestId('settings-asr-native-section').textContent).not.toMatch(/[\u4e00-\u9fff]/);
    });

    view.unmount();
  });

  it('(b) switching to remote persists across full unmount+remount and master OFF collapses remote form cleanly', async () => {
    mockMobileNativeHost();
    let backendEnabled = false;
    let backendUrl = '';
    const setPayloads: Array<Record<string, unknown>> = [];
    const testPayloads: Array<Record<string, unknown>> = [];

    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      if (method === 'voice.asr.config.get') {
        return { enabled: backendEnabled, mode: 'local', endpoint_url: backendUrl } as never;
      }
      if (method === 'voice.asr.test') {
        testPayloads.push((params ?? {}) as Record<string, unknown>);
        return { ok: true, latency_ms: 38 } as never;
      }
      return {} as never;
    });
    vi.spyOn(rpcClient, 'callSensitive').mockImplementation(async (method, params) => {
      if (method === 'voice.asr.config.set') {
        const p = (params ?? {}) as Record<string, unknown>;
        setPayloads.push(p);
        backendEnabled = p.enabled === true;
        if (typeof p.endpoint_url === 'string') backendUrl = p.endpoint_url;
        return { ok: true, has_api_key: false } as never;
      }
      return {} as never;
    });

    const v1 = render(VoiceAsrSettingsCard);
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-native-toggle')).toBeTruthy();
    });

    // Turn OFF native toggle -> persists 'remote' preference, opens remote form, 0 premature RPC save
    await fireEvent.click(screen.getByTestId('settings-asr-native-toggle'));
    await waitFor(() => {
      expect(prefsStore.voiceAsrPreferredEngine).toBe('remote');
      expect(prefsStore.voiceNativeAsrEnabled).toBe(false);
      expect(localStorage.getItem('bf.prefs.voiceAsrPreferredEngine')).toBe('"remote"');
      expect(screen.getByTestId('settings-asr-endpoint')).toBeTruthy();
    });
    expect(setPayloads).toHaveLength(0);

    // Master OFF on an unconfigured remote collapses form (never spuriously expands remote form!)
    v1.unmount();

    // Remount Settings -> toggle Master ON must respect persisted 'remote' (never flip native back ON or auto-save 127.0.0.1!)
    const v2 = render(VoiceAsrSettingsCard);
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-enabled-toggle')).toBeTruthy();
    });
    expect(screen.queryByTestId('settings-asr-endpoint')).toBeNull();

    await fireEvent.click(screen.getByTestId('settings-asr-enabled-toggle'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-endpoint')).toBeTruthy();
      expect(prefsStore.voiceNativeAsrEnabled).toBe(false);
      expect(prefsStore.voiceAsrPreferredEngine).toBe('remote');
    });
    expect(setPayloads).toHaveLength(0);

    // Fill real URL, test, save, then toggle Master OFF -> remote form MUST collapse cleanly
    const endpointInput = screen.getByTestId('settings-asr-endpoint') as HTMLInputElement;
    await fireEvent.input(endpointInput, { target: { value: 'http://192.168.50.7:8765/v1/audio/transcriptions' } });
    await fireEvent.click(screen.getByTestId('settings-asr-test-btn'));
    await waitFor(() => expect(testPayloads).toHaveLength(1));

    await fireEvent.click(screen.getByTestId('settings-asr-save-btn'));
    await waitFor(() => {
      expect(setPayloads).toHaveLength(1);
      expect(setPayloads[0]?.enabled).toBe(true);
      expect((screen.getByTestId('settings-asr-enabled-toggle') as HTMLInputElement).checked).toBe(true);
    });

    await fireEvent.click(screen.getByTestId('settings-asr-enabled-toggle'));
    await waitFor(() => {
      expect((screen.getByTestId('settings-asr-enabled-toggle') as HTMLInputElement).checked).toBe(false);
      expect(screen.queryByTestId('settings-asr-endpoint')).toBeNull();
    });

    v2.unmount();
  });

  it('(c) master OFF while native active disables voice WITHOUT spuriously expanding remote form', async () => {
    mockMobileNativeHost();
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'voice.asr.config.get') {
        return { enabled: false, mode: 'local', endpoint_url: '' } as never;
      }
      return {} as never;
    });
    const view = render(VoiceAsrSettingsCard);
    await waitFor(() => {
      expect((screen.getByTestId('settings-asr-enabled-toggle') as HTMLInputElement).checked).toBe(true);
    });
    await fireEvent.click(screen.getByTestId('settings-asr-enabled-toggle'));
    await waitFor(() => {
      expect((screen.getByTestId('settings-asr-enabled-toggle') as HTMLInputElement).checked).toBe(false);
      expect(screen.queryByTestId('settings-asr-endpoint')).toBeNull();
    });
    view.unmount();
  });

  it('(d) desktop (nativeSupported = false) preserves original toggle & form behavior identically', async () => {
    const setPayloads: Array<Record<string, unknown>> = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'voice.asr.config.get') {
        return { enabled: false, mode: 'local', endpoint_url: '' } as never;
      }
      if (method === 'voice.devices.list') return { devices: [] } as never;
      return {} as never;
    });
    vi.spyOn(rpcClient, 'callSensitive').mockImplementation(async (method, params) => {
      if (method === 'voice.asr.config.set') {
        setPayloads.push((params ?? {}) as Record<string, unknown>);
        return { ok: true, has_api_key: false } as never;
      }
      return {} as never;
    });

    const view = render(VoiceAsrSettingsCard);
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-off-badge')).toBeTruthy();
    });
    expect(screen.queryByTestId('settings-asr-native-section')).toBeNull();
    expect(screen.queryByTestId('settings-asr-remote-toggle')).toBeNull();
    expect(screen.queryByTestId('settings-asr-endpoint')).toBeNull();

    await fireEvent.click(screen.getByTestId('settings-asr-enabled-toggle'));
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-endpoint')).toBeTruthy();
      expect(setPayloads.at(-1)?.enabled).toBe(true);
    });

    view.unmount();
  });
});

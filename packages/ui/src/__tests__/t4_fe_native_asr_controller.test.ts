// @vitest-environment jsdom
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  applyNativeAsrTextEvent,
  HybridVoiceSessionController,
  prepareVoiceStartConfig,
  probeNativeAsr,
  resetNativeAsrProbeCache,
} from '../bindings/actions/voice_native_asr';
import { draftsStore } from '../bindings/drafts.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import ComposerVoiceButton from '../components/chat/ComposerVoiceButton.svelte';
import VoiceAsrSettingsCard from '../components/settings/settings/VoiceAsrSettingsCard.svelte';
import { rpcClient } from '../rpc/client';
import type { NativeAsrEventPayload } from '../rpc/host_bridge';
import CompactLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import { resetTestHarness } from './test_harness';

describe('T4-ISS-14 (V-T4-FE-12): Unified 4-OS Native Streaming ASR Routing, Live Rewrite & Transparent PCM Fallback', () => {
  beforeEach(() => {
    resetTestHarness();
    resetNativeAsrProbeCache();
    prefsStore.setVoiceNativeAsrEnabled(true);
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    resetNativeAsrProbeCache();
    prefsStore.setVoiceNativeAsrEnabled(true);
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('rewrites volatile partials in-place per utteranceId with retroactive auto-correction and commits on final', () => {
    let span = { convId: 5, utteranceId: '', spanStart: 0, spanEnd: 0, committedCount: 0 };
    let text = '已有草稿';

    // Partial 1
    let r = applyNativeAsrTextEvent(text, span, { kind: 'partial', utteranceId: 'u1', text: '测试语音' });
    text = r.nextText;
    span = r.nextSpan;
    expect(text).toBe('已有草稿测试语音');
    expect(r.committed).toBe(false);

    // Partial 2 retroactive homophone + punctuation rewrite replaces u1 span cleanly
    r = applyNativeAsrTextEvent(text, span, { kind: 'partial', utteranceId: 'u1', text: '测试语音输入，' });
    text = r.nextText;
    span = r.nextSpan;
    expect(text).toBe('已有草稿测试语音输入，');

    // Final commits u1 and advances anchor
    r = applyNativeAsrTextEvent(text, span, { kind: 'final', utteranceId: 'u1', text: '测试语音输入。' });
    text = r.nextText;
    span = r.nextSpan;
    expect(text).toBe('已有草稿测试语音输入。');
    expect(r.committed).toBe(true);
    expect(span.committedCount).toBe(1);

    // Second utterance appends after committed anchor
    r = applyNativeAsrTextEvent(text, span, { kind: 'final', utteranceId: 'u2', text: '第二句' });
    expect(r.nextText).toBe('已有草稿测试语音输入。第二句');
  });

  it('ComposerVoiceButton bypasses cloud ASR disabled gate on supported native host (macOS/OHOS/iOS), streams live partials/finals into draft, and stops cleanly', async () => {
    let emitEvent: ((ev: NativeAsrEventPayload) => void) | null = null;
    const stopSpy = vi.fn(async () => ({ ok: true }));
    const rpcSpy = vi.spyOn(rpcClient, 'call');

    // Cloud ASR is DISABLED — native streaming ASR must still work out-of-the-box!
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = false;
    draftsStore.setText(42, '前缀：');

    window.bfHost = {
      hostPlatform: 'desktop',
      windowChromeStyle: 'mac',
      asrProbe: vi.fn(async () => ({
        supported: true,
        engine: 'apple_speech_analyzer' as const,
        platform: 'macos' as const,
        supportsStreamingPartial: true,
        supportsOffline: true,
      })),
      asrStart: vi.fn(async () => ({ ok: true, sessionId: 'mac-1', engine: 'apple_speech_analyzer' as const })),
      asrStop: stopSpy,
      asrCancel: vi.fn(async () => ({ ok: true })),
      onAsrEvent: (cb) => {
        emitEvent = cb;
        return () => { emitEvent = null; };
      },
    };

    const view = render(ComposerVoiceButton, { convId: 42 });
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));

    await waitFor(() => {
      expect(screen.getByTestId('composer-voice-btn').getAttribute('aria-pressed')).toBe('true');
    });
    expect(screen.queryByTestId('composer-voice-enable-tip')).toBeNull();
    expect(rpcSpy).not.toHaveBeenCalled();

    // Stream level + partial + retroactive correction + final
    emitEvent!({ sessionId: 'mac-1', kind: 'level', seq: 1, level: 48, speechActive: true });
    emitEvent!({ sessionId: 'mac-1', kind: 'partial', seq: 2, utteranceId: 'u1', text: '今天天气' });
    expect(draftsStore.get(42).text).toBe('前缀：今天天气');

    emitEvent!({ sessionId: 'mac-1', kind: 'partial', seq: 3, utteranceId: 'u1', text: '今天天气很好' });
    expect(draftsStore.get(42).text).toBe('前缀：今天天气很好');

    emitEvent!({ sessionId: 'mac-1', kind: 'final', seq: 4, utteranceId: 'u1', text: '今天天气很好！' });
    expect(draftsStore.get(42).text).toBe('前缀：今天天气很好！');

    // Stop button calls hostBridge.asrStop
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => {
      expect(stopSpy).toHaveBeenCalledWith('mac-1');
      expect(screen.getByTestId('composer-voice-btn').getAttribute('aria-pressed')).toBe('false');
    });
    view.unmount();
  });

  it('transparently falls back to 5724 backend PCM when host is unsupported or emits pre-commit fallbackSuggested error, while surfacing PERMISSION_DENIED without fallback', async () => {
    const startCalls: string[] = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      startCalls.push(method);
      if (method === 'voice.session.start') return { ok: true, session_id: 9001 } as never;
      if (method === 'voice.session.cancel' || method === 'voice.session.stop') return { ok: true } as never;
      return {} as never;
    });

    // 1) Unsupported host (Win/Linux) -> direct 5724 backend PCM
    expect((await probeNativeAsr()).supported).toBe(false);
    const ctrl1 = new HybridVoiceSessionController({});
    await ctrl1.start({ convId: 7 });
    expect(startCalls).toContain('voice.session.start');
    expect(ctrl1.isNativeMode).toBe(false);
    await ctrl1.cancel();

    // 2) Android vivo runtime probe succeeds, then emits early fallbackSuggested=true -> auto fallback to 5724!
    resetNativeAsrProbeCache();
    startCalls.length = 0;
    let emitAndroid: ((ev: NativeAsrEventPayload) => void) | null = null;
    const cancelSpy = vi.fn(async () => ({ ok: true }));
    window.bfHost = {
      hostPlatform: 'android',
      asrProbe: async () => ({
        supported: true,
        engine: 'android_speech_recognizer',
        platform: 'android',
        supportsStreamingPartial: true,
        supportsOffline: false,
      }),
      asrStart: async () => ({ ok: true, sessionId: 'and-1', engine: 'android_speech_recognizer' }),
      asrStop: async () => ({ ok: true }),
      asrCancel: cancelSpy,
      onAsrEvent: (cb) => {
        emitAndroid = cb;
        return () => { emitAndroid = null; };
      },
    };
    const ctrl2 = new HybridVoiceSessionController({});
    await ctrl2.start({ convId: 8 });
    expect(ctrl2.isNativeMode).toBe(true);
    emitAndroid!({
      sessionId: 'and-1',
      kind: 'error',
      seq: 1,
      errorCode: 'UNAVAILABLE',
      errorMessage: 'service unavailable',
      fallbackSuggested: true,
    });
    await waitFor(() => {
      expect(cancelSpy).toHaveBeenCalledWith('and-1');
      expect(startCalls).toContain('voice.session.start');
    });
    await ctrl2.cancel();

    // 3) PERMISSION_DENIED must NEVER silently fall back to 5724
    resetNativeAsrProbeCache();
    startCalls.length = 0;
    window.bfHost = {
      hostPlatform: 'harmonyos',
      asrProbe: async () => ({
        supported: true,
        engine: 'harmony_core_speech',
        platform: 'harmonyos',
        supportsStreamingPartial: true,
        supportsOffline: true,
      }),
      asrStart: async () => ({ ok: false, code: 'PERMISSION_DENIED', error: 'mic denied' }),
      onAsrEvent: () => () => undefined,
    };
    const ctrl3 = new HybridVoiceSessionController({});
    await expect(ctrl3.start({ convId: 9 })).rejects.toThrow('mic denied');
    expect(startCalls).toHaveLength(0);

    // 4) BF-1102: Android/OHOS hostBridge.asrStart Promise REJECTION (resolveJS ok=false on UNAVAILABLE/NO_RECOGNITION_SERVICE)
    //    must silently fall back to 5724 backend PCM (0 onError) AND cache session unavailability so next tap skips native retry!
    resetNativeAsrProbeCache();
    startCalls.length = 0;
    const asrStartSpy = vi.fn(async () => { throw new Error('NO_RECOGNITION_SERVICE'); });
    const onErrSpy = vi.fn();
    window.bfHost = {
      hostPlatform: 'android',
      asrProbe: async () => ({
        supported: true,
        engine: 'android_speech_recognizer',
        platform: 'android',
        supportsStreamingPartial: true,
        supportsOffline: false,
      }),
      asrStart: asrStartSpy,
      asrStop: async () => ({ ok: true }),
      asrCancel: async () => ({ ok: true }),
      onAsrEvent: () => () => undefined,
    };
    const ctrl4 = new HybridVoiceSessionController({ onError: onErrSpy });
    await ctrl4.start({ convId: 10 });
    expect(asrStartSpy).toHaveBeenCalledTimes(1);
    expect(startCalls).toContain('voice.session.start');
    expect(ctrl4.isNativeMode).toBe(false);
    expect(onErrSpy).not.toHaveBeenCalled();
    await ctrl4.cancel();

    // Second tap in same session goes straight to backend without retrying failed native asrStart
    startCalls.length = 0;
    const ctrl5 = new HybridVoiceSessionController({ onError: onErrSpy });
    await ctrl5.start({ convId: 10 });
    expect(asrStartSpy).toHaveBeenCalledTimes(1);
    expect(startCalls).toContain('voice.session.start');
    expect(onErrSpy).not.toHaveBeenCalled();
    await ctrl5.cancel();

    // 5) BF-1102: Early native error firing BEFORE asrStart resolves must fall back cleanly without overwriting nativeSid
    resetNativeAsrProbeCache();
    startCalls.length = 0;
    let resolveDelayedStart!: (v: { ok: boolean; sessionId: string }) => void;
    const delayedCancelSpy = vi.fn(async () => ({ ok: true }));
    window.bfHost = {
      hostPlatform: 'android',
      asrProbe: async () => ({
        supported: true,
        engine: 'android_speech_recognizer',
        platform: 'android',
        supportsStreamingPartial: true,
        supportsOffline: false,
      }),
      asrStart: () => new Promise((r) => { resolveDelayedStart = r; }),
      asrStop: async () => ({ ok: true }),
      asrCancel: delayedCancelSpy,
      onAsrEvent: (cb) => {
        queueMicrotask(() => cb({ sessionId: 'and-race', kind: 'error', seq: 1, errorCode: 'UNAVAILABLE' }));
        return () => undefined;
      },
    };
    const ctrl6 = new HybridVoiceSessionController({ onError: onErrSpy });
    const startP = ctrl6.start({ convId: 11 });
    await waitFor(() => expect(startCalls).toContain('voice.session.start'));
    resolveDelayedStart({ ok: true, sessionId: 'and-race' });
    await startP;
    expect(ctrl6.isNativeMode).toBe(false);
    expect(delayedCancelSpy).toHaveBeenCalledWith('and-race');
    expect(onErrSpy).not.toHaveBeenCalled();
    await ctrl6.cancel();
  });

  it('VoiceAsrSettingsCard exposes Native System Streaming ASR section, engine label, active badge, toggle routing, and PERMISSION_DENIED guidance', async () => {
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'voice.asr.config.get') {
        return { enabled: false, mode: 'local', endpoint_url: '' } as never;
      }
      if (method === 'voice.session.start') return { ok: true, session_id: 9102 } as never;
      if (method === 'voice.session.cancel') return { ok: true } as never;
      return {} as never;
    });

    // 1) HarmonyOS native host with backend ASR disabled -> native section & 系统原生已开启 badge visible
    window.bfHost = {
      hostPlatform: 'harmonyos',
      asrProbe: vi.fn(async () => ({
        supported: true,
        engine: 'harmony_core_speech' as const,
        platform: 'harmonyos' as const,
        supportsStreamingPartial: true,
        supportsOffline: true,
      })),
      asrStart: vi.fn(async () => ({ ok: true, sessionId: 'ohos-9', engine: 'harmony_core_speech' as const })),
      asrStop: vi.fn(async () => ({ ok: true })),
      asrCancel: vi.fn(async () => ({ ok: true })),
      onAsrEvent: () => () => undefined,
    };
    const v1 = render(VoiceAsrSettingsCard);
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-native-section')).toBeTruthy();
      expect(screen.getByTestId('settings-asr-native-active-badge').textContent).toContain('系统原生已开启');
    });
    expect(screen.getByTestId('settings-asr-native-engine').textContent).toContain('鸿蒙 Core Speech Kit');
    expect(screen.queryByTestId('settings-asr-off-badge')).toBeNull();

    // Toggling native ASR OFF persists prefsStore.voiceNativeAsrEnabled=false and routes prepareVoiceStartConfig + HybridVoiceSessionController to backend
    const toggle = screen.getByTestId('settings-asr-native-toggle') as HTMLInputElement;
    expect(toggle.checked).toBe(true);
    await fireEvent.click(toggle);
    await waitFor(() => {
      expect(prefsStore.voiceNativeAsrEnabled).toBe(false);
      expect(prefsStore.voiceAsrPreferredEngine).toBe('remote');
      expect(localStorage.getItem('bf.prefs.voiceNativeAsrEnabled')).toBe('false');
      expect(localStorage.getItem('bf.prefs.voiceAsrPreferredEngine')).toBe('"remote"');
      expect(screen.queryByTestId('settings-asr-native-active-badge')).toBeNull();
      expect(screen.getByTestId('settings-asr-off-badge')).toBeTruthy();
    });

    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = false;
    const prepOff = await prepareVoiceStartConfig(false);
    expect(prepOff.nativeSupported).toBe(false);
    expect(prepOff.ready).toBe(false);

    const ctrl = new HybridVoiceSessionController({});
    await ctrl.start({ convId: 55 });
    expect(ctrl.isNativeMode).toBe(false);
    await ctrl.cancel();
    v1.unmount();

    // 2) Apple host engine label
    resetNativeAsrProbeCache();
    prefsStore.setVoiceNativeAsrEnabled(true);
    window.bfHost = {
      hostPlatform: 'ios',
      asrProbe: vi.fn(async () => ({
        supported: true,
        engine: 'apple_speech_analyzer' as const,
        platform: 'ios' as const,
        supportsStreamingPartial: true,
        supportsOffline: true,
      })),
    };
    const v2 = render(VoiceAsrSettingsCard);
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-native-engine').textContent).toContain('Apple Speech');
    });
    v2.unmount();

    // 3) PERMISSION_DENIED probe shows settings-asr-native-perm-hint guidance
    resetNativeAsrProbeCache();
    window.bfHost = {
      hostPlatform: 'harmonyos',
      asrProbe: vi.fn(async () => ({
        supported: false,
        engine: 'none' as const,
        platform: 'harmonyos' as const,
        supportsStreamingPartial: false,
        supportsOffline: false,
        reason: 'PERMISSION_DENIED',
      })),
    };
    const v3 = render(VoiceAsrSettingsCard);
    await waitFor(() => {
      expect(screen.getByTestId('settings-asr-native-perm-hint').textContent).toContain('系统设置');
    });
    expect(screen.queryByTestId('settings-asr-native-section')).toBeNull();
    v3.unmount();
  });

  it('CompactLeftDrawer reflects native ASR active state as 系统原生已开启 instead of falsely showing 未开启', async () => {
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = false;
    prefsStore.setVoiceNativeAsrEnabled(true);
    window.bfHost = {
      hostPlatform: 'harmonyos',
      asrProbe: vi.fn(async () => ({
        supported: true,
        engine: 'harmony_core_speech' as const,
        platform: 'harmonyos' as const,
        supportsStreamingPartial: true,
        supportsOffline: true,
      })),
    };

    const view = render(CompactLeftDrawer, {
      open: true,
      onClose: vi.fn(),
      onOpenSubpage: vi.fn(),
      onOpenPair: vi.fn(),
    });
    await waitFor(() => {
      expect(screen.getByTestId('phone-drawer-nav-prefs').textContent).toContain('系统原生已开启');
    });
    expect(screen.getByTestId('phone-drawer-nav-prefs').textContent).not.toContain('未开启');

    // Disabling native ASR flips drawer label back to 未开启 when backend ASR is also off
    prefsStore.setVoiceNativeAsrEnabled(false);
    await waitFor(() => {
      expect(screen.getByTestId('phone-drawer-nav-prefs').textContent).toContain('未开启');
    });
    view.unmount();
  });
});

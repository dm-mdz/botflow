import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { RPC_LINK_IDS } from '../gen/rpc.gen';
import { VoiceRecorderController, mapVoiceRecorderError } from '../lib/voice-recorder';
import type { PluginManifestSummary } from '../rpc/host_bridge';
import { mediaPreviewStore } from '../stores/media_preview.svelte';
import { pluginsStore } from '../stores/plugins.svelte';
import { prefsStore } from '../stores/prefs.svelte';
import ComposerVoiceButton from '../view/chat/ComposerVoiceButton.svelte';
import { resolveSafeStreamFrameUrl } from '../view/chat/chat-app-stream-model';
import LocalMediaGallery from '../view/common/LocalMediaGallery.svelte';
import SafeMarkdown from '../view/common/SafeMarkdown.svelte';
import {
  buildMediaPreviewTarget,
  normalizeDisplayMediaUrl,
  parseLocalMediaImageUrl,
  routeLocalFileClick,
  toEncodedFileUri,
  toLocalMediaPreviewUrl,
} from '../view/common/local-media';
import { clearMarkdownBlockCache, parseMarkdownBlocks } from '../view/common/markdown-blocks';
import PluginFramePane from '../view/plugins/PluginFramePane.svelte';
import VoiceAsrSettingsCard from '../view/settings/VoiceAsrSettingsCard.svelte';
import MediaPreviewTab from '../view/workbench/MediaPreviewTab.svelte';
import { mockRpcTransport } from './test_harness';

async function readUiTextFile(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

describe('BF-508: Desktop UI risk hardening (P0-3 local media/CSP, P1-7 plugin effect, P1-9 voice recording)', () => {
  afterEach(() => {
    vi.restoreAllMocks();
    mockRpcTransport(null);
    delete window.bfHost;
    mediaPreviewStore.closeLightbox();
    pluginsStore.plugins = [];
    pluginsStore.loaded = false;
    prefsStore.theme = 'light';
    clearMarkdownBlockCache();
  });

  it('P0-3: index.html CSP allows file: for img-src/media-src while keeping strict script/connect policy, and DOM never emits botflow:// media URLs', async () => {
    const indexHtml = await readUiTextFile('index.html');
    const cspMatch = /http-equiv="Content-Security-Policy"\s+content="([^"]+)"/i.exec(indexHtml);
    expect(cspMatch).not.toBeNull();
    const csp = cspMatch![1]!;
    expect(csp).toContain("script-src 'self'");
    expect(csp).toContain("connect-src 'self' http://127.0.0.1:* ws://127.0.0.1:*");
    expect(csp).toContain("object-src 'none'");
    expect(csp).toMatch(/img-src[^;]*\bfile:/);
    expect(csp).toMatch(/media-src[^;]*\bfile:/);

    // Local media helpers emit file:/// URIs (never botflow://) and preserve backward-compatible parsing
    expect(toEncodedFileUri('/tmp/demo/shot 1#a.png')).toBe('file:///tmp/demo/shot%201%23a.png');
    expect(toLocalMediaPreviewUrl('/tmp/demo/shot 1#a.png')).toBe('file:///tmp/demo/shot%201%23a.png');
    const winSamplePath = ['D:', 'work', 'demo', 'pic 2#b.png'].join('\\');
    expect(toLocalMediaPreviewUrl(winSamplePath)).toBe(
      'file:///D:/work/demo/pic%202%23b.png',
    );
    expect(toLocalMediaPreviewUrl('/tmp/demo.png')).not.toContain('botflow://');

    expect(parseLocalMediaImageUrl('file:///tmp/demo/shot%201%23a.png')).toBe('/tmp/demo/shot 1#a.png');
    expect(parseLocalMediaImageUrl('botflow://app/__local_media?path=%2Ftmp%2Flegacy.png')).toBe(
      '/tmp/legacy.png',
    );
    expect(parseLocalMediaImageUrl('file:///tmp/notes.txt')).toBeNull();
    expect(parseLocalMediaImageUrl('file:///tmp/../etc/passwd.png')).toBeNull();

    expect(normalizeDisplayMediaUrl('botflow://app/__local_media?path=%2Ftmp%2Flegacy.png')).toBe(
      'file:///tmp/legacy.png',
    );
    expect(normalizeDisplayMediaUrl('http://127.0.0.1:41688/file/tok_1')).toBe(
      'http://127.0.0.1:41688/file/tok_1',
    );

    const target = buildMediaPreviewTarget('/tmp/demo/shot 1#a.png');
    expect(target.url).toBe('file:///tmp/demo/shot%201%23a.png');
    expect(resolveSafeStreamFrameUrl('/tmp/demo/shot 1#a.png')).toBe(
      'file:///tmp/demo/shot%201%23a.png',
    );
    expect(resolveSafeStreamFrameUrl('botflow://app/__local_media?path=%2Ftmp%2Flegacy.png')).toBe(
      'file:///tmp/legacy.png',
    );

    // Markdown blocks & SafeMarkdown render file:/// src (never botflow://) and route click to file:/// lightbox
    const md = [
      '![chart](/tmp/demo/shot 1#a.png)',
      '',
      '<img src="botflow://app/__local_media?path=%2Ftmp%2Flegacy.png" alt="legacy" />',
    ].join('\n');
    const blocks = parseMarkdownBlocks(md, 'light');
    const joinedHtml = blocks.map((b) => b.html).join('\n');
    expect(joinedHtml).not.toContain('botflow://');
    expect(joinedHtml).toContain('file:///tmp/demo/shot%201%23a.png');
    expect(joinedHtml).toContain('file:///tmp/legacy.png');

    const mdView = render(SafeMarkdown, { source: md });
    const imgs = Array.from(mdView.container.querySelectorAll('img'));
    expect(imgs).toHaveLength(2);
    for (const img of imgs) {
      expect(img.getAttribute('src')).toMatch(/^file:\/\/\//);
      expect(img.getAttribute('src')).not.toContain('botflow://');
    }
    await fireEvent.click(imgs[0]!);
    expect(mediaPreviewStore.lightbox?.url).toBe('file:///tmp/demo/shot%201%23a.png');
    mdView.unmount();

    // LocalMediaGallery normalizes both file:/// and legacy botflow:// targets to file:///
    const gal = render(LocalMediaGallery);
    expect((screen.getByTestId('lightbox-preview-img') as HTMLImageElement).getAttribute('src')).toBe(
      'file:///tmp/demo/shot%201%23a.png',
    );
    gal.unmount();

    const galLegacy = render(LocalMediaGallery, {
      image: {
        path: '/tmp/legacy.png',
        name: 'legacy.png',
        kind: 'image',
        url: 'botflow://app/__local_media?path=%2Ftmp%2Flegacy.png',
      },
    });
    expect(
      (screen.getByTestId('lightbox-preview-img') as HTMLImageElement).getAttribute('src'),
    ).toBe('file:///tmp/legacy.png');
    galLegacy.unmount();

    // MediaPreviewTab normalizes legacy botflow:// audio URL to file:///
    const mpt = render(MediaPreviewTab, {
      file: {
        path: '/tmp/clip.mp3',
        name: 'clip.mp3',
        kind: 'audio',
        url: 'botflow://app/__local_media?path=%2Ftmp%2Fclip.mp3',
      },
    });
    expect((screen.getByTestId('media-preview-audio') as HTMLAudioElement).getAttribute('src')).toBe(
      'file:///tmp/clip.mp3',
    );
    mpt.unmount();

    // routeLocalFileClick for local image opens Lightbox with file:/// URL
    mediaPreviewStore.closeLightbox();
    expect(routeLocalFileClick('/tmp/click-shot.png')).toBe('image');
    expect(mediaPreviewStore.lightbox?.url).toBe('file:///tmp/click-shot.png');
  });

  it('P1-7: PluginFramePane preserves window message listener and pluginReady across pluginsStore.refresh() with identical fields', async () => {
    const makeManifest = (overrides: Partial<PluginManifestSummary> = {}): PluginManifestSummary => ({
      id: 'dao-code-flow',
      name: 'dao · 研发流',
      version: '1.0.0',
      description: '本地托管研发流工作台',
      origin: 'http://127.0.0.1:18080',
      entryUrl: 'http://127.0.0.1:18080',
      mode: 'loopback',
      healthPath: '/api/health',
      hasCommand: false,
      icon: 'dao-code',
      enabled: true,
      trusted: true,
      ...overrides,
    });

    let nextList: PluginManifestSummary[] = [makeManifest()];
    window.bfHost = {
      pluginList: vi.fn(async () => nextList),
    };
    pluginsStore.plugins = [makeManifest()];
    pluginsStore.loaded = true;
    prefsStore.theme = 'light';

    const addSpy = vi.spyOn(window, 'addEventListener');
    const removeSpy = vi.spyOn(window, 'removeEventListener');

    const frame = render(PluginFramePane, { pluginId: 'dao-code-flow', projId: 7 });
    const iframe = await screen.findByTestId('plugin-frame-iframe');

    const postMessageSpy = vi.fn();
    const fakeContentWindow = { postMessage: postMessageSpy } as unknown as Window;
    Object.defineProperty(iframe, 'contentWindow', {
      configurable: true,
      value: fakeContentWindow,
    });

    const msgAddsBefore = addSpy.mock.calls.filter(([ev]) => ev === 'message').length;
    const msgRemovesBefore = removeSpy.mock.calls.filter(([ev]) => ev === 'message').length;
    expect(msgAddsBefore).toBe(1);

    // Simulate plugin iframe announcing readiness
    window.dispatchEvent(
      new MessageEvent('message', {
        origin: 'http://127.0.0.1:18080',
        source: fakeContentWindow,
        data: { type: 'bf:plugin:ready', protocolVersion: 1 },
      }),
    );

    await waitFor(() => {
      expect(postMessageSpy).toHaveBeenCalledTimes(1);
    });
    expect(postMessageSpy).toHaveBeenLastCalledWith(
      expect.objectContaining({
        type: 'bf:context:update',
        pluginId: 'dao-code-flow',
        theme: 'light',
      }),
      'http://127.0.0.1:18080',
    );

    // Refresh store with a brand-new array and brand-new manifest object containing identical values
    nextList = [makeManifest()];
    await pluginsStore.refresh();

    // Message listener must NOT have been torn down or re-registered
    const msgAddsAfter = addSpy.mock.calls.filter(([ev]) => ev === 'message').length;
    const msgRemovesAfter = removeSpy.mock.calls.filter(([ev]) => ev === 'message').length;
    expect(msgRemovesAfter).toBe(msgRemovesBefore);
    expect(msgAddsAfter).toBe(msgAddsBefore);

    // Mutating theme immediately dispatches updated context -> proves pluginReady stayed true!
    prefsStore.theme = 'dark';
    await waitFor(() => {
      expect(postMessageSpy).toHaveBeenCalledTimes(2);
    });
    expect(postMessageSpy).toHaveBeenLastCalledWith(
      expect.objectContaining({
        type: 'bf:context:update',
        pluginId: 'dao-code-flow',
        theme: 'dark',
      }),
      'http://127.0.0.1:18080',
    );

    // When a real primitive field changes (e.g. plugin disabled), cleanup DOES tear down listener
    nextList = [makeManifest({ enabled: false })];
    await pluginsStore.refresh();
    await waitFor(() => {
      const removesOnDisable = removeSpy.mock.calls.filter(([ev]) => ev === 'message').length;
      expect(removesOnDisable).toBe(msgRemovesBefore + 1);
    });

    frame.unmount();
  });

  it('P1-9(1): ComposerVoiceButton starting lock prevents concurrent recorders on rapid double-click and Alt+V', async () => {
    const origMediaDevices = navigator.mediaDevices;
    const origAudioCtx = window.AudioContext;

    const deferred: {
      resolve: ((val: { ok: true; result: Record<string, unknown> }) => void) | null;
    } = { resolve: null };
    let configCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        configCalls += 1;
        return new Promise((res) => {
          deferred.resolve = res;
        });
      }
      return { ok: true, result: { ok: true } };
    });

    const trackStop = vi.fn();
    const getUserMedia = vi.fn(async () => ({
      getTracks: () => [{ stop: trackStop }],
    }));
    Object.defineProperty(navigator, 'mediaDevices', {
      configurable: true,
      value: { getUserMedia },
    });

    class RunningAudioContext {
      sampleRate = 16_000;
      state = 'running';
      destination = {};
      async resume() {}
      async close() {}
      createMediaStreamSource() {
        return { connect: vi.fn(), disconnect: vi.fn() };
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
      value: RunningAudioContext,
    });

    try {
      const view = render(ComposerVoiceButton, { onInsertTranscript: () => {} });
      const btn = screen.getByTestId('composer-voice-btn') as HTMLButtonElement;

      // Rapid double-click + Alt+V bursts while voice.asr.config.get is still pending
      void fireEvent.click(btn);
      void fireEvent.click(btn);
      window.dispatchEvent(new KeyboardEvent('keydown', { key: 'v', code: 'KeyV', altKey: true }));
      window.dispatchEvent(new KeyboardEvent('keydown', { key: 'v', code: 'KeyV', altKey: true }));

      expect(configCalls).toBe(1);
      await waitFor(() => {
        expect(btn.disabled).toBe(true);
        expect(btn.getAttribute('aria-busy')).toBe('true');
      });

      deferred.resolve?.({
        ok: true,
        result: { enabled: true, language: 'zh', format_bullets: true },
      });

      await waitFor(() => {
        expect(btn.getAttribute('aria-pressed')).toBe('true');
        expect(btn.disabled).toBe(false);
      });
      expect(getUserMedia).toHaveBeenCalledTimes(1);

      // Stop releases the single mic track cleanly
      await fireEvent.click(btn);
      await waitFor(() => {
        expect(btn.getAttribute('aria-pressed')).toBe('false');
      });
      expect(trackStop).toHaveBeenCalledTimes(1);
      view.unmount();
    } finally {
      Object.defineProperty(navigator, 'mediaDevices', { configurable: true, value: origMediaDevices });
      Object.defineProperty(window, 'AudioContext', { configurable: true, value: origAudioCtx });
    }
  });

  it('P1-9(2): VoiceRecorderController rejects and cleans up tracks/AudioContext if AudioContext stays suspended after resume()', async () => {
    const origMediaDevices = navigator.mediaDevices;
    const origAudioCtx = window.AudioContext;

    const trackStop = vi.fn();
    const ctxClose = vi.fn(async () => undefined);
    const ctxResume = vi.fn(async () => undefined);

    Object.defineProperty(navigator, 'mediaDevices', {
      configurable: true,
      value: {
        getUserMedia: vi.fn(async () => ({
          getTracks: () => [{ stop: trackStop }],
        })),
      },
    });

    class StuckSuspendedAudioContext {
      sampleRate = 16_000;
      state: AudioContextState = 'suspended';
      destination = {};
      async resume() {
        await ctxResume();
        // Remains 'suspended'
      }
      async close() {
        await ctxClose();
      }
      createMediaStreamSource() {
        return { connect: vi.fn(), disconnect: vi.fn() };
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
      value: StuckSuspendedAudioContext,
    });

    try {
      const ctrl = new VoiceRecorderController({});
      await expect(ctrl.start()).rejects.toThrow('音频采集未激活，请再次点击麦克风按钮');
      expect(ctrl.isRecording).toBe(false);
      expect(ctxResume).toHaveBeenCalledTimes(1);
      expect(trackStop).toHaveBeenCalledTimes(1);
      expect(ctxClose).toHaveBeenCalledTimes(1);
    } finally {
      Object.defineProperty(navigator, 'mediaDevices', { configurable: true, value: origMediaDevices });
      Object.defineProperty(window, 'AudioContext', { configurable: true, value: origAudioCtx });
    }
  });

  it('P1-9(3): VoiceRecorderController falls back to { audio: true } on OverconstrainedError and maps OverconstrainedError accurately', async () => {
    const origMediaDevices = navigator.mediaDevices;
    const origAudioCtx = window.AudioContext;

    // mapVoiceRecorderError distinguishes OverconstrainedError from NotFoundError
    const overErr = Object.assign(new Error('constraint failed'), { name: 'OverconstrainedError' });
    const legacyOverErr = Object.assign(new Error('constraint failed'), {
      name: 'ConstraintNotSatisfiedError',
    });
    expect(mapVoiceRecorderError(overErr)).not.toContain('未检测到可用的麦克风设备');
    expect(mapVoiceRecorderError(overErr)).toContain('不支持请求的音频采集参数');
    expect(mapVoiceRecorderError(legacyOverErr)).toContain('不支持请求的音频采集参数');
    expect(
      mapVoiceRecorderError(Object.assign(new Error('missing'), { name: 'NotFoundError' })),
    ).toContain('未检测到可用的麦克风设备');

    const trackStop = vi.fn();
    const getUserMedia = vi
      .fn()
      .mockRejectedValueOnce(overErr)
      .mockRejectedValueOnce(overErr)
      .mockResolvedValueOnce({ getTracks: () => [{ stop: trackStop }] });

    Object.defineProperty(navigator, 'mediaDevices', {
      configurable: true,
      value: { getUserMedia },
    });

    class RunningAudioContext {
      sampleRate = 16_000;
      state = 'running';
      destination = {};
      async resume() {}
      async close() {}
      createMediaStreamSource() {
        return { connect: vi.fn(), disconnect: vi.fn() };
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
      value: RunningAudioContext,
    });

    try {
      const ctrl = new VoiceRecorderController({});
      await ctrl.start();
      expect(ctrl.isRecording).toBe(true);
      expect(getUserMedia).toHaveBeenCalledTimes(3);
      expect(getUserMedia).toHaveBeenNthCalledWith(2, {
        audio: { echoCancellation: false, noiseSuppression: false, autoGainControl: false },
      });
      expect(getUserMedia).toHaveBeenNthCalledWith(3, { audio: true });
      await ctrl.stop();
      expect(trackStop).toHaveBeenCalledTimes(1);
    } finally {
      Object.defineProperty(navigator, 'mediaDevices', { configurable: true, value: origMediaDevices });
      Object.defineProperty(window, 'AudioContext', { configurable: true, value: origAudioCtx });
    }
  });

  it('P1-9(4): VoiceAsrSettingsCard displays load failure alert with retry button and disables Save until config loads', async () => {
    let shouldFail = true;
    const rpcCalls: string[] = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push(req.method);
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        if (shouldFail) {
          return { ok: false, error: { code: -1, name: 'ERR_CONN', message: 'core offline' } };
        }
        return {
          ok: true,
          result: {
            enabled: true,
            mode: 'local',
            endpoint_url: 'http://127.0.0.1:8765/v1/audio/transcriptions',
            model: 'sensevoice-v2',
            language: 'zh',
            format_bullets: true,
            has_api_key: false,
          },
        };
      }
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.set']) {
        return { ok: true, result: { ok: true, has_api_key: false } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(VoiceAsrSettingsCard);
    const loadErr = await screen.findByTestId('settings-asr-load-error');
    expect(loadErr.textContent).toContain('加载语音输入配置失败');
    expect(loadErr.textContent).toContain('core offline');

    const enabledToggle = screen.getByTestId('settings-asr-enabled-toggle') as HTMLInputElement;
    expect(enabledToggle.disabled).toBe(true);
    // Form body (including Save button) stays collapsed while unloaded/disabled
    expect(screen.queryByTestId('settings-asr-save-btn')).toBeNull();
    expect(rpcCalls).not.toContain('voice.asr.config.set');

    // Retry succeeds -> clears alert, restores loaded config (enabled=true), reveals & enables Save
    shouldFail = false;
    await fireEvent.click(screen.getByTestId('settings-asr-retry-btn'));
    await waitFor(() => {
      expect(screen.queryByTestId('settings-asr-load-error')).toBeNull();
      expect(enabledToggle.disabled).toBe(false);
      expect(enabledToggle.checked).toBe(true);
      const saveBtn = screen.getByTestId('settings-asr-save-btn') as HTMLButtonElement;
      expect(saveBtn.disabled).toBe(false);
    });

    await fireEvent.click(screen.getByTestId('settings-asr-save-btn'));
    await waitFor(() => {
      expect(rpcCalls).toContain('voice.asr.config.set');
    });
    view.unmount();
  });
});

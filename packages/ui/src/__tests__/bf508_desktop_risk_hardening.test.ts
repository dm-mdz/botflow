import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { RPC_LINK_IDS } from '@botflow/core/protocol';
import { VOICE_ERR_EMPTY, VOICE_ERR_MIC_BUSY, VOICE_ERR_MIC_PERM } from '@botflow/core/state/voice';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { mapVoiceError, VoiceSessionController } from '../components/chat/voice_session_controller';
import type { PluginManifestSummary } from '../rpc/host_bridge';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import ComposerVoiceButton from '../components/chat/ComposerVoiceButton.svelte';
import { resolveSafeStreamFrameUrl } from '../components/chat/chat_app_stream_model';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import SafeMarkdown from '../components/common/SafeMarkdown.svelte';
import {
  buildMediaPreviewTarget,
  normalizeDisplayMediaUrl,
  parseLocalMediaImageUrl,
  routeLocalFileClick,
  toEncodedFileUri,
  toLocalMediaPreviewUrl,
} from '../components/common/local_media';
import { clearMarkdownBlockCache, parseMarkdownBlocks } from '../components/common/markdown_blocks';
import PluginFramePane from '../components/settings/plugins/PluginFramePane.svelte';
import VoiceAsrSettingsCard from '../components/settings/settings/VoiceAsrSettingsCard.svelte';
import MediaPreviewTab from '../components/workbench/workbench/MediaPreviewTab.svelte';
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

    // Mock macOS host OS explicitly so POSIX /tmp/* normalization is deterministic across Win11 & macOS
    const origBfHost = (window as { bfHost?: unknown }).bfHost;
    Object.defineProperty(window, 'bfHost', {
      value: { ...(typeof origBfHost === 'object' && origBfHost ? origBfHost : {}), windowChromeStyle: 'mac' },
      configurable: true,
      writable: true,
    });
    try {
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

      // Cross-OS security guard: Windows host accepts Windows drive paths & fails closed on POSIX /tmp/*
      Object.defineProperty(window, 'bfHost', {
        value: { ...(typeof origBfHost === 'object' && origBfHost ? origBfHost : {}), windowChromeStyle: 'win' },
        configurable: true,
        writable: true,
      });
      expect(normalizeDisplayMediaUrl('botflow://app/__local_media?path=%2Ftmp%2Flegacy.png')).toBe('');
      expect(normalizeDisplayMediaUrl('botflow://app/__local_media?path=D%3A%2Fwork%2Flegacy.png')).toBe(
        'file:///D:/work/legacy.png',
      );
    } finally {
      Object.defineProperty(window, 'bfHost', {
        value: { ...(typeof origBfHost === 'object' && origBfHost ? origBfHost : {}), windowChromeStyle: 'mac' },
        configurable: true,
        writable: true,
      });
    }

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
    Object.defineProperty(window, 'bfHost', { value: origBfHost, configurable: true, writable: true });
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

  it('P1-9(1): ComposerVoiceButton starting lock prevents concurrent 5724 sessions on rapid double-click and Alt+A', async () => {
    const deferred: {
      resolve: ((val: { ok: true; result: Record<string, unknown> }) => void) | null;
    } = { resolve: null };
    let configCalls = 0;
    let startCalls = 0;
    let stopCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        configCalls += 1;
        return new Promise((res) => {
          deferred.resolve = res;
        });
      }
      if (req.linkId === RPC_LINK_IDS['voice.session.start']) {
        startCalls += 1;
        return { ok: true, result: { ok: true, session_id: 5081 } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.session.stop']) {
        stopCalls += 1;
        setTimeout(() => {
          void pushRouter.handleMessage({
            topic: TOPICS.TOPIC_VOICE,
            payload: { session_id: 5081, conv_id: 0, state: 'idle', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 0, err_code: 0 },
          });
        }, 0);
        return { ok: true, result: { ok: true, session_id: 5081, flushing: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(ComposerVoiceButton, { onInsertTranscript: () => {} });
    const btn = screen.getByTestId('composer-voice-btn') as HTMLButtonElement;

    // Rapid double-click + Alt+A bursts while voice.asr.config.get is still pending
    void fireEvent.click(btn);
    void fireEvent.click(btn);
    window.dispatchEvent(new KeyboardEvent('keydown', { key: 'a', code: 'KeyA', altKey: true }));
    window.dispatchEvent(new KeyboardEvent('keydown', { key: 'a', code: 'KeyA', altKey: true }));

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
    expect(startCalls).toBe(1);

    // Stop closes the single session cleanly via 5725
    await fireEvent.click(btn);
    await waitFor(() => {
      expect(btn.getAttribute('aria-pressed')).toBe('false');
    });
    expect(stopCalls).toBe(1);
    view.unmount();
  });

  it('P1-9(2): VoiceSessionController cleans up state when 5724 voice.session.start rejects or fails', async () => {
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.session.start']) {
        return { ok: false, error: { code: VOICE_ERR_MIC_PERM, name: 'BF_VOICE_E_MIC_PERM', message: 'permission denied' } };
      }
      return { ok: true, result: { ok: true } };
    });

    const ctrl = new VoiceSessionController({});
    await expect(ctrl.start({ convId: 0, language: 'zh' })).rejects.toThrow('麦克风权限');
    expect(ctrl.isRecording).toBe(false);
    expect(ctrl.currentSessionId).toBe(0);
    ctrl.destroy();
  });

  it('P1-9(3): mapVoiceError accurately distinguishes BF-867 error codes (-206006/-206007/-206008) & OverconstrainedError', () => {
    expect(mapVoiceError(VOICE_ERR_MIC_PERM)).toContain('麦克风权限');
    expect(mapVoiceError(VOICE_ERR_MIC_BUSY)).toContain('占用');
    expect(mapVoiceError(VOICE_ERR_EMPTY)).toContain('未检测到清晰人声');
    expect(mapVoiceError(0, 'OverconstrainedError')).toContain('不支持');
    expect(mapVoiceError(0, 'NotFoundError')).toContain('未检测到');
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

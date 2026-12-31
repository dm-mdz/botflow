import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  createIdleMobileTakeoverState,
  reduceMobileTakeoverState,
} from '@botflow/core/state/remote';
import { RemoteDeskBridge, type NativeRemoteDeskHandle } from '@botflow/core/transport';
import { resolveAfarOverlayPhase } from '../components/workbench/workbench/afar_stage_helpers';
import { connStore } from '../bindings/conn.svelte';
import { filesStore } from '../bindings/files.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { mountTerminalView } from '../components/workbench/workbench/term_xterm';
import { BrandLogo } from '../components/common';
import CompactLibraryTab from '../shells/compact/CompactLibraryTab.svelte';
import BotLibraryTab from '../components/workbench/workbench/BotLibraryTab.svelte';
import { normalizeHarnessBrand, resolveModelFamilyBrand, type BrandId } from '../lib/model_brand';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

function createMobileXtermHarness() {
  const dataListeners = new Set<(d: string) => void>();
  let taEl: HTMLTextAreaElement | null = null;
  const emitFromXterm = (d: string): void => {
    for (const cb of dataListeners) cb(d);
  };
  const fakeTerm = {
    cols: 80,
    rows: 24,
    options: { theme: {} },
    loadAddon: vi.fn(),
    attachCustomKeyEventHandler: vi.fn(),
    open: vi.fn((el: HTMLElement) => {
      const ta = document.createElement('textarea');
      ta.className = 'xterm-helper-textarea';
      el.appendChild(ta);
      taEl = ta;
    }),
    focus: vi.fn(),
    write: vi.fn(),
    clear: vi.fn(),
    reset: vi.fn(),
    onData: vi.fn((cb: (d: string) => void) => {
      dataListeners.add(cb);
      return { dispose: () => dataListeners.delete(cb) };
    }),
    dispose: vi.fn(),
  };

  const host = document.createElement('div');
  document.body.appendChild(host);
  const mounted = mountTerminalView(host, {
    forceRealXterm: true,
    createTerminal: () => fakeTerm as never,
    createFitAddon: () => ({ fit: vi.fn(), activate: vi.fn(), dispose: vi.fn() }) as never,
  });
  const received: string[] = [];
  mounted.xterm.onData((d) => received.push(d));
  return {
    ta: taEl!,
    received,
    emitFromXterm,
    cleanup() {
      mounted.dispose();
      host.remove();
    },
  };
}

function dispatchInsertText(ta: HTMLTextAreaElement, data: string): void {
  ta.value = data;
  const ev = new Event('input');
  Object.defineProperty(ev, 'inputType', { value: 'insertText' });
  Object.defineProperty(ev, 'data', { value: data });
  ta.dispatchEvent(ev);
}

describe('Build-9 Carriage B: Core RemoteDesk (BF-1090/1094/1095) + BF-1096 Terminal + BF-1085 BrandLogos', () => {
  beforeEach(() => {
    resetTestHarness();
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
  });

  describe('Core RemoteDesk Error Preservation & Rollback (BF-1090/1094/1095)', () => {
    it('mobile_takeover_reducer preserves crashed/error banner when closed push arrives with afarSessionId===null', () => {
      const base = {
        ...createIdleMobileTakeoverState(),
        transport: 'idle' as const,
        afarSessionId: null,
        afarState: 'crashed' as const,
        errorCode: 'REMOTE_DESK_DISCONNECTED',
      };
      const next = reduceMobileTakeoverState(base, {
        type: 'remote_desk_push',
        push: {
          kind: 'remote_desk_state',
          session_id: 'sid_old_1',
          host_device_id: 'dev-mac',
          viewer_device_id: 'viewer-ios',
          viewer_name: 'iPhone',
          ts_ms: 1000,
          state: 'closed',
        },
      });
      expect(next).toBe(base);
      expect(next.errorCode).toBe('REMOTE_DESK_DISCONNECTED');
      expect(next.afarState).toBe('crashed');

      // Also preserves when afarState is null but errorCode is set
      const errOnly = {
        ...createIdleMobileTakeoverState(),
        afarSessionId: null,
        afarState: null,
        errorCode: 'TICKET_EXPIRED',
      };
      const nextErrOnly = reduceMobileTakeoverState(errOnly, {
        type: 'remote_desk_push',
        push: {
          kind: 'remote_desk_state',
          session_id: 'sid_old_2',
          host_device_id: 'dev-mac',
          viewer_device_id: 'viewer-ios',
          viewer_name: 'iPhone',
          ts_ms: 1001,
          state: 'closed',
        },
      });
      expect(nextErrOnly).toBe(errOnly);
      expect(nextErrOnly.errorCode).toBe('TICKET_EXPIRED');
    });

    it('resolveAfarOverlayPhase prioritizes errorCode over escalating_afar so failures surface visibly', () => {
      expect(
        resolveAfarOverlayPhase({
          transport: 'escalating_afar',
          afarState: null,
          errorCode: 'TICKET_EXPIRED',
          metrics: null,
        }),
      ).toBe('error');
      expect(
        resolveAfarOverlayPhase({
          transport: 'escalating_afar',
          afarState: null,
          errorCode: 'REMOTE_DESK_AUTH_FAILED',
          metrics: null,
        }),
      ).toBe('error');
      expect(
        resolveAfarOverlayPhase({
          transport: 'escalating_afar',
          afarState: null,
          errorCode: null,
          metrics: null,
        }),
      ).toBe('connecting');
    });

    it('RemoteDeskBridge.switchPresentationMode rolls back native presentation if setDisplay or setInputPolicy fails/throws', async () => {
      const presCalls: string[] = [];
      const handle: NativeRemoteDeskHandle = {
        openSession: vi.fn(async () => ({ ok: true })),
        updateBounds: vi.fn(async () => undefined),
        setPresentationMode: vi.fn(async (m) => {
          presCalls.push(m);
          return { ok: true };
        }),
        setInputMode: vi.fn(async () => ({ ok: true })),
        setAudio: vi.fn(async () => ({ ok: true })),
        sendReleaseAll: vi.fn(async () => ({ ok: true })),
        closeSession: vi.fn(async () => ({ ok: true })),
      };

      // Case 1: setDisplay returns ok=false -> rolls back fullscreen -> mini_centered
      const bridge1 = new RemoteDeskBridge({
        invokeRpc: async (call) => {
          if (call.method === 'dev.remote.display.set') return { ok: false, display_id: 0, max_width: 0, max_height: 0, fps: 0 } as never;
          return { ok: true } as never;
        },
        isControlOnly: () => true,
        getNativeHandle: () => handle,
      });
      const res1 = await bridge1.switchPresentationMode({
        target_device_id: 'dev-mac',
        session_id: 'sid-1',
        presentation: 'fullscreen',
        display_id: 0,
        max_width: 1920,
        max_height: 1080,
      });
      expect(res1.ok).toBe(false);
      expect(presCalls).toEqual(['fullscreen', 'mini_centered']);

      // Case 2: setDisplay throws -> rolls back mini_centered -> fullscreen
      presCalls.length = 0;
      const bridge2 = new RemoteDeskBridge({
        invokeRpc: async () => {
          throw new Error('RPC_TIMEOUT');
        },
        isControlOnly: () => true,
        getNativeHandle: () => handle,
      });
      const res2 = await bridge2.switchPresentationMode({
        target_device_id: 'dev-mac',
        session_id: 'sid-1',
        presentation: 'mini_centered',
        display_id: 0,
        max_width: 1280,
        max_height: 720,
      });
      expect(res2.ok).toBe(false);
      expect(presCalls).toEqual(['mini_centered', 'fullscreen']);
    });

    it('remoteDeskStore.escalateToAfar closes server session when session.ok && !nativeResult.ok', async () => {
      const closedReasons: Array<{ session_id: string; reason?: string }> = [];
      mockHostBridge({
        isControlOnly: true,
        hostPlatform: 'ios',
        nativeRemoteDesk: {
          openSession: vi.fn(async () => ({ ok: false, error: 'NATIVE_DECODER_INIT_FAIL' })),
          updateBounds: vi.fn(async () => undefined),
          setPresentationMode: vi.fn(async () => ({ ok: true })),
          setInputMode: vi.fn(async () => ({ ok: true })),
          setAudio: vi.fn(async () => ({ ok: true })),
          sendReleaseAll: vi.fn(async () => ({ ok: true })),
          closeSession: vi.fn(async () => ({ ok: true })),
        },
      });
      mockRpcTransport(async (req) => {
        const method = req.method;
        const parsed = req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
        const payload = parsed.params ?? {};
        if (method === 'dev.remote_control.policy') {
          return {
            ok: true,
            result: {
              ok: true,
              allow_desktop_takeover: true,
              allow_audio_down: true,
              allow_audio_up: false,
            },
          };
        }
        if (method === 'dev.remote.session.open') {
          return {
            ok: true,
            result: {
              ok: true,
              session_id: '0123456789abcdef',
              protocol: 'af_direct_proto_v6',
              host_addrs: ['192.168.50.7'],
              video_port: 45100,
              input_port: 45101,
              audio_port: 45102,
              master_key_b64: 'AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=',
              ticket_expires_at_ms: Date.now() + 30000,
              display_id: 0,
              fps: 30,
              audio_down: true,
              audio_up_available: false,
              input_mode: 'human_exclusive',
              displays: [{ display_id: 0, name: 'Main', width: 1920, height: 1080, is_primary: true }],
            },
          };
        }
        if (method === 'dev.remote.session.close') {
          closedReasons.push({
            session_id: String(payload['session_id'] ?? ''),
            reason: String(payload['reason'] ?? ''),
          });
          return { ok: true, result: { ok: true } };
        }
        return { ok: true, result: {} };
      });

      const out = await remoteDeskStore.escalateToAfar(
        {
          target_device_id: 'dev-mac',
          viewer_device_id: 'viewer-ios',
          viewer_name: 'iPhone',
          viewer_form_factor: 'phone',
          display_id: 0,
          max_width: 1280,
          max_height: 720,
          fps: 30,
          chroma444: false,
          no_cursor: false,
          audio_down: true,
          audio_up: false,
          input_mode: 'human_exclusive',
          force_takeover: false,
          view_profile: 'mini',
        },
        { x: 0, y: 0, width: 390, height: 300 },
        'mini_centered',
      );
      expect(out.ok).toBe(false);
      await vi.waitFor(() => {
        expect(closedReasons).toEqual([{ session_id: '0123456789abcdef', reason: 'native_open_failed' }]);
      });
      expect(resolveAfarOverlayPhase(remoteDeskStore.state)).toBe('error');
    });
  });

  describe('P1 BF-1096: Terminal Uppercase Doubling on Android WebView & HarmonyOS ArkWeb', () => {
    it('emits exact 1x chars for "echo BF_B9_OK" and "echo AbC123XYZ" when lowercase is keydown-only and uppercase fires keydown + insertText', () => {
      vi.useFakeTimers();
      mockHostBridge({ isControlOnly: true, hostPlatform: 'android' });
      for (const line of ['echo BF_B9_OK', 'echo AbC123XYZ']) {
        const h = createMobileXtermHarness();
        for (const ch of line) {
          // Lowercase/digits/symbols fire keydown -> xterm.onData ONLY;
          // Uppercase A-Z fire BOTH keydown -> xterm.onData AND input(insertText)!
          h.emitFromXterm(ch);
          if (ch >= 'A' && ch <= 'Z') {
            dispatchInsertText(h.ta, ch);
          }
          vi.advanceTimersByTime(10);
        }
        vi.advanceTimersByTime(120);
        expect(h.received.join(''), `line=${line}`).toBe(line);
        h.cleanup();
      }
    });

    it('preserves legitimate deliberate double letters ("echo ll" and "echo AA") and trailing input-only space', () => {
      vi.useFakeTimers();
      mockHostBridge({ isControlOnly: true, hostPlatform: 'harmonyos' });

      // 1) Deliberate "echo ll" via keydown-only
      const h1 = createMobileXtermHarness();
      for (const ch of 'echo ll') {
        h1.emitFromXterm(ch);
        vi.advanceTimersByTime(10);
      }
      vi.advanceTimersByTime(120);
      expect(h1.received.join('')).toBe('echo ll');
      h1.cleanup();

      // 2) Deliberate "echo ll" via input-only (no native keydown)
      const h2 = createMobileXtermHarness();
      for (const ch of 'echo ll') {
        dispatchInsertText(h2.ta, ch);
        vi.advanceTimersByTime(10);
      }
      vi.advanceTimersByTime(120);
      expect(h2.received.join('')).toBe('echo ll');
      h2.cleanup();

      // 3) Deliberate "echo AA " where each 'A' fires keydown+input and trailing space fires input-only
      const h3 = createMobileXtermHarness();
      for (const ch of 'echo ') {
        h3.emitFromXterm(ch);
        vi.advanceTimersByTime(5);
      }
      h3.emitFromXterm('A');
      dispatchInsertText(h3.ta, 'A');
      vi.advanceTimersByTime(5);
      h3.emitFromXterm('A');
      dispatchInsertText(h3.ta, 'A');
      vi.advanceTimersByTime(5);
      dispatchInsertText(h3.ta, ' ');
      vi.advanceTimersByTime(120);
      expect(h3.received.join('')).toBe('echo AA ');
      h3.cleanup();

      // 4) Interleaved fast "echo AA " (two keydown 'A's before two insertText 'A's)
      const h4 = createMobileXtermHarness();
      for (const ch of 'echo ') h4.emitFromXterm(ch);
      h4.emitFromXterm('A');
      h4.emitFromXterm('A');
      dispatchInsertText(h4.ta, 'A');
      dispatchInsertText(h4.ta, 'A');
      dispatchInsertText(h4.ta, ' ');
      vi.advanceTimersByTime(120);
      expect(h4.received.join('')).toBe('echo AA ');
      h4.cleanup();
    });
  });

  describe('P1 BF-1085: Authentic MIT Brand Logos & Expanded Model Family Resolution', () => {
    it('maps GLM, MiniMax, Doubao, Grok, Llama, Mistral, Antigravity Gemini codenames, and neutral generic default', () => {
      expect(resolveModelFamilyBrand('glm-4.5', 'Zhipu GLM-4.5')).toBe('glm');
      expect(resolveModelFamilyBrand('chatglm3-6b')).toBe('glm');
      expect(normalizeHarnessBrand('zhipu')).toBe('glm');

      expect(resolveModelFamilyBrand('MiniMax-M1', 'MiniMax M1')).toBe('minimax');
      expect(resolveModelFamilyBrand('abab6.5s-chat')).toBe('minimax');
      expect(normalizeHarnessBrand('minimax')).toBe('minimax');

      expect(resolveModelFamilyBrand('doubao-1.5-pro-32k')).toBe('doubao');
      expect(resolveModelFamilyBrand('seed-1.6-thinking', undefined, 'volcengine')).toBe('doubao');
      expect(normalizeHarnessBrand('bytedance')).toBe('doubao');

      expect(resolveModelFamilyBrand('grok-3-beta')).toBe('grok');
      expect(normalizeHarnessBrand('xai')).toBe('grok');

      expect(resolveModelFamilyBrand('llama-3.3-70b-instruct')).toBe('llama');
      expect(normalizeHarnessBrand('meta')).toBe('llama');

      expect(resolveModelFamilyBrand('mistral-large-latest')).toBe('mistral');
      expect(resolveModelFamilyBrand('mixtral-8x22b')).toBe('mistral');
      expect(resolveModelFamilyBrand('codestral-2501')).toBe('mistral');

      // Antigravity Gemini codenames -> gemini; explicit agy/antigravity -> agy
      for (const codename of ['Gemini Neon (High)', 'Helium-1.5', 'Carbon-Pro', 'Hydrogen-Fast', 'Argon-Lite']) {
        expect(resolveModelFamilyBrand(codename, codename, 'agy'), codename).toBe('gemini');
      }
      expect(normalizeHarnessBrand('agy')).toBe('agy');
      expect(normalizeHarnessBrand('antigravity')).toBe('agy');

      // Unknown/empty defaults to neutral generic (NOT 'agy')
      expect(normalizeHarnessBrand('')).toBe('generic');
      expect(normalizeHarnessBrand('mystery-provider')).toBe('generic');
      expect(resolveModelFamilyBrand('completely-custom-local-llm')).toBe('generic');
    });

    it('renders all 15 MIT/neutral BrandLogo glyphs with replaced agy/kimi/opencode vectors', () => {
      const all: readonly BrandId[] = [
        'agy', 'codex', 'claude', 'gemini', 'opencode', 'deepseek', 'qwen', 'kimi',
        'glm', 'minimax', 'doubao', 'grok', 'llama', 'mistral', 'generic',
      ];
      for (const b of all) {
        const view = render(BrandLogo, { brand: b, size: 16 });
        const pathEl = view.container.querySelector('svg[data-brand] path');
        const d = pathEl?.getAttribute('d') ?? '';
        expect(view.container.querySelector('svg')?.getAttribute('data-brand')).toBe(b);
        expect(d.length).toBeGreaterThan(30);
        // Verify old hand-drawn agy/kimi/opencode stubs are uprooted
        expect(d).not.toContain('M12 2.2c.72 0 1.38.4');
        expect(d).not.toContain('M4.5 3.5h3.2v7.2l6.8-7.2');
        expect(d).not.toContain('M4 3.5h16A1.5');
        view.unmount();
      }
    });

    it('BF-1060 Electron CSP: packages/ui/index.html allows worker-src self blob while keeping script-src self and object-src none strict', () => {
      const indexHtml = fs.readFileSync(path.resolve(__dirname, '../../index.html'), 'utf-8');
      const cspMatch = /http-equiv="Content-Security-Policy"\s+content="([^"]+)"/i.exec(indexHtml);
      expect(cspMatch, 'index.html must declare Content-Security-Policy meta').toBeTruthy();
      const csp = cspMatch![1];
      expect(csp).toContain("worker-src 'self' blob:;");
      expect(csp).toContain("script-src 'self';");
      expect(csp).not.toContain("script-src 'self' 'unsafe-inline'");
      expect(csp).not.toContain("script-src 'self' 'unsafe-eval'");
      expect(csp).toContain("object-src 'none';");
      expect(csp).toContain("base-uri 'self';");
    });
  });

  describe('P1 BF-1099: CompactLibraryTab + BotLibraryTab Lazy Image & Video Thumbnails', () => {
    it('lazily loads image & video thumbnails via IntersectionObserver, falls back cleanly on error, and revokes blob URLs on unmount', async () => {
      const revoked: string[] = [];
      let disconnected = 0;
      const observedEls: Element[] = [];
      let ioCallback: ((entries: IntersectionObserverEntry[]) => void) | undefined;

      class FakeIO {
        constructor(cb: (entries: IntersectionObserverEntry[]) => void) {
          ioCallback = cb;
        }
        observe(el: Element) { observedEls.push(el); }
        unobserve() {}
        disconnect() { disconnected += 1; }
      }
      const triggerIntersect = (els: Element[]): void => {
        const cb = ioCallback;
        if (cb) cb(els.map((target) => ({ target, isIntersecting: true }) as unknown as IntersectionObserverEntry));
      };

      const origCreateObjectURL = URL.createObjectURL;
      const origRevokeObjectURL = URL.revokeObjectURL;
      const origFetch = globalThis.fetch;
      vi.stubGlobal('IntersectionObserver', FakeIO);
      URL.createObjectURL = vi.fn(() => 'blob:bf1099-thumb-1');
      URL.revokeObjectURL = vi.fn((u: string) => { revoked.push(u); });

      try {
        mockRpcTransport(async (req) => {
          const method = String(req.method);
          if (method === 'bot.library.list' || method === 'tool.file.attach.list') {
            return {
              ok: true,
              result: {
                items: [
                  { id: 101, proj_id: 7, file_path: '/work/photo.png', mime_type: 'image/png', size_bytes: 2048, created_ms: 1700000000000 },
                  { id: 102, proj_id: 7, file_path: '/work/demo.mp4', mime_type: 'video/mp4', size_bytes: 8192, created_ms: 1700000001000 },
                  { id: 103, proj_id: 7, file_path: '/work/readme.md', mime_type: 'text/markdown', size_bytes: 512, created_ms: 1700000002000 },
                ],
              },
            };
          }
          if (method === 'tool.file.preview_token') {
            const parsed = req.bodyBytes.byteLength > 0
              ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
              : {};
            const aid = Number(parsed.params?.['attach_id'] ?? parsed.params?.['id'] ?? 0);
            const p = String(parsed.params?.['file_path'] ?? parsed.params?.['path'] ?? '');
            const isVid = aid === 102 || p.endsWith('.mp4');
            return {
              ok: true,
              result: { token: isVid ? 'tok_vid' : 'tok_img', url: isVid ? '/file/tok_vid' : '/file/tok_img', max_uses: 6 },
            };
          }
          return { ok: true, result: {} };
        });

        const rpcFetch = globalThis.fetch as unknown as (input: RequestInfo | URL, init?: RequestInit) => Promise<Response>;
        vi.stubGlobal(
          'fetch',
          vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
            const url = typeof input === 'string' ? input : input instanceof URL ? input.toString() : input.url;
            if (url.includes('/file/tok_img')) {
              return { ok: true, status: 200, blob: async () => new Blob(['img'], { type: 'image/jpeg' }) } as unknown as Response;
            }
            return rpcFetch(input, init);
          }),
        );

        filesStore.items = [
          { id: 101, projId: 7, botId: 1, name: 'photo.png', filePath: '/work/photo.png', mime: 'image/png', category: 'image', sizeBytes: 2048, sha256: 'a', createdAtMs: 1700000000000 },
          { id: 102, projId: 7, botId: 1, name: 'demo.mp4', filePath: '/work/demo.mp4', mime: 'video/mp4', category: 'other', sizeBytes: 8192, sha256: 'b', createdAtMs: 1700000001000 },
          { id: 103, projId: 7, botId: 1, name: 'readme.md', filePath: '/work/readme.md', mime: 'text/markdown', category: 'doc', sizeBytes: 512, sha256: 'c', createdAtMs: 1700000002000 },
        ];

        const view = render(CompactLibraryTab, { activeProjId: 7 });
        // Only image + video rows should be observed (doc row skipped)
        expect(observedEls.length).toBe(2);
        // Before intersecting, no <img> or <video> thumb rendered yet (strict lazy loading!)
        expect(view.container.querySelector('[data-testid="phone-lib-thumb-img-101"]')).toBeNull();
        expect(view.container.querySelector('[data-testid="phone-lib-thumb-video-102"]')).toBeNull();

        triggerIntersect(observedEls);

        await vi.waitFor(() => {
          const img = view.container.querySelector('[data-testid="phone-lib-thumb-img-101"]') as HTMLImageElement | null;
          const vid = view.container.querySelector('[data-testid="phone-lib-thumb-video-102"]') as HTMLVideoElement | null;
          expect(img).toBeTruthy();
          expect(img?.getAttribute('loading')).toBe('lazy');
          expect(img?.getAttribute('decoding')).toBe('async');
          expect(img?.getAttribute('src')).toBe('blob:bf1099-thumb-1');
          expect(vid).toBeTruthy();
          expect(vid?.getAttribute('preload')).toBe('metadata');
          expect(vid?.getAttribute('src')).toContain('/file/tok_vid#t=0.01');
        });

        // Trigger error fallback on video -> reverts cleanly to icon
        const vidEl = view.container.querySelector('[data-testid="phone-lib-thumb-video-102"]')!;
        await fireEvent.error(vidEl);
        await vi.waitFor(() => {
          expect(view.container.querySelector('[data-testid="phone-lib-thumb-video-102"]')).toBeNull();
        });

        // Unmount must disconnect IntersectionObserver and revoke image blob URL
        view.unmount();
        expect(disconnected).toBeGreaterThanOrEqual(1);
        expect(revoked).toContain('blob:bf1099-thumb-1');

        // Also verify BotLibraryTab list rows wire lazy thumbnails + unmount cleanup
        observedEls.length = 0;
        connStore.status = 'connected';
        const botView = render(BotLibraryTab, { projId: 7 });
        await vi.waitFor(() => {
          expect(observedEls.length).toBe(2);
        });
        triggerIntersect(observedEls);
        await vi.waitFor(() => {
          expect(botView.container.querySelector('[data-testid="bot-library-thumb-img-101"]')).toBeTruthy();
          expect(botView.container.querySelector('[data-testid="bot-library-thumb-video-102"]')).toBeTruthy();
        });
        botView.unmount();
        expect(disconnected).toBeGreaterThanOrEqual(2);
      } finally {
        URL.createObjectURL = origCreateObjectURL;
        URL.revokeObjectURL = origRevokeObjectURL;
        vi.stubGlobal('fetch', origFetch);
      }
    });
  });
});

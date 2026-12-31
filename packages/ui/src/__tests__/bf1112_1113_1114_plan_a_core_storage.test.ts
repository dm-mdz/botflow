import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { calibrateRemoteTicketTiming } from '@botflow/core/transport';
import { purgeAccountStores } from '../bindings/account_switch_purge';
import { VoiceSessionController } from '../bindings/actions/voice_rpc_actions';
import { botTaskPlanStore } from '../bindings/bot_task_plan_cache.svelte';
import { cuaSidecarStore } from '../bindings/cua_sidecar.svelte';
import { filesStore } from '../bindings/files.svelte';
import { mcpNoticeStore } from '../bindings/mcp_notice.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { terminalSessionsStore } from '../bindings/terminal_sessions.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import {
  buildPlushCacheKey,
  clearPlushAvatarCache,
  evictPlushLookCache,
  getPlushDataUrlSync,
  readPlushDataUrl,
  writePlushDataUrl,
} from '../components/common/plush_avatar_cache';
import { clearFilesThumbQueue, createFilesThumbLoader } from '../components/workbench/files/files_thumb_queue';
import { observeHostServerClock, resetHostServerClock } from '../lib/server_clock';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

describe('Plan A Carriage 2: BF-1112 + BF-1113 + BF-1114 + Voice onError + Plush IDB', () => {
  beforeEach(() => {
    resetTestHarness();
    resetHostServerClock();
    remoteDeskStore.reset();
    clearPlushAvatarCache({ clearHints: true, resetLegacyCleanupFlag: true });
  });

  afterEach(() => {
    remoteDeskStore.dispose();
    clearPlushAvatarCache({ clearHints: true, resetLegacyCleanupFlag: true });
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  });

  it('BF-1112: wires all 5 NativeRemoteDeskHandle callbacks, detaches cleanly, and fires RPC 6437 on onFatalError before teardown', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    const unsubs = Array.from({ length: 7 }, () => vi.fn());
    let cbReady: ((info: Record<string, unknown>) => void) | undefined;
    let cbState: ((st: Record<string, unknown>) => void) | undefined;
    let cbPres: ((ev: { mode: 'mini_centered' | 'fullscreen'; raw?: Record<string, unknown> }) => void) | undefined;
    let cbDisp: ((req: Record<string, unknown>) => void) | undefined;
    let cbExit: ((ev: { reason: string; raw?: Record<string, unknown> }) => void) | undefined;
    let cbFatal: ((err: { code: string; message: string }) => void) | undefined;

    mockRpcTransport(async (req) => {
      const parsed = req.bodyBytes.byteLength > 0
        ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
        : {};
      rpcCalls.push({ method: String(req.method), params: parsed.params ?? {} });
      if (req.method === 'dev.remote_control.policy') return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
      if (req.method === 'dev.remote.status') return { ok: true, result: { ok: true, allow_desktop_takeover: true, displays: [{ display_id: 0, name: 'Main', width: 2560, height: 1440, is_primary: true }, { display_id: 1, name: 'Side', width: 1920, height: 1080, is_primary: false }] } };
      if (req.method === 'dev.remote.session.open') {
        return {
          ok: true,
          result: {
            ok: true, session_id: 'sid_bf1112', host_device_id: 'mac-01', host_os: 'darwin',
            protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
            master_key_b64: 'SECRET', ticket_expires_at_ms: Date.now() + 30_000,
            host_addrs: ['192.168.50.7'], video_port: 51000, input_port: 51001, audio_port: 51002,
            audio_down: true, audio_up_available: false, display_id: 0, width: 1280, height: 720, fps: 30,
            chroma444: false, no_cursor: false, input_mode: 'human_exclusive',
            displays: [{ display_id: 0, name: 'Main', width: 2560, height: 1440, is_primary: true }, { display_id: 1, name: 'Side', width: 1920, height: 1080, is_primary: false }],
          },
        };
      }
      return { ok: true, result: { ok: true, closed: true, session_id: 'sid_bf1112', display_id: 1, width: 1920, height: 1080, fps: 60 } };
    });

    const closeNative = vi.fn(async () => ({ ok: true }));
    mockHostBridge({
      nativeRemoteDesk: {
        openSession: vi.fn(async () => ({ ok: true })),
        updateBounds: vi.fn(async () => undefined),
        setPresentationMode: vi.fn(async () => ({ ok: true })),
        setInputMode: vi.fn(async () => ({ ok: true })),
        setAudio: vi.fn(async () => ({ ok: true })),
        sendReleaseAll: vi.fn(async () => ({ ok: true })),
        closeSession: closeNative,
        onMetrics: vi.fn(() => unsubs[0]!),
        onFatalError: vi.fn((cb) => { cbFatal = cb; return unsubs[1]!; }),
        onReady: vi.fn((cb) => { cbReady = cb; return unsubs[2]!; }),
        onState: vi.fn((cb) => { cbState = cb; return unsubs[3]!; }),
        onPresentationRequested: vi.fn((cb) => { cbPres = cb; return unsubs[4]!; }),
        onDisplaySetRequested: vi.fn((cb) => { cbDisp = cb; return unsubs[5]!; }),
        onExitRequested: vi.fn((cb) => { cbExit = cb; return unsubs[6]!; }),
      },
    });

    const opened = await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'mac-01', hostDeviceName: 'MacMini', viewerDeviceId: 'desk-1', viewerName: 'Desk',
    });
    expect(opened.ok).toBe(true);
    expect(cbReady && cbState && cbPres && cbDisp && cbExit && cbFatal).toBeTruthy();

    cbReady?.({ state: 'wait_handshake' });
    expect(remoteDeskStore.state.afarState).toBe('wait_handshake');

    cbState?.({ state: 'streaming' });
    expect(remoteDeskStore.state.afarState).toBe('streaming');

    cbPres?.({ mode: 'fullscreen', raw: {} });
    expect(remoteDeskStore.state.presentation).toBe('fullscreen');
    expect(remoteDeskStore.state.viewProfile).toBe('full');

    cbDisp?.({ displayId: 1, maxWidth: 1920, maxHeight: 1080, fps: 60 });
    await vi.waitFor(() => {
      expect(rpcCalls.some((c) => c.method === 'dev.remote.display.set' && c.params['display_id'] === 1)).toBe(true);
    });

    // Fatal error MUST capture activeSid/targetId before teardown and fire RPC 6437 close
    cbFatal?.({ code: 'DECODER_CRASH', message: 'crash' });
    await vi.waitFor(() => {
      expect(rpcCalls.some((c) => c.method === 'dev.remote.session.close' && c.params['session_id'] === 'sid_bf1112' && c.params['reason'] === 'DECODER_CRASH')).toBe(true);
    });
    for (const u of unsubs) expect(u).toHaveBeenCalledTimes(1);

    // Re-open & test onExitRequested
    rpcCalls.length = 0;
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'mac-01', hostDeviceName: 'MacMini', viewerDeviceId: 'desk-1', viewerName: 'Desk',
    });
    cbExit?.({ reason: 'esc_key', raw: {} });
    await vi.waitFor(() => {
      expect(rpcCalls.some((c) => c.method === 'dev.remote.session.close' && c.params['reason'] === 'esc_key')).toBe(true);
      expect(remoteDeskStore.state.transport).toBe('idle');
    });
  });

  it('BF-1114: calibrates ticketExpiresAtMs & bounded ticketTtlMs under positive and negative host clock skew', async () => {
    const fixedLocalNow = 1_750_000_000_000;
    // Host +180s ahead of client
    const pos = calibrateRemoteTicketTiming(fixedLocalNow + 180_000 + 25_000, {
      getHostClockOffsetMs: () => 180_000,
      nowMs: () => fixedLocalNow,
    });
    expect(pos.ticketTtlMs).toBe(25_000);
    expect(pos.ticketExpiresAtMs).toBe(fixedLocalNow + 25_000);

    // Host -180s behind client
    const neg = calibrateRemoteTicketTiming(fixedLocalNow - 180_000 + 40_000, {
      getHostClockOffsetMs: () => -180_000,
      nowMs: () => fixedLocalNow,
    });
    expect(neg.ticketTtlMs).toBe(40_000);
    expect(neg.ticketExpiresAtMs).toBe(fixedLocalNow + 40_000);

    // Clamping bounds 1_000..60_000ms
    expect(calibrateRemoteTicketTiming(fixedLocalNow + 50, { nowMs: () => fixedLocalNow }).ticketTtlMs).toBe(1_000);
    expect(calibrateRemoteTicketTiming(fixedLocalNow + 500_000, { nowMs: () => fixedLocalNow }).ticketTtlMs).toBe(60_000);

    // Live wiring through remoteDeskStore + server_clock.ts
    const localNow = Date.now();
    observeHostServerClock(localNow - 120_000, localNow); // host 120s behind
    const openNative = vi.fn(async () => ({ ok: true }));
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.remote_control.policy' || req.method === 'dev.remote.status') {
        return { ok: true, result: { ok: true, allow_desktop_takeover: true, displays: [] } };
      }
      return {
        ok: true,
        result: {
          ok: true, session_id: 'sid_skew', host_device_id: 'mac-01', host_os: 'darwin',
          protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
          master_key_b64: 'K', ticket_expires_at_ms: (localNow - 120_000) + 35_000,
          host_addrs: ['192.168.50.7'], video_port: 51000, input_port: 51001, audio_port: 51002,
          audio_down: true, audio_up_available: false, display_id: 0, width: 1280, height: 720, fps: 30,
          chroma444: false, no_cursor: false, input_mode: 'human_exclusive', displays: [],
        },
      };
    });
    mockHostBridge({
      nativeRemoteDesk: {
        openSession: openNative, updateBounds: vi.fn(async () => undefined),
        setInputMode: vi.fn(async () => ({ ok: true })), setAudio: vi.fn(async () => ({ ok: true })),
        sendReleaseAll: vi.fn(async () => ({ ok: true })), closeSession: vi.fn(async () => ({ ok: true })),
      },
    });
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'mac-01', hostDeviceName: 'MacMini', viewerDeviceId: 'ios-1', viewerName: 'iPhone',
    });
    const passedTicket = (openNative.mock.calls[0] as unknown as [{ ticketExpiresAtMs: number; ticketTtlMs: number }])[0];
    expect(passedTicket.ticketTtlMs).toBeGreaterThanOrEqual(33_000);
    expect(passedTicket.ticketTtlMs).toBeLessThanOrEqual(37_000);
    expect(passedTicket.ticketExpiresAtMs).toBeGreaterThan(Date.now() + 25_000);
  });

  it('BF-1113: purgeAccountStores atomically resets all omitted stores and clears thumb & plush caches via hooks', async () => {
    const revoked: string[] = [];
    const origCreate = URL.createObjectURL;
    const origRevoke = URL.revokeObjectURL;
    const origFetch = globalThis.fetch;
    URL.createObjectURL = vi.fn(() => 'blob:bf1113-thumb');
    URL.revokeObjectURL = vi.fn((u: string) => { revoked.push(u); });

    try {
      // Seed all previously omitted stores
      vaultStore.items = [{ refId: 'v1', name: 'Secret', kind: 'api_key', updatedAtMs: 1 } as never];
      vaultStore.loaded = true;
      vaultStore.dirty = true;
      vaultStore.loadError = 'err';
      voiceAsrConfigStore.loaded = true;
      pluginsStore.plugins = [{ id: 'p1', name: 'P1', version: '1', description: '', origin: '', entryUrl: '', enabled: true, trusted: true, mode: 'static', hasCommand: false }];
      pluginsStore.loaded = true;
      filesStore.items = [{ id: 1, projId: 7, name: 'a.png', category: 'image', mime: 'image/png', sizeBytes: 10, sha256: 'x', createdAtMs: 1 }];
      filesStore.selectedIds = [1];
      terminalSessionsStore.save(7, { sessions: [{ id: 1, label: 'bash' }], activeTermId: 1, nextSeq: 2 });
      mediaPreviewStore.openLightbox({ path: '/a.png', name: 'a.png', kind: 'image', url: '/file/a' });
      mediaPreviewStore.openWorkbenchFile({ path: '/b.md', name: 'b.md', kind: 'text', url: '/file/b' });
      sidebarTreeStore.loadedConvProjects.add(7);
      mcpNoticeStore.markDirty();
      const spyBotPlan = vi.spyOn(botTaskPlanStore, 'reset');
      const spyCua = vi.spyOn(cuaSidecarStore, 'reset');

      // Seed plush avatar memory cache + files thumb loader
      await writePlushDataUrl('cloud|#4D8DFF|sparkle', 36, 'data:image/webp;base64,AAAA');
      expect(getPlushDataUrlSync('cloud|#4D8DFF|sparkle', 36)).toBe('data:image/webp;base64,AAAA');

      mockRpcTransport(async () => ({ ok: true, result: { token: 't1', url: '/file/t1', max_uses: 6 } }));
      const rpcFetch = globalThis.fetch as unknown as (input: RequestInfo | URL, init?: RequestInit) => Promise<Response>;
      vi.stubGlobal('fetch', vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
        const u = typeof input === 'string' ? input : input instanceof URL ? input.toString() : input.url;
        if (u.includes('/file/t1')) return { ok: true, status: 200, blob: async () => new Blob(['x'], { type: 'image/jpeg' }) } as unknown as Response;
        return rpcFetch(input, init);
      }));

      const loader = createFilesThumbLoader({ getProjId: () => 7, getWorkdir: () => undefined });
      const item = { id: 99, proj_id: 7, file_path: '/work/a.png', mime_type: 'image/png', size_bytes: 10, created_ms: 1 };
      loader.requestVisible(item);
      await vi.waitFor(() => {
        expect(loader.thumbFor(item)).toBe('blob:bf1113-thumb');
      });

      const summary = purgeAccountStores({ nextAccountId: 'acct_next' });
      expect(summary.purgedStoreCount).toBe(22);
      expect(summary.purgedHookCount).toBeGreaterThanOrEqual(2);

      expect(vaultStore.items).toEqual([]);
      expect(vaultStore.loaded).toBe(false);
      expect(vaultStore.dirty).toBe(false);
      expect(vaultStore.loadError).toBeNull();
      expect(voiceAsrConfigStore.loaded).toBe(false);
      expect(pluginsStore.plugins).toEqual([]);
      expect(pluginsStore.loaded).toBe(false);
      expect(filesStore.items).toEqual([]);
      expect(filesStore.selectedIds).toEqual([]);
      expect(terminalSessionsStore.get(7)).toBeNull();
      expect(mediaPreviewStore.lightbox).toBeNull();
      expect(mediaPreviewStore.workbenchFile).toBeNull();
      expect(sidebarTreeStore.loadedConvProjects.has(7)).toBe(false);
      expect(mcpNoticeStore.dirty).toBe(false);
      expect(spyBotPlan).toHaveBeenCalled();
      expect(spyCua).toHaveBeenCalled();
      expect(getPlushDataUrlSync('cloud|#4D8DFF|sparkle', 36)).toBeNull();
      expect(loader.thumbFor(item)).toBeNull();
      expect(revoked).toContain('blob:bf1113-thumb');
      clearFilesThumbQueue();
      loader.dispose();
    } finally {
      URL.createObjectURL = origCreate;
      URL.revokeObjectURL = origRevoke;
      vi.stubGlobal('fetch', origFetch);
    }
  });

  it('Voice P1: bf-native-mic-error invokes onError + onSessionEnd and cancels backend session cleanly', async () => {
    const cancelled: number[] = [];
    const errors: string[] = [];
    let ended = 0;
    const stopNative = vi.fn(async () => ({ ok: true }));
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: 505 } };
      if (req.method === 'voice.session.cancel') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { session_id?: number } };
        cancelled.push(Number(parsed.params?.session_id ?? 0));
      }
      return { ok: true, result: { ok: true } };
    });
    mockHostBridge({
      nativeMicStart: vi.fn(async () => ({ ok: true })),
      nativeMicStop: stopNative,
    });

    const ctrl = new VoiceSessionController({
      onError: (m) => errors.push(m),
      onSessionEnd: () => { ended += 1; },
    });
    await ctrl.start({ convId: 12 });
    expect(ctrl.isRecording).toBe(true);

    window.dispatchEvent(new CustomEvent('bf-native-mic-error', { detail: { code: 'MIC_READ_FAILED', message: 'AudioRecord read error -3' } }));
    await vi.waitFor(() => {
      expect(ctrl.isRecording).toBe(false);
      expect(errors.length).toBe(1);
      expect(ended).toBe(1);
      expect(cancelled).toContain(505);
      expect(stopNative).toHaveBeenCalledTimes(1);
    });
  });

  it('Cat 3 P1: plush_avatar_cache deletes legacy v1 DB once, evicts IDB keys on evictPlushLookCache, and recovers after onerror/onclose', async () => {
    const deletedDbs: string[] = [];
    const storeMap = new Map<string, { key: string; dataUrl: string; bytes: number; lastUsedMs: number }>();
    let openCalls = 0;
    let failFirstOpen = true;
    const dbRef: { current: { onclose?: (() => void) | null; onversionchange?: (() => void) | null; close: () => void } | null } = { current: null };

    const fakeIdb = {
      deleteDatabase: vi.fn((name: string) => {
        deletedDbs.push(name);
        return {};
      }),
      open: vi.fn(() => {
        openCalls += 1;
        const req: Record<string, unknown> = { result: null };
        queueMicrotask(() => {
          if (failFirstOpen) {
            failFirstOpen = false;
            (req.onerror as (() => void) | undefined)?.();
            return;
          }
          const db = {
            objectStoreNames: { contains: () => true },
            onclose: null as (() => void) | null,
            onversionchange: null as (() => void) | null,
            close: vi.fn(),
            transaction: () => {
              const tx: Record<string, unknown> = {};
              tx.objectStore = () => ({
                put: (rec: { key: string; dataUrl: string; bytes: number; lastUsedMs: number }) => {
                  storeMap.set(rec.key, rec);
                  queueMicrotask(() => (tx.oncomplete as (() => void) | undefined)?.());
                },
                get: (k: string) => {
                  const r: Record<string, unknown> = { result: storeMap.get(k) };
                  queueMicrotask(() => (r.onsuccess as (() => void) | undefined)?.());
                  return r;
                },
                getAll: () => {
                  const r: Record<string, unknown> = { result: Array.from(storeMap.values()) };
                  queueMicrotask(() => (r.onsuccess as (() => void) | undefined)?.());
                  return r;
                },
                delete: (k: string) => {
                  storeMap.delete(k);
                },
              });
              return tx;
            },
          };
          dbRef.current = db;
          req.result = db;
          (req.onsuccess as (() => void) | undefined)?.();
        });
        return req;
      }),
    };
    vi.stubGlobal('indexedDB', fakeIdb);

    // 1st open fails -> dbPromise resets -> deletes v1 DB ONCE
    const miss = await readPlushDataUrl('round|#112233|sparkle', 36);
    expect(miss).toBeNull();
    expect(deletedDbs).toEqual(['bf-plush-avatar-cache']);

    // 2nd open succeeds after error recovery (does NOT re-delete v1 DB)
    await writePlushDataUrl('round|#112233|sparkle', 36, 'data:image/webp;base64,BBBB');
    expect(openCalls).toBe(2);
    expect(deletedDbs).toEqual(['bf-plush-avatar-cache']);
    const expectedKey = buildPlushCacheKey('round|#112233|sparkle', 36);
    expect(storeMap.has(expectedKey)).toBe(true);

    // evictPlushLookCache deletes matching lookKey@* from BOTH memory AND IDB!
    evictPlushLookCache('round|#112233|sparkle');
    await vi.waitFor(() => {
      expect(storeMap.has(expectedKey)).toBe(false);
    });

    // Simulate mobile WebView background suspend (db.onclose) -> next open re-establishes DB
    dbRef.current?.onclose?.();
    await writePlushDataUrl('drop|#445566|smile', 56, 'data:image/webp;base64,CCCC');
    expect(openCalls).toBe(3);
  });

  it('BF-1113 P1-1 (R1230-063814): in-flight thumb fetch from Account A resolving after purgeAccountStores revokes stale blob and never pollutes Account B', async () => {
    const revoked: string[] = [];
    const origCreate = URL.createObjectURL;
    const origRevoke = URL.revokeObjectURL;
    const origFetch = globalThis.fetch;
    let blobSeq = 0;
    URL.createObjectURL = vi.fn(() => `blob:bf1113-race-${++blobSeq}`);
    URL.revokeObjectURL = vi.fn((u: string) => { revoked.push(u); });

    let releaseAcctABlob: (() => void) | undefined;
    const acctABlobGate = new Promise<void>((resolve) => { releaseAcctABlob = resolve; });
    let tokenSeq = 0;
    let blobFetchStarted = false;

    try {
      mockRpcTransport(async () => ({
        ok: true,
        result: { token: `tok_${++tokenSeq}`, url: `/file/tok_${tokenSeq}`, max_uses: 6 },
      }));
      const rpcFetch = globalThis.fetch as unknown as (input: RequestInfo | URL, init?: RequestInit) => Promise<Response>;
      vi.stubGlobal('fetch', vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
        const u = typeof input === 'string' ? input : input instanceof URL ? input.toString() : input.url;
        if (u.includes('/file/tok_1')) {
          blobFetchStarted = true;
          await acctABlobGate;
          return { ok: true, status: 200, blob: async () => new Blob(['acctA'], { type: 'image/jpeg' }) } as unknown as Response;
        }
        if (u.includes('/file/tok_2')) {
          return { ok: true, status: 200, blob: async () => new Blob(['acctB'], { type: 'image/jpeg' }) } as unknown as Response;
        }
        return rpcFetch(input, init);
      }));

      const loader = createFilesThumbLoader({ getProjId: () => 7, getWorkdir: () => undefined });
      const item = { id: 404, proj_id: 7, file_path: '/work/secret.png', mime_type: 'image/png', size_bytes: 128, created_ms: 1 };

      // Account A kicks off fetch and actually enters /file/tok_1 blob fetch mid-flight
      loader.requestVisible(item);
      await vi.waitFor(() => { expect(blobFetchStarted).toBe(true); });

      // Account switches to Account B BEFORE Account A's blob resolves!
      purgeAccountStores({ nextAccountId: 'acct_b' });

      // Now Account A's stale blob resolves late -> MUST revoke blob:bf1113-race-1 and NEVER pollute resolvedThumbs
      releaseAcctABlob?.();
      await vi.waitFor(() => {
        expect(revoked).toContain('blob:bf1113-race-1');
      });
      expect(loader.thumbFor(item)).toBeNull();

      // Account B requesting the same item ID gets its own clean fresh blob
      loader.requestVisible(item);
      await vi.waitFor(() => {
        expect(loader.thumbFor(item)).toBe('blob:bf1113-race-2');
      });
      loader.dispose();
    } finally {
      URL.createObjectURL = origCreate;
      URL.revokeObjectURL = origRevoke;
      vi.stubGlobal('fetch', origFetch);
    }
  });
});

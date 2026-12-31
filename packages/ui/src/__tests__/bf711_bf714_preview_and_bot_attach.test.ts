import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { type RpcTransportRequest } from '../rpc/client';
import {
  DEFAULT_RPC_TIMEOUT_MS,
  PREVIEW_TOKEN_RPC_TIMEOUT_MS,
  resolveRpcTimeout,
} from '../rpc/http_transport';
import { normalizeChatMessage } from '../bindings/chat_normalizers';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerAttachmentsBar from '../components/chat/ComposerAttachmentsBar.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import {
  isCrossDeviceOrAmbiguousOrigin,
  routeLocalFileClick,
  savePreviewFileToHost,
} from '../components/common/local_media';
import { issueAttachPreviewToken } from '../components/workbench/files/file_attach_helpers';
import { listAttachItems, openFileSmart } from '../components/workbench/files/file_selection_model';
import {
  buildLibraryArtifacts,
  buildPreviewTokenParams,
  fetchLibraryItems,
  triggerLibraryPreviewClick,
} from '../components/workbench/workbench/bot_library_model';
import BotLibraryTab from '../components/workbench/workbench/BotLibraryTab.svelte';
import MediaPreviewTab from '../components/workbench/workbench/MediaPreviewTab.svelte';
import { mockHostBridge, mockRpcTransport } from './test_harness';

function decodeParams(req: RpcTransportRequest): Record<string, unknown> {
  const txt = req.bodyJson ?? new TextDecoder().decode(req.bodyBytes);
  return ((JSON.parse(txt) as { params?: Record<string, unknown> }).params ?? {});
}

function okResp<T>(result: T): { ok: true; result: T } {
  return { ok: true, result };
}

function setHost(patch: Record<string, unknown> | undefined): void {
  (window as unknown as { bfHost?: Record<string, unknown> }).bfHost = patch;
}

const localTmp = (name: string): string =>
  ((globalThis as { process?: { platform?: string } }).process?.platform === 'win32'
    ? `C:/tmp/${name}`
    : `/tmp/${name}`);

describe('Train-4B BF-711 (S1223-152656 Option A P1.1+P1.2) & BF-714 (bot attachments)', () => {
  const origFetch = globalThis.fetch;

  beforeEach(() => {
    cleanup();
    mediaPreviewStore.closeLightbox();
    mediaPreviewStore.clearWorkbenchFile();
    clusterStore.nodes = [];
    clusterStore.status = {
      ...clusterStore.status,
      role: 'STANDALONE',
      primaryDeviceId: 'dev-local',
      localDeviceId: 'dev-local',
    };
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj_1',
        name: 'P1',
        description: '',
        workspacePath: '/tmp/p1',
        archived: false,
        managerBotId: 10,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 10,
        projId: 1,
        groupId: null,
        name: 'Bot10',
        role: 'worker',
        vendor: 'codex',
        model: 'gpt-5.3-codex',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: false,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-primary',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
    setHost({
      apiBaseUrl: 'http://127.0.0.1:41688',
      wsUrl: 'ws://127.0.0.1:41688/ws',
      authToken: 'tok',
      hostPlatform: 'desktop',
      isControlOnly: false,
    });
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    globalThis.fetch = origFetch;
    setHost(undefined);
    vi.restoreAllMocks();
  });

  it('P1.1 S1223-152656 Option A: Follower/remote-primary routes ALL 3 MP4/file cases through 5696 MediaPreviewTab with ZERO openExternalPath', async () => {
    const openedNative: string[] = [];
    setHost({
      apiBaseUrl: 'http://127.0.0.1:41688',
      wsUrl: 'ws://127.0.0.1:41688/ws',
      authToken: 'tok',
      hostPlatform: 'desktop',
      windowChromeStyle: 'mac',
      isControlOnly: false,
      openPathSafe: async (p: string) => { openedNative.push(p); return { ok: true }; },
      openExternalPath: async (p: string) => { openedNative.push(p); return { ok: true }; },
    });

    // Set Follower mode: role === 'FOLLOWER_SYNCED', localDeviceId === 'dev-follower'
    clusterStore.status = {
      ...clusterStore.status,
      role: 'FOLLOWER_SYNCED',
      primaryDeviceId: 'dev-primary',
      localDeviceId: 'dev-follower',
    };

    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.attach.list') {
        return okResp({
          items: [
            // Case (a): matching localDeviceId, no sha256
            { id: 1, proj_id: 1, file_path: '/tmp/case-a.mp4', mime_type: 'video/mp4', size_bytes: 1024, created_ms: 100, device_id: 'dev-follower' },
            // Case (b): absent deviceId
            { id: 2, proj_id: 1, file_path: '/tmp/case-b.mp4', mime_type: 'video/mp4', size_bytes: 1024, created_ms: 200 },
            // Case (c): remote deviceId + sha256
            { id: 3, proj_id: 1, file_path: '/tmp/case-c.mp4', mime_type: 'video/mp4', size_bytes: 1024, created_ms: 300, origin_device_id: 'dev-primary', sha256: 'abc123' },
          ],
        });
      }
      if (req.method === 'tool.file.preview_token') {
        return okResp({ token: 'tok_5696', url: '/file/tok_5696', max_uses: 6 });
      }
      return okResp({});
    });

    // Verify listAttachItems parses sha256 & deviceId
    const attachItems = await listAttachItems(1, (arr) => [...arr]);
    expect(attachItems[0]?.deviceId).toBe('dev-follower');
    expect(attachItems[1]?.deviceId).toBeUndefined();
    expect(attachItems[2]?.deviceId).toBe('dev-primary');
    expect(attachItems[2]?.sha256).toBe('abc123');

    // ALL 3 cases via file-selection-model.openFileSmart -> MediaPreviewTab, 0 native OS calls!
    for (const item of attachItems) {
      mediaPreviewStore.clearWorkbenchFile();
      openFileSmart(item, '/tmp/p1');
      expect(mediaPreviewStore.workbenchFile?.path).toBe(item.file_path);
      expect(mediaPreviewStore.workbenchFile?.url).toBe('');
      expect(routerStore.workbenchTab).toBe('preview');
    }
    expect(openedNative).toHaveLength(0);

    // ALL 3 cases via bot-library-model.fetchLibraryItems + triggerLibraryPreviewClick -> MediaPreviewTab, 0 native OS calls!
    const libRaw = await fetchLibraryItems(1);
    const libArts = buildLibraryArtifacts(libRaw);
    for (const art of libArts) {
      mediaPreviewStore.clearWorkbenchFile();
      triggerLibraryPreviewClick({
        item: art,
        activeItem: art,
        activePreviewUrl: null,
        activeAbsPath: art.raw.file_path,
        workdir: '/tmp/p1',
        onRequestToken: () => {},
      });
      expect(mediaPreviewStore.workbenchFile?.path).toBe(art.raw.file_path);
      expect(mediaPreviewStore.workbenchFile?.url).toBe('');
    }
    expect(openedNative).toHaveLength(0);

    // Verify 5696 drops work_dir/root_dir and bumps max_uses: 6
    const p1 = buildPreviewTokenParams(libArts[0]!, 1, '/tmp/p1');
    expect(p1.work_dir).toBeUndefined();
    expect(p1.root_dir).toBeUndefined();
    expect(p1.max_uses).toBe(6);

    const tokenCalls: Record<string, unknown>[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        tokenCalls.push(decodeParams(req));
        return okResp({ token: 'tok_a', url: '/file/tok_a', max_uses: 6 });
      }
      return okResp({});
    });
    await issueAttachPreviewToken(attachItems[2]!, 1, '/tmp/p1');
    expect(tokenCalls[0]?.work_dir).toBeUndefined();
    expect(tokenCalls[0]?.root_dir).toBeUndefined();
    expect(tokenCalls[0]?.max_uses).toBe(6);
    expect(tokenCalls[0]?.sha256).toBe('abc123');
    expect(tokenCalls[0]?.device_id).toBe('dev-primary');

    // Proven local Desktop (non-Follower) still allows raw OS openExternalPath
    clusterStore.status = {
      ...clusterStore.status,
      role: 'STANDALONE',
      primaryDeviceId: 'dev-local',
      localDeviceId: 'dev-local',
    };
    expect(isCrossDeviceOrAmbiguousOrigin('/tmp/clip2.mp4')).toBe(false);
    expect(routeLocalFileClick('/tmp/clip2.mp4')).toBe('video');
    expect(openedNative).toContain('/tmp/clip2.mp4');
  });

  it('QA #40739 P1.2 BF-711: ambiguous artifact lacking deviceId/sha256 routes via 5696 MediaPreviewTab on BOTH STANDALONE (0 nodes) and PRIMARY (<=1 node) across openFileSmart + triggerLibraryPreviewClick while preserving proven-local & no-ctx desktop open', () => {
    const openedNative: string[] = [];
    setHost({
      apiBaseUrl: 'http://127.0.0.1:41688',
      wsUrl: 'ws://127.0.0.1:41688/ws',
      authToken: 'tok',
      hostPlatform: 'desktop',
      windowChromeStyle: 'mac',
      isControlOnly: false,
      openPathSafe: async (p: string) => { openedNative.push(p); return { ok: true }; },
      openExternalPath: async (p: string) => { openedNative.push(p); return { ok: true }; },
    });

    const modes = [
      {
        label: 'STANDALONE (0 nodes)',
        role: 'STANDALONE' as const,
        nodes: [] as typeof clusterStore.nodes,
      },
      {
        label: 'PRIMARY (1 node)',
        role: 'PRIMARY' as const,
        nodes: [
          {
            deviceId: 'dev-local',
            name: 'LocalPrimary',
            platform: 'macos',
            role: 'PRIMARY',
            online: true,
            lastSeenMs: Date.now(),
          },
        ] as unknown as typeof clusterStore.nodes,
      },
    ];

    const missingMetaAttach = {
      id: 42,
      proj_id: 1,
      bot_id: 10,
      file_path: '/tmp/ambiguous-video.mp4',
      mime_type: 'video/mp4',
      size_bytes: 2048,
      created_ms: 500,
    };
    const [libArt] = buildLibraryArtifacts([missingMetaAttach]);

    for (const mode of modes) {
      clusterStore.status = {
        ...clusterStore.status,
        role: mode.role,
        primaryDeviceId: 'dev-local',
        localDeviceId: 'dev-local',
      };
      clusterStore.nodes = mode.nodes;

      // Missing deviceId with botId-only or full artifact ctx -> ambiguous (true)
      expect(isCrossDeviceOrAmbiguousOrigin('/tmp/ambiguous-video.mp4', { botId: 10 })).toBe(true);
      expect(isCrossDeviceOrAmbiguousOrigin('/tmp/ambiguous-video.mp4', { projId: 1, attachId: 42 })).toBe(true);

      // Producer 1: file-selection-model.openFileSmart -> 5696 MediaPreviewTab, 0 native calls
      mediaPreviewStore.clearWorkbenchFile();
      routerStore.openWorkbenchTab('library');
      openFileSmart(missingMetaAttach, '/tmp/p1');
      expect(mediaPreviewStore.workbenchFile?.path).toBe('/tmp/ambiguous-video.mp4');
      expect(mediaPreviewStore.workbenchFile?.url).toBe('');
      expect(mediaPreviewStore.workbenchFile?.attachId).toBe(42);
      expect(routerStore.workbenchTab).toBe('preview');

      // Producer 2: bot-library-model.triggerLibraryPreviewClick -> 5696 MediaPreviewTab, 0 native calls
      mediaPreviewStore.clearWorkbenchFile();
      routerStore.openWorkbenchTab('library');
      triggerLibraryPreviewClick({
        item: libArt!,
        activeItem: libArt!,
        activePreviewUrl: null,
        activeAbsPath: missingMetaAttach.file_path,
        workdir: '/tmp/p1',
        onRequestToken: () => {},
      });
      expect(mediaPreviewStore.workbenchFile?.path).toBe('/tmp/ambiguous-video.mp4');
      expect(mediaPreviewStore.workbenchFile?.url).toBe('');
      expect(mediaPreviewStore.workbenchFile?.attachId).toBe(42);
      expect(routerStore.workbenchTab).toBe('preview');

      // Proven local deviceId === localDeviceId (no sha256) stays local (false)
      expect(
        isCrossDeviceOrAmbiguousOrigin('/tmp/local-owned.mp4', {
          projId: 1,
          attachId: 43,
          deviceId: 'dev-local',
        }),
      ).toBe(false);
    }

    expect(openedNative).toHaveLength(0);

    // Pure no-context local desktop control still opens natively via openExternalPath
    clusterStore.status = {
      ...clusterStore.status,
      role: 'STANDALONE',
      primaryDeviceId: 'dev-local',
      localDeviceId: 'dev-local',
    };
    clusterStore.nodes = [];
    expect(isCrossDeviceOrAmbiguousOrigin('/tmp/clip2.mp4')).toBe(false);
    expect(routeLocalFileClick('/tmp/clip2.mp4')).toBe('video');
    expect(openedNative).toEqual(['/tmp/clip2.mp4']);
  });

  it('Real-Electron #40785: mounted BotLibraryTab routes ALL 3 video buttons via 5696 MediaPreviewTab (0 openExternalPath) for missing-deviceId MP4 on STANDALONE & PRIMARY(<=1) while proven-local opens natively', async () => {
    const openedNative: string[] = [];
    connStore.status = 'connected';
    setHost({
      apiBaseUrl: 'http://127.0.0.1:41688',
      wsUrl: 'ws://127.0.0.1:41688/ws',
      authToken: 'tok',
      hostPlatform: 'desktop',
      windowChromeStyle: 'mac',
      isControlOnly: false,
      openPathSafe: async (p: string) => { openedNative.push(p); return { ok: true }; },
      openExternalPath: async (p: string) => { openedNative.push(p); return { ok: true }; },
    });

    const modes = [
      { role: 'STANDALONE' as const, nodes: [] as typeof clusterStore.nodes },
      {
        role: 'PRIMARY' as const,
        nodes: [
          {
            deviceId: 'dev-local',
            name: 'LocalPrimary',
            platform: 'macos',
            role: 'PRIMARY',
            online: true,
            lastSeenMs: Date.now(),
          },
        ] as unknown as typeof clusterStore.nodes,
      },
    ];

    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.attach.list') {
        return okResp({
          items: [
            {
              id: 77,
              proj_id: 1,
              bot_id: 10,
              file_path: '/tmp/lib-ambiguous.mp4',
              mime_type: 'video/mp4',
              size_bytes: 4096,
              created_ms: Date.now(),
            },
          ],
        });
      }
      return okResp({});
    });

    for (const mode of modes) {
      clusterStore.status = {
        ...clusterStore.status,
        role: mode.role,
        primaryDeviceId: 'dev-local',
        localDeviceId: 'dev-local',
      };
      clusterStore.nodes = mode.nodes;

      const view = render(BotLibraryTab, { props: { projId: 1 } });
      expect(await screen.findByTestId('bot-library-video-card')).toBeTruthy();
      expect(view.container.querySelectorAll('video')).toHaveLength(0);
      expect(screen.getByTestId('bot-library-video-open-btn').textContent?.trim()).toBe('预览视频');

      for (const testId of [
        'bot-library-preview-btn',
        'bot-library-open-btn',
        'bot-library-video-open-btn',
      ]) {
        mediaPreviewStore.clearWorkbenchFile();
        routerStore.openWorkbenchTab('library');
        await fireEvent.click(screen.getByTestId(testId));
        expect(mediaPreviewStore.workbenchFile?.path).toBe('/tmp/lib-ambiguous.mp4');
        expect(mediaPreviewStore.workbenchFile?.url).toBe('');
        expect(mediaPreviewStore.workbenchFile?.attachId).toBe(77);
        expect(routerStore.workbenchTab).toBe('preview');
      }
      view.unmount();
    }
    expect(openedNative).toHaveLength(0);

    // Proven-local device_id === localDeviceId (no sha256) on STANDALONE still opens natively
    clusterStore.status = {
      ...clusterStore.status,
      role: 'STANDALONE',
      primaryDeviceId: 'dev-local',
      localDeviceId: 'dev-local',
    };
    clusterStore.nodes = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.attach.list') {
        return okResp({
          items: [
            {
              id: 78,
              proj_id: 1,
              device_id: 'dev-local',
              file_path: '/tmp/lib-local.mp4',
              mime_type: 'video/mp4',
              size_bytes: 4096,
              created_ms: Date.now(),
            },
          ],
        });
      }
      return okResp({});
    });
    mediaPreviewStore.clearWorkbenchFile();
    const localView = render(BotLibraryTab, { props: { projId: 1 } });
    expect(await screen.findByTestId('bot-library-video-card')).toBeTruthy();
    expect(screen.getByTestId('bot-library-video-open-btn').textContent?.trim()).toBe(
      '使用系统播放器打开',
    );
    await fireEvent.click(screen.getByTestId('bot-library-video-open-btn'));
    expect(openedNative).toEqual(['/tmp/lib-local.mp4']);
    expect(mediaPreviewStore.workbenchFile).toBeNull();
    localView.unmount();
  });

  it('P1.1 savePreviewFileToHost: Desktop Electron uses verified fetch->Blob-><a download> + 404 retry (0 false success) vs iPad downloadAndShareFile (0 <a download>)', async () => {
    // 1. Desktop Electron: 404 -> single reissue -> 200 -> Blob download
    let fetchCount = 0;
    globalThis.fetch = vi.fn(async (input: RequestInfo | URL) => {
      fetchCount += 1;
      const url = String(input);
      if (fetchCount === 1) return new Response('gone', { status: 404 });
      expect(url).toContain('download=1');
      expect(url).toContain('filename=report.pdf');
      return new Response(new Uint8Array([1, 2, 3]), { status: 200 });
    }) as typeof fetch;
    const origCreate = URL.createObjectURL;
    const origRevoke = URL.revokeObjectURL;
    URL.createObjectURL = vi.fn(() => 'blob:dl-1');
    URL.revokeObjectURL = vi.fn();
    const clickSpy = vi.spyOn(HTMLAnchorElement.prototype, 'click').mockImplementation(() => {});

    let reissued = 0;
    const okRes = await savePreviewFileToHost({
      tokenUrl: 'http://127.0.0.1:41688/file/expired_tok',
      fileName: 'report.pdf',
      mimeType: 'application/pdf',
      reissueToken: async () => {
        reissued += 1;
        return 'http://127.0.0.1:41688/file/fresh_tok';
      },
    });
    expect(okRes.ok).toBe(true);
    expect(reissued).toBe(1);
    expect(clickSpy).toHaveBeenCalledTimes(1);

    // 2. Desktop Electron HTTP 500 -> honest failure, 0 false success
    globalThis.fetch = vi.fn(async () => new Response('boom', { status: 500 })) as typeof fetch;
    const errRes = await savePreviewFileToHost({
      tokenUrl: 'http://127.0.0.1:41688/file/bad_tok',
      fileName: 'report.pdf',
    });
    expect(errRes.ok).toBe(false);
    expect(errRes.error).toContain('500');

    URL.createObjectURL = origCreate;
    URL.revokeObjectURL = origRevoke;

    // 3. iPad pure-control: calls hostBridge.downloadAndShareFile, NEVER creates <a download>
    const nativeDownloads: unknown[] = [];
    setHost({
      apiBaseUrl: 'http://192.168.1.2:41688',
      wsUrl: 'ws://192.168.1.2:41688/ws',
      authToken: 'tok',
      hostPlatform: 'ipad',
      isControlOnly: true,
      downloadAndShareFile: async (req: unknown) => {
        nativeDownloads.push(req);
        return { ok: true };
      },
    });
    const createElSpy = vi.spyOn(document, 'createElement');
    const ipadRes = await savePreviewFileToHost({
      tokenUrl: 'http://192.168.1.2:41688/file/ipad_tok',
      fileName: 'photo.png',
      mimeType: 'image/png',
    });
    expect(ipadRes.ok).toBe(true);
    expect(nativeDownloads).toHaveLength(1);
    expect(createElSpy.mock.calls.some(([tag]) => String(tag).toLowerCase() === 'a')).toBe(false);
  });

  it('P1.2: 5696 uses 25s timeout (> 20s BE cap), handles timeout UI, cancels mid-flight, and drains late replies', async () => {
    expect(DEFAULT_RPC_TIMEOUT_MS).toBe(10_000);
    expect(PREVIEW_TOKEN_RPC_TIMEOUT_MS).toBe(25_000);
    expect(resolveRpcTimeout('tool.file.preview_token')).toBe(25_000);
    expect(resolveRpcTimeout('chat.conv.list')).toBe(10_000);

    // Set Follower so MediaPreviewTab mints 5696 for video & text
    clusterStore.status = {
      ...clusterStore.status,
      role: 'FOLLOWER_SYNCED',
      primaryDeviceId: 'dev-primary',
      localDeviceId: 'dev-follower',
    };

    // Test 1: Timeout clears spinner & renders retryable error
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        expect(req.timeoutMs).toBe(25_000);
        return { ok: false, error: { code: -1001, name: 'RPC_TIMEOUT', message: 'timeout' } };
      }
      return okResp({});
    });
    const tab1 = render(MediaPreviewTab, {
      file: { path: '/tmp/slow.mp4', name: 'slow.mp4', kind: 'video', url: '', projId: 1 },
      projId: 1,
    });
    await waitFor(() => expect(screen.getByTestId('media-preview-error').textContent).toContain('预览准备超时'));
    tab1.unmount();

    // Test 2: Mid-flight switch cancels first request & drains late reply (0 stale overwrite)
    let resolveFirst!: (v: { ok: true; result: { token: string; url: string } }) => void;
    let firstAborted = false;
    let callIdx = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        callIdx += 1;
        if (callIdx === 1) {
          req.signal?.addEventListener('abort', () => { firstAborted = true; });
          return new Promise((resolve) => {
            resolveFirst = resolve as typeof resolveFirst;
          });
        }
        return okResp({ token: 'tok_second', url: '/file/tok_second' });
      }
      return okResp({});
    });

    const tab2 = render(MediaPreviewTab, {
      file: { path: '/tmp/first.mp4', name: 'first.mp4', kind: 'video', url: '', projId: 1 },
      projId: 1,
    });
    await waitFor(() => expect(callIdx).toBe(1));
    await tab2.rerender({
      file: { path: '/tmp/second.mp4', name: 'second.mp4', kind: 'video', url: '', projId: 1 },
      projId: 1,
    });
    expect(firstAborted).toBe(true);
    await waitFor(() =>
      expect((screen.getByTestId('media-preview-video') as HTMLVideoElement).getAttribute('src')).toBe(
        'http://127.0.0.1:41688/file/tok_second',
      ),
    );
    // Late first reply arrives AFTER switch -> drained with 0 overwrite!
    resolveFirst(okResp({ token: 'tok_first_stale', url: '/file/tok_first_stale' }));
    await Promise.resolve();
    expect((screen.getByTestId('media-preview-video') as HTMLVideoElement).getAttribute('src')).toBe(
      'http://127.0.0.1:41688/file/tok_second',
    );
    tab2.unmount();

    // Test 3: LocalMediaGallery mints 5696 on iPad/Follower with 0 file:/// and renders download button
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        return okResp({ token: 'tok_gal', url: '/file/tok_gal' });
      }
      return okResp({});
    });
    const gal = render(LocalMediaGallery, {
      image: { path: '/tmp/remote.png', name: 'remote.png', kind: 'image', url: '', projId: 1, sha256: 'deadbeef' },
    });
    await waitFor(() => {
      const img = screen.getByTestId('lightbox-preview-img') as HTMLImageElement;
      // BF-848: opens full-res original immediately (no ?thumb=1&max=640) with 0 file:///
      expect(img.src).toContain('/file/tok_gal');
      expect(img.src).not.toContain('thumb=1');
      expect(img.src).not.toContain('file://');
    });
    expect(screen.getByTestId('lightbox-download-btn')).toBeTruthy();
    gal.unmount();
  });

  it('BF-714: normalizes assistant attachments_json (including captionless bot bubbles), renders ?thumb=1 & attachment-download-btn', async () => {
    const msg = normalizeChatMessage({
      msg_id: 7001,
      conv_id: 99,
      conv_seq: 12,
      sender_type: 'bot',
      sender_bot_id: 10,
      sender_name: 'DesignBot',
      body_text: '',
      attachments: [],
      attachments_json: JSON.stringify([
        {
          attachment_id: 'att_img_1',
          name: 'render.png',
          path: '/Volumes/Example/out/render.png',
          sha256: 'sha256_img_1',
          mime_type: 'image/png',
          size_bytes: 20480,
          kind: 'image',
        },
        {
          attachment_id: 'att_pdf_1',
          name: 'report.pdf',
          path: '/Volumes/Example/out/report.pdf',
          sha256: 'sha256_pdf_1',
          mime_type: 'application/pdf',
          size_bytes: 40960,
          kind: 'file',
        },
      ]),
      created_ms: Date.now(),
    });
    expect(msg.senderRole).toBe('assistant');
    expect(msg.content).toBe('');
    expect(msg.attachments).toHaveLength(2);
    expect(msg.attachments?.[0]?.sha256).toBe('sha256_img_1');

    const tokenCalls: Record<string, unknown>[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        const p = decodeParams(req);
        tokenCalls.push(p);
        return okResp({ token: `tok_${String(p.sha256 ?? 'x')}`, url: `/file/tok_${String(p.sha256 ?? 'x')}` });
      }
      return okResp({});
    });

    const bubble = render(MessageBubble, {
      msg: { ...msg, key: 'm-7001', streaming: false },
      fallbackBotId: 10,
    });
    await waitFor(() => {
      const thumbImg = bubble.container.querySelector('img.bf-msg-att-thumb') as HTMLImageElement | null;
      expect(thumbImg?.getAttribute('src')).toContain('/file/tok_sha256_img_1?thumb=1&max=640');
    });
    expect(tokenCalls.some((p) => p.max_uses === 6 && p.work_dir === undefined)).toBe(true);
    const dlBtns = screen.getAllByTestId('attachment-download-btn');
    // Compatible pre-merge (2) and post-848-A (1 for PDF, 0 for pure image tile)
    expect(dlBtns.length).toBeGreaterThanOrEqual(1);
    expect(dlBtns.length).toBeLessThanOrEqual(2);
    bubble.unmount();

    // Direct ComposerAttachmentsBar click on sha256 PDF opens MediaPreviewTab (0 native openExternalPath)
    const bar = render(ComposerAttachmentsBar, {
      variant: 'bubble',
      projId: 1,
      items: msg.attachments!,
    });
    await fireEvent.click(screen.getByTestId('msg-att-preview-att_pdf_1'));
    expect(mediaPreviewStore.workbenchFile?.sha256).toBe('sha256_pdf_1');
    expect(routerStore.workbenchTab).toBe('preview');
    bar.unmount();
  });

  it('BF-848 Slice 848-B: LocalMediaGallery auto-mints full-res, supports gallery Prev/Next + Arrow keys + bf:phone-back, M4 413/50MiB/503 inline recovery, 0-blur CSS & borderless user image bubbles', async () => {
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as { readFileSync: (p: string, enc: 'utf-8') => string };
    const css = fsMod.readFileSync('src/components/common/local_media_gallery.css', 'utf-8');
    expect(css).not.toContain('backdrop-filter: blur(');
    expect(css).toContain('backdrop-filter: none;');
    expect(css).toContain('-webkit-backdrop-filter: none;');

    // 1. Auto-mint full-res when only 480px data: thumbUrl + sha256 exists; progressive fallback on original onerror
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        const p = decodeParams(req);
        return okResp({ token: `full_${String(p.sha256 ?? 'x')}`, url: `/file/full_${String(p.sha256 ?? 'x')}` });
      }
      return okResp({});
    });
    const thumbGal = render(LocalMediaGallery, {
      image: {
        path: '/A/shot.jpg', name: 'shot.jpg', kind: 'image',
        url: 'data:image/jpeg;base64,THUMB480', sha256: 'abc99', projId: 1,
      },
    });
    await waitFor(() => {
      const img = screen.getByTestId('lightbox-preview-img') as HTMLImageElement;
      expect(img.src).toContain('/file/full_abc99');
      expect(img.src).not.toContain('thumb=1');
    });
    // Progressive fallback back to thumbUrl if full-res img errors
    await fireEvent.error(screen.getByTestId('lightbox-preview-img'));
    expect((screen.getByTestId('lightbox-preview-img') as HTMLImageElement).src).toBe('data:image/jpeg;base64,THUMB480');
    thumbGal.unmount();

    // 2. Multi-image gallery Prev/Next + ArrowRight/ArrowLeft + bf:phone-back capture dismiss
    const closedSpy = vi.fn();
    const multiSlides = [
      { path: '/A/1.png', name: '1.png', kind: 'image' as const, url: 'http://127.0.0.1:41688/file/t1', originalUrl: 'http://127.0.0.1:41688/file/t1' },
      { path: '/A/2.png', name: '2.png', kind: 'image' as const, url: 'http://127.0.0.1:41688/file/t2', originalUrl: 'http://127.0.0.1:41688/file/t2' },
    ];
    const multiGal = render(LocalMediaGallery, {
      image: { ...multiSlides[0]!, gallery: multiSlides, galleryIndex: 0 },
      onClose: closedSpy,
    });
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('1 / 2');
    expect((screen.getByTestId('lightbox-preview-img') as HTMLImageElement).src).toBe('http://127.0.0.1:41688/file/t1');
    await fireEvent.keyDown(window, { key: 'ArrowRight' });
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('2 / 2');
    expect((screen.getByTestId('lightbox-preview-img') as HTMLImageElement).src).toBe('http://127.0.0.1:41688/file/t2');
    await fireEvent.click(screen.getByTestId('lightbox-prev-btn'));
    expect(screen.getByTestId('lightbox-gallery-counter').textContent).toBe('1 / 2');

    const backDetail = { source: 'android', handled: false, layer: '' };
    window.dispatchEvent(new CustomEvent('bf:phone-back', { detail: backDetail, cancelable: true }));
    expect(backDetail.handled).toBe(true);
    expect(backDetail.layer).toBe('image_lightbox');
    expect(closedSpy).toHaveBeenCalledTimes(1);
    multiGal.unmount();

    // 3. M4 >50MiB / 413 / 503 non-silent inline error banner + Desktop local openExternalPath recovery (0 false saved, 0 raw codes)
    const openedPaths: string[] = [];
    const hugePath = localTmp('huge.png');
    mockHostBridge({ openPathSafe: async (p: string) => { openedPaths.push(p); return { ok: true }; } });
    const hugeGal = render(LocalMediaGallery, {
      image: {
        path: hugePath, name: 'huge.png', kind: 'image',
        url: 'http://127.0.0.1:41688/file/huge_tok', originalUrl: 'http://127.0.0.1:41688/file/huge_tok',
        sizeBytes: 50 * 1024 * 1024 + 1,
      },
    });
    await fireEvent.click(screen.getByTestId('lightbox-download-btn'));
    await waitFor(() => {
      const errBanner = screen.getByTestId('lightbox-download-error');
      expect(errBanner.textContent).toContain('50 MiB');
      expect(errBanner.textContent).not.toMatch(/DM_|BF_/);
    });
    expect(screen.getByTestId('lightbox-download-btn').textContent).not.toContain('已保存');
    await fireEvent.click(screen.getByTestId('lightbox-download-open-local-btn'));
    expect(openedPaths).toContain(hugePath);
    hugeGal.unmount();

    const origFetch = globalThis.fetch;
    globalThis.fetch = vi.fn(async () => new Response('busy', { status: 503 })) as unknown as typeof fetch;
    try {
      const busyGal = render(LocalMediaGallery, {
        image: {
          path: localTmp('busy.png'), name: 'busy.png', kind: 'image',
          url: 'http://127.0.0.1:41688/file/busy_tok', originalUrl: 'http://127.0.0.1:41688/file/busy_tok',
        },
      });
      await fireEvent.click(screen.getByTestId('lightbox-download-btn'));
      await waitFor(() => {
        const errBanner = screen.getByTestId('lightbox-download-error');
        expect(errBanner.textContent).toContain('服务繁忙');
        expect(errBanner.textContent).not.toMatch(/DM_|BF_/);
      });
      expect(screen.getByTestId('lightbox-download-btn').textContent).not.toContain('已保存');
      busyGal.unmount();
    } finally {
      globalThis.fetch = origFetch;
    }

    // 4. Borderless pure-image user bubble (omits .bf-user-pill) vs text+image user bubble (keeps .bf-user-pill outside attachments)
    const pureImgUser = render(MessageBubble, {
      msg: {
        id: 84801, key: 'u-84801', convId: 99, convSeq: 1, senderRole: 'user', senderName: '我',
        content: '', status: 'SENT', queueState: 'SENT', msgStatus: 'done', createdAtMs: Date.now(),
        attachments: [{ id: 'uimg1', name: 'pic.png', path: '/A/pic.png', mime: 'image/png', size: 1200, kind: 'image', previewUrl: 'data:image/png;base64,AA==' }],
      },
    });
    expect(pureImgUser.container.querySelector('.bf-user-pill')).toBeNull();
    expect(pureImgUser.container.querySelector('[data-testid="msg-user-attachments-84801"]')).toBeTruthy();
    pureImgUser.unmount();

    const textAndImgUser = render(MessageBubble, {
      msg: {
        id: 84802, key: 'u-84802', convId: 99, convSeq: 2, senderRole: 'user', senderName: '我',
        content: '看看这张图', status: 'SENT', queueState: 'SENT', msgStatus: 'done', createdAtMs: Date.now(),
        attachments: [{ id: 'uimg2', name: 'pic2.png', path: '/A/pic2.png', mime: 'image/png', size: 1200, kind: 'image', previewUrl: 'data:image/png;base64,AA==' }],
      },
    });
    const pill = textAndImgUser.container.querySelector('.bf-user-pill');
    expect(pill).toBeTruthy();
    expect(pill?.textContent).toContain('看看这张图');
    expect(pill?.querySelector('[data-testid="msg-attachments-84802"]')).toBeNull();
    expect(textAndImgUser.container.querySelector('[data-testid="msg-user-attachments-84802"]')).toBeTruthy();
    textAndImgUser.unmount();
  });
});

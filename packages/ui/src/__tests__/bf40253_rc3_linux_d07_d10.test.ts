import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { createAppCoreCoordinator, syncProjectConversations } from '../app/app_lifecycle';
import { rpcClient } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore, type TaskItem } from '../bindings/tasks.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import ComposerAttachmentsBar from '../components/chat/ComposerAttachmentsBar.svelte';
import { draftAttachmentFromComposerItem } from '../components/chat/attachment_uploader';
import { buildDraftAttachmentViews } from '../components/chat/chat_actions';
import {
  buildComposerAttachments,
  getAttachmentPreviewUrl,
  revokeAttachmentPreviewUrl,
} from '../components/chat/composer_attachments';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import {
  PLUSH_RIG_CACHE_LIMIT,
  bakePlushStaticDataUrl,
  getCachedPlushLayers,
} from '../components/common/plush_compositor';
import {
  STATIC_SPRITE_CACHE_LIMIT,
  clearPlushStaticSpriteCache,
  getCachedPlushStaticDataUrl,
} from '../components/common/plush_motion';
import { CANONICAL_DEFAULT_PLUSH_LOOK, plushLookKey } from '../components/common/plush_presets';
import FilesExplorerView from '../components/workbench/files/FilesExplorerView.svelte';
import HomeBotStrip from '../shells/wide/home/HomeBotStrip.svelte';
import HomeTaskBoard from '../shells/wide/home/HomeTaskBoard.svelte';
import {
  STRIP_MD_CACHE_LIMIT,
  clearStripMarkdownCache,
  stripMarkdownToPlainText,
} from '../shells/wide/home/home_task_board_helpers';
import { readXtermTheme } from '../components/workbench/workbench/term_xterm';
import { mockHostBridge } from './test_harness';

async function readSrc(relPath: string): Promise<string> {
  const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
    readFileSync: (p: string, enc: 'utf8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf8');
}

function makeBot(id: number, projId: number, name: string): BotItem {
  return {
    id,
    projId,
    groupId: null,
    name,
    role: 'dev',
    vendor: 'codex',
    model: 'gpt-5',
    reasoningTier: 'high',
    permMode: 'default',
    isManager: false,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'dev_mac',
    bindEpoch: 0,
    extraDirs: [],
  };
}

function makeTask(id: number, projId: number, title: string, status: TaskItem['status'], assigneeBotId: number): TaskItem {
  return {
    id,
    projId,
    title,
    description: '',
    status,
    assigneeBotId,
    batchId: null,
    updatedAtMs: 1,
  };
}

function hexLuminance(hex: string): number {
  const clean = hex.replace('#', '');
  const rgb = [0, 2, 4].map((i) => {
    const c = Number.parseInt(clean.slice(i, i + 2), 16) / 255;
    return c <= 0.03928 ? c / 12.92 : Math.pow((c + 0.055) / 1.055, 2.4);
  });
  return 0.2126 * rgb[0]! + 0.7152 * rgb[1]! + 0.0722 * rgb[2]!;
}

function contrastRatio(a: string, b: string): number {
  const l1 = hexLuminance(a);
  const l2 = hexLuminance(b);
  return (Math.max(l1, l2) + 0.05) / (Math.min(l1, l2) + 0.05);
}

afterEach(() => {
  clearPlushStaticSpriteCache();
  clearStripMarkdownCache();
  mediaPreviewStore.closeLightbox();
  tasksStore.tasks = [];
  tasksStore.decisions = [];
  workspaceStore.bots = [];
  workspaceStore.projects = [];
  vi.restoreAllMocks();
});

describe('RC3 #40253: Plush CPU-only static bake, FilesExplorerView bounded thumbs, Home hover lock, D07 full-res preview & D10 contrast', () => {
  it('Part 1.2: bakePlushStaticDataUrl uses CPU-only willReadFrequently canvases, releases temp canvases, caches PNG URL, and leaves rigCache untouched', async () => {
    expect(PLUSH_RIG_CACHE_LIMIT).toBe(4);
    expect(STATIC_SPRITE_CACHE_LIMIT).toBe(256);

    const createdCanvases: HTMLCanvasElement[] = [];
    const ctxOpts: Array<Record<string, unknown> | undefined> = [];
    const origCreate = document.createElement.bind(document);
    const origImage = globalThis.Image;
    const origImageData = globalThis.ImageData;

    class MockImage {
      src = '';
      async decode(): Promise<void> {
        return undefined;
      }
    }
    class MockImageData {
      data: Uint8ClampedArray;
      width: number;
      height: number;
      constructor(data: Uint8ClampedArray, w: number, h: number) {
        this.data = data;
        this.width = w;
        this.height = h;
      }
    }
    vi.stubGlobal('Image', MockImage);
    vi.stubGlobal('ImageData', MockImageData);
    vi.spyOn(document, 'createElement').mockImplementation(((tag: string) => {
      const el = origCreate(tag);
      if (tag === 'canvas') {
        const c = el as HTMLCanvasElement;
        createdCanvases.push(c);
        c.getContext = ((_type: string, opts?: Record<string, unknown>) => {
          ctxOpts.push(opts);
          return {
            imageSmoothingEnabled: true,
            imageSmoothingQuality: 'high',
            drawImage: () => undefined,
            getImageData: (_x: number, _y: number, w: number, h: number) => ({
              data: new Uint8ClampedArray(Math.max(1, w * h * 4)),
            }),
            putImageData: () => undefined,
            save: () => undefined,
            restore: () => undefined,
            beginPath: () => undefined,
            ellipse: () => undefined,
            arc: () => undefined,
            fill: () => undefined,
            stroke: () => undefined,
            fillStyle: '',
            strokeStyle: '',
            lineCap: 'round',
            lineWidth: 1,
          };
        }) as unknown as typeof c.getContext;
        c.toDataURL = () => `data:image/png;base64,STATIC_${c.width}x${c.height}`;
      }
      return el;
    }) as typeof document.createElement);

    try {
      const look = { ...CANONICAL_DEFAULT_PLUSH_LOOK, color: '#4E8EF7' };
      const url = await bakePlushStaticDataUrl(look, 28);
      expect(url).toMatch(/^data:image\/png;base64,STATIC_/);
      expect(getCachedPlushStaticDataUrl(plushLookKey(look), 28)).toBe(url);
      expect(getCachedPlushLayers(look)).toBeNull();
      expect(ctxOpts.length).toBeGreaterThan(0);
      expect(ctxOpts.some((opt) => opt?.willReadFrequently === true)).toBe(true);
      for (const c of createdCanvases) {
        expect(c.width).toBe(0);
        expect(c.height).toBe(0);
      }
    } finally {
      vi.stubGlobal('Image', origImage);
      vi.stubGlobal('ImageData', origImageData);
    }
  });

  it('Part 1.3: FilesExplorerView caps eager thumbnail fetches at 48, revokes evicted blob URLs on LRU overflow, and marks thumbnails lazy+async', async () => {
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41689' });
    let tokenIssues = 0;
    let blobSeq = 0;
    const revoked: string[] = [];
    const origCreate = URL.createObjectURL;
    const origRevoke = URL.revokeObjectURL;
    URL.createObjectURL = vi.fn(() => `blob:rc3-thumb-${++blobSeq}`);
    URL.revokeObjectURL = vi.fn((u: string) => {
      revoked.push(u);
    });
    const fetchedThumbUrls: string[] = [];
    vi.stubGlobal(
      'fetch',
      vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
        const url = typeof input === 'string' ? input : input.toString();
        if (url.includes('/file/')) {
          fetchedThumbUrls.push(url);
          return {
            ok: true,
            status: 200,
            blob: async () => new Blob(['img'], { type: 'image/png' }),
          } as unknown as Response;
        }
        const rawBody = typeof init?.body === 'string' ? init.body : '{}';
        const parsed = JSON.parse(rawBody) as { method?: string };
        if (parsed.method === 'tool.file.preview_token') {
          tokenIssues += 1;
          return {
            ok: true,
            status: 200,
            json: async () => ({
              ok: true,
              result: { token: `tk_${tokenIssues}`, url: `/file/tk_${tokenIssues}`, max_uses: 3 },
            }),
          } as unknown as Response;
        }
        return { ok: true, status: 200, json: async () => ({ ok: true, result: {} }) } as unknown as Response;
      }),
    );

    const makeItems = (start: number, count: number) =>
      Array.from({ length: count }, (_, idx) => ({
        id: start + idx,
        proj_id: 1,
        file_path: `/repo/img_${start + idx}.png`,
        mime_type: 'image/png',
        size_bytes: 1024,
        created_ms: 1000 + idx,
      }));

    try {
      const view = render(FilesExplorerView, {
        projId: 1,
        items: makeItems(1, 60),
        folders: [],
        showFolders: false,
        viewMode: 'lg-icons',
        sortKey: 'date',
        sortDir: 'desc',
        selectedIds: new Set<number>(),
        workdir: '/repo',
        loading: false,
        onOpenFolder: () => undefined,
        onSelectFile: () => undefined,
        onOpenFile: () => undefined,
        onPreviewToken: () => undefined,
        onHeaderSort: () => undefined,
      });

      await waitFor(() => {
        expect(tokenIssues).toBe(48);
      });
      await new Promise((r) => setTimeout(r, 30));
      expect(tokenIssues).toBe(48);
      expect(fetchedThumbUrls.every((u) => u.includes('thumb=1&w=320'))).toBe(true);
      const img1 = screen.getByTestId('file-item-1').querySelector('img') as HTMLImageElement | null;
      expect(img1).toBeTruthy();
      expect(img1?.getAttribute('loading')).toBe('lazy');
      expect(img1?.getAttribute('decoding')).toBe('async');

      await view.rerender({
        projId: 1,
        items: makeItems(100, 5),
        folders: [],
        showFolders: false,
        viewMode: 'lg-icons',
        sortKey: 'date',
        sortDir: 'desc',
        selectedIds: new Set<number>(),
        workdir: '/repo',
        loading: false,
        onOpenFolder: () => undefined,
        onSelectFile: () => undefined,
        onOpenFile: () => undefined,
        onPreviewToken: () => undefined,
        onHeaderSort: () => undefined,
      });

      await waitFor(() => {
        expect(revoked.length).toBeGreaterThanOrEqual(5);
      });
      expect(revoked).toContain('blob:rc3-thumb-1');
      view.unmount();
    } finally {
      URL.createObjectURL = origCreate;
      URL.revokeObjectURL = origRevoke;
      vi.unstubAllGlobals();
    }
  });

  it('Part 1.4: HomeBotStrip & HomeTaskBoard reflect live status immediately without hover lock (BF-723); stripMarkdown LRU caps at 256; syncProjectConversations skips loadHistory off chat pane', async () => {
    const bots = [makeBot(101, 10, 'Bot-A'), makeBot(102, 10, 'Bot-B')];
    workspaceStore.bots = bots;
    const opened: number[] = [];
    const strip = render(HomeBotStrip, {
      projId: 10,
      projName: 'P10',
      bots,
      onOpenBotConv: (_pid: number, b: BotItem) => opened.push(b.id),
    });

    const idleGrid = screen.getByTestId('home-bot-grid-10');
    const stripRoot = idleGrid.parentElement!;
    expect(screen.queryByTestId('home-working-bots-10')).toBeNull();
    await fireEvent.pointerEnter(stripRoot);
    presenceStore.ingestTopicBot({ bot_id: 101, presence_seq: 1, state: 'STREAMING' });
    await waitFor(() => {
      expect(screen.getByTestId('home-working-bots-10')).toBeTruthy();
      expect(screen.getByTestId('home-bot-work-101')).toBeTruthy();
    });
    expect(screen.queryByTestId('home-bot-pill-101')).toBeNull();
    expect(screen.getByTestId('home-bot-pill-102')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('home-bot-pill-102'));
    expect(opened).toEqual([102]);
    await fireEvent.pointerLeave(stripRoot);
    expect(screen.getByTestId('home-bot-work-101')).toBeTruthy();
    strip.unmount();

    tasksStore.tasks = [
      makeTask(501, 10, 'Task One', 'OPEN', 101),
      makeTask(502, 10, 'Task Two', 'OPEN', 102),
    ];
    const boardView = render(HomeTaskBoard, { projId: 10, onOpenBotConv: () => undefined });
    const lanes = screen.getByTestId('htb-lanes-10');
    await fireEvent.pointerEnter(lanes);
    tasksStore.tasks = [
      makeTask(501, 10, 'Task One', 'IN_PROGRESS', 101),
      makeTask(502, 10, 'Task Two', 'OPEN', 102),
    ];
    await waitFor(() => {
      expect(screen.getByTestId('htb-run-task:501')).toBeTruthy();
    });
    expect(screen.queryByTestId('htb-pending-501')).toBeNull();
    expect(screen.getByTestId('htb-pending-502')).toBeTruthy();
    await fireEvent.pointerLeave(lanes);
    expect(screen.getByTestId('htb-run-task:501')).toBeTruthy();
    boardView.unmount();

    expect(STRIP_MD_CACHE_LIMIT).toBe(256);
    for (let i = 0; i < 270; i += 1) {
      expect(stripMarkdownToPlainText(`## **Item ${i}**`)).toBe(`Item ${i}`);
    }

    const loadConvSpy = vi.spyOn(chatStore, 'loadConversations').mockResolvedValue([
      { id: 77, projId: 10, title: 'Main', kind: 'dm', memberBotIds: [101], dissolved: false } as never,
    ]);
    const loadHistSpy = vi.spyOn(chatStore, 'loadHistory').mockResolvedValue([]);
    vi.spyOn(tasksStore, 'refresh').mockResolvedValue(undefined);
    routerStore.activePane = 'home';
    routerStore.convId = 0;
    await syncProjectConversations(10);
    expect(loadConvSpy).toHaveBeenCalledWith(10);
    expect(routerStore.convId).toBe(77);
    expect(loadHistSpy).not.toHaveBeenCalled();

    routerStore.activePane = 'chat';
    await syncProjectConversations(10);
    expect(loadHistSpy).toHaveBeenCalledWith(77);
  });

  it('Part 2 (D07): unsent Composer image keeps full-res original URL distinct from 480px thumbUrl and toggles cleanly in LocalMediaGallery', async () => {
    const origCreate = URL.createObjectURL;
    const origRevoke = URL.revokeObjectURL;
    const origImage = globalThis.Image;
    const origCreateEl = document.createElement.bind(document);
    let urlSeq = 0;
    const revokedUrls: string[] = [];
    URL.createObjectURL = vi.fn(() => `blob:fullres-${++urlSeq}`);
    URL.revokeObjectURL = vi.fn((u: string) => {
      revokedUrls.push(u);
    });
    class MockImg {
      naturalWidth = 1920;
      naturalHeight = 1080;
      onload: (() => void) | null = null;
      onerror: (() => void) | null = null;
      set src(_v: string) {
        queueMicrotask(() => this.onload?.());
      }
    }
    vi.stubGlobal('Image', MockImg);
    vi.spyOn(document, 'createElement').mockImplementation(((tag: string) => {
      const el = origCreateEl(tag);
      if (tag === 'canvas') {
        const c = el as HTMLCanvasElement;
        c.getContext = (() => ({ drawImage: () => undefined })) as unknown as typeof c.getContext;
        c.toDataURL = () => 'data:image/jpeg;base64,THUMB_480';
      }
      return el;
    }) as typeof document.createElement);

    try {
      const file = new File([new Uint8Array([137, 80, 78, 71])], 'capture.png', { type: 'image/png' });
      const items = buildComposerAttachments([file]);
      const built = items[0]!;
      const originalBlobUrl = built.previewUrl!;
      expect(originalBlobUrl).toBe('blob:fullres-1');
      expect(getAttachmentPreviewUrl(built.id)).toBe(originalBlobUrl);

      const draftAtt = await draftAttachmentFromComposerItem(built);
      expect(draftAtt.thumbUrl).toBe('data:image/jpeg;base64,THUMB_480');
      expect(getAttachmentPreviewUrl(built.id)).toBe(originalBlobUrl);
      expect(revokedUrls).not.toContain(originalBlobUrl);

      draftsStore.addAttachment(9001, draftAtt);
      const views = buildDraftAttachmentViews(draftsStore.get(9001).attachments);
      expect(views[0]!.thumbUrl).toBe('data:image/jpeg;base64,THUMB_480');
      expect(views[0]!.previewUrl).toBe(originalBlobUrl);

      const bar = render(ComposerAttachmentsBar, { items: views, variant: 'composer' });
      await fireEvent.click(screen.getByTestId(`composer-att-preview-${built.id}`));
      bar.unmount();

      const gal = render(LocalMediaGallery);
      const img = screen.getByTestId('lightbox-preview-img') as HTMLImageElement;
      // BF-848 + T4-ISS-04: LocalMediaGallery opens full-res original immediately, NEVER renders '查看压缩图',
      // and auto-unmounts subtle '查看原图' pill as soon as full original fires onload.
      expect(img.src).toBe(originalBlobUrl);
      expect(gal.container.textContent).not.toContain('查看压缩图');
      expect(screen.getByTestId('lightbox-original-btn').textContent).toContain('查看原图');
      await fireEvent.load(img);
      expect(screen.queryByTestId('lightbox-original-btn')).toBeNull();
      // On original load error, gracefully falls back to 480px thumb & re-exposes '查看原图' retry pill
      await fireEvent.error(img);
      expect((screen.getByTestId('lightbox-preview-img') as HTMLImageElement).src).toBe('data:image/jpeg;base64,THUMB_480');
      const retryOrigBtn = screen.getByTestId('lightbox-original-btn');
      expect(retryOrigBtn.textContent).toContain('查看原图');
      await fireEvent.click(retryOrigBtn);
      expect((screen.getByTestId('lightbox-preview-img') as HTMLImageElement).src).toBe(originalBlobUrl);
      gal.unmount();

      mediaPreviewStore.closeLightbox();
      const sameGal = render(LocalMediaGallery, {
        image: {
          path: '/same.png',
          name: 'same.png',
          kind: 'image',
          url: 'data:image/jpeg;base64,THUMB_480',
          originalUrl: 'data:image/jpeg;base64,THUMB_480',
        },
      });
      expect(screen.queryByTestId('lightbox-original-btn')).toBeNull();
      sameGal.unmount();

      revokeAttachmentPreviewUrl(built.id);
    } finally {
      URL.createObjectURL = origCreate;
      URL.revokeObjectURL = origRevoke;
      vi.stubGlobal('Image', origImage);
    }
  });

  it('Part 3 (D10): dark --color-text-muted is #949494 (>= 4.8:1 WCAG AA on #242424) and term-xterm dark fallback matches', async () => {
    const tokensCss = await readSrc('src/styles/tokens.css');
    const darkBlock = tokensCss.split("[data-theme='light']")[0]!;
    const match = darkBlock.match(/--color-text-muted:\s*(#[0-9a-fA-F]{6})\s*;/);
    expect(match?.[1]?.toLowerCase()).toBe('#949494');
    expect(contrastRatio('#949494', '#242424')).toBeGreaterThanOrEqual(4.8);
    expect(contrastRatio('#949494', '#2c2c2c')).toBeGreaterThanOrEqual(4.5);

    document.documentElement.setAttribute('data-theme', 'dark');
    const host = document.createElement('div');
    document.body.appendChild(host);
    const theme = readXtermTheme(host);
    expect(theme.brightBlack).toBe('#949494');
    host.remove();
  });

  it('Urgent Addendum P0 RPC Storm: 20 rapid sync_applied pushes across 8 projects over 15s emit <=8 task.decision.list (0 repeats in 15s) and cut total POSTs >70%', async () => {
    vi.useFakeTimers();
    try {
      const rpcCounts = new Map<string, number>();
      let totalRpcs = 0;
      const eightProjects = Array.from({ length: 8 }, (_, idx) => ({
        id: idx + 1,
        projUid: `p_${idx + 1}`,
        name: `Proj ${idx + 1}`,
        description: '',
        workspacePath: `/repo/${idx + 1}`,
        archived: false,
        managerBotId: null,
        stages: [],
        homeModulesOrder: [],
      }));
      vi.spyOn(workspaceStore, 'loadSnapshot').mockImplementation(async () => {
        totalRpcs += 1;
        rpcCounts.set('workspace.snapshot', (rpcCounts.get('workspace.snapshot') ?? 0) + 1);
        workspaceStore.projects = eightProjects;
      });
      vi.spyOn(rpcClient, 'call').mockImplementation((async (method: string) => {
        totalRpcs += 1;
        rpcCounts.set(method, (rpcCounts.get(method) ?? 0) + 1);
        if (method === 'chat.conv.list') {
          return { convs: [{ id: 501, proj_id: 1, title: 'Main', kind: 'dm', member_bot_ids: [101], dissolved: false }] };
        }
        return { items: [], tasks: [], decisions: [], schedules: [], paused_scopes: [] };
      }) as typeof rpcClient.call);

      routerStore.activePane = 'home';
      routerStore.projId = 1;
      routerStore.convId = 501;
      workspaceStore.projects = eightProjects;

      const coord = createAppCoreCoordinator({ onSyncedProject: () => undefined });
      // 20 rapid sync_applied pushes spread across 15s (every 750ms)
      for (let i = 0; i < 20; i += 1) {
        coord.scheduleSyncAppliedRefresh();
        await vi.advanceTimersByTimeAsync(750);
      }

      const decisionCalls = rpcCounts.get('task.decision.list') ?? 0;
      const historyCalls = rpcCounts.get('chat.msg.history') ?? 0;
      // RC4 §3.4: Only active proj 1 fetches decisions on sync_applied (0 background-project fan-out!)
      expect(decisionCalls).toBe(1);
      // Off-chat pane skips chat.msg.history completely
      expect(historyCalls).toBe(0);
      // Compared to desktop-win-01 baseline (55-61 POSTs / 15.3s), total POSTs are cut >80% (<= 11)
      expect(totalRpcs).toBeLessThanOrEqual(11);
      coord.dispose();
    } finally {
      vi.useRealTimers();
    }
  });
});

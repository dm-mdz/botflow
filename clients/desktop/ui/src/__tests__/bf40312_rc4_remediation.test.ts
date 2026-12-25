import { render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import App from '../App.svelte';
import { createAppCoreCoordinator, mountAppLifecycle } from '../app-lifecycle';
import { rpcClient } from '../rpc/client';
import { TOPICS, pushRouter } from '../rpc/push_router';
import { chatStore } from '../stores/chat.svelte';
import { routerStore } from '../stores/router.svelte';
import { streamStore } from '../stores/stream.svelte';
import { tasksStore } from '../stores/tasks.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import ComposerAttachmentsBar from '../view/chat/ComposerAttachmentsBar.svelte';
import {
  isLocalPathCompatibleWithCurrentHost,
  resolveToolImageTarget,
} from '../view/chat/tool-media-path';
import {
  normalizeDisplayMediaUrl,
  toSafeLocalMediaPreviewUrl,
} from '../view/common/local-media';
import FilesExplorerView from '../view/files/FilesExplorerView.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

async function readSrc(relPathFromTestFile: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: URL, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(new URL(relPathFromTestFile, import.meta.url), 'utf-8');
}

describe('RC4 #40312 FE/Shell surgical remediation (§1–§3.5)', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    document.documentElement.classList.remove('bf-doc-hidden', 'bf-window-hidden');
    delete (window as { bfHost?: Record<string, unknown> }).bfHost;
  });

  it('§1 Keep-alive panes & non-inherited CSS: keeps Files/Tasks/Tools/Usage mounted across tab switches with zero universal .bf-pane-hidden * rule and bounded router history', async () => {
    mockRpcTransport(async () => ({
      ok: true,
      result: { items: [], projects: [], bots: [], convs: [], tasks: [], decisions: [], schedules: [], paused_scopes: [] },
    }));
    const appCss = await readSrc('../view/app.css');
    const railCss = await readSrc('../view/sidebar/activity-rail.css');

    // Non-inherited content-visibility:hidden + z-index:-1 on .bf-pane-slot.bf-pane-hidden prevents Blink Oilpan churn
    expect(appCss).toContain('.bf-pane-slot.bf-pane-hidden');
    expect(appCss).toContain('content-visibility: hidden;');
    expect(appCss).not.toContain('.bf-pane-hidden *');
    // Rail buttons must not trigger 60fps CSS transition animations on rapid clicks
    expect(railCss).not.toMatch(/\.bf-rail\s+\.bf-btn\s*\{[^}]*transition\s*:/);

    routerStore.activePane = 'home';
    routerStore.workbenchOpen = false;
    const view = render(App);
    await tick();

    routerStore.navigate('files');
    await tick();
    const filesEl1 = view.container.querySelector('.bf-files');
    expect(filesEl1).toBeTruthy();

    routerStore.navigate('tasks');
    await tick();
    const tasksEl1 = view.container.querySelector('.bf-tasks');
    expect(tasksEl1).toBeTruthy();

    routerStore.navigate('tools');
    await tick();
    const toolsEl1 = view.container.querySelector('.bf-tools-shell');
    expect(toolsEl1).toBeTruthy();

    routerStore.navigate('usage');
    await tick();
    const usageEl1 = view.container.querySelector('.bf-usage');
    expect(usageEl1).toBeTruthy();

    // Switching back to home and revisiting all 4 panes reuses exact same DOM subtrees (0 unmount/remount)
    routerStore.navigate('home');
    await tick();
    routerStore.navigate('files');
    await tick();
    expect(view.container.querySelector('.bf-files')).toBe(filesEl1);
    expect(view.container.querySelector('.bf-tasks')).toBe(tasksEl1);
    expect(view.container.querySelector('.bf-tools-shell')).toBe(toolsEl1);
    expect(view.container.querySelector('.bf-usage')).toBe(usageEl1);

    // Bounded router history (<= 64 entries) across 150 rapid switches
    for (let i = 0; i < 150; i += 1) {
      routerStore.navigate(i % 2 === 0 ? 'files' : 'tasks');
    }
    let backCount = 0;
    while (routerStore.canGoBack && backCount < 200) {
      routerStore.goBack();
      backCount += 1;
    }
    expect(backCount).toBe(64);
    view.unmount();
  });

  it('§2 Cross-host file:/// guard: rejects foreign-OS paths (0 file:/// emitted) and routes synced cross-host images via tool.file.preview_token({ sha256, file_path, proj_id })', async () => {
    const macAttach = ['', 'Users', 'demo', 'Library', 'Application Support', 'botflow-desktop', 'data', 'attachments', 'shot.jpg'].join('/');
    const winAttach = ['C:', 'Users', 'demo', 'AppData', 'Local', 'BotFlow', 'data', 'attachments', 'shot.jpg'].join('\\');
    const linuxAttach = ['', 'home', 'dev', 'work', 'shot.png'].join('/');

    // Windows host rejects POSIX/macOS paths, accepts Windows drive & UNC paths
    expect(isLocalPathCompatibleWithCurrentHost(macAttach, 'win')).toBe(false);
    expect(isLocalPathCompatibleWithCurrentHost(linuxAttach, 'win')).toBe(false);
    expect(isLocalPathCompatibleWithCurrentHost(winAttach, 'win')).toBe(true);
    expect(isLocalPathCompatibleWithCurrentHost('\\\\fileserver\\share\\pic.png', 'win')).toBe(true);
    expect(toSafeLocalMediaPreviewUrl(macAttach, 'win')).toBeNull();
    expect(toSafeLocalMediaPreviewUrl(winAttach, 'win')).toMatch(/^file:\/\/\/C:\/Users\//);

    // macOS host rejects Windows & Linux /home paths, accepts macOS paths
    expect(isLocalPathCompatibleWithCurrentHost(winAttach, 'mac')).toBe(false);
    expect(isLocalPathCompatibleWithCurrentHost(linuxAttach, 'mac')).toBe(false);
    expect(isLocalPathCompatibleWithCurrentHost(macAttach, 'mac')).toBe(true);

    // Linux host rejects Windows & macOS /Users/example/Library/Application Support/... paths
    expect(isLocalPathCompatibleWithCurrentHost(winAttach, 'linux')).toBe(false);
    expect(isLocalPathCompatibleWithCurrentHost(macAttach, 'linux')).toBe(false);
    expect(isLocalPathCompatibleWithCurrentHost(linuxAttach, 'linux')).toBe(true);

    // Simulate Windows Follower host rendering a macOS-origin synced attachment
    (window as { bfHost?: Record<string, unknown> }).bfHost = { windowChromeStyle: 'win' };
    expect(normalizeDisplayMediaUrl(`file://${macAttach}`)).toBe('');
    expect(resolveToolImageTarget(macAttach, null)).toBeNull();

    const previewCalls: Array<Record<string, unknown>> = [];
    vi.spyOn(rpcClient, 'call').mockImplementation((async (method: string, params?: Record<string, unknown>) => {
      if (method === 'tool.file.preview_token') {
        previewCalls.push(params ?? {});
        return { url: '/file/tok_win_fallback_1' };
      }
      return {};
    }) as typeof rpcClient.call);

    routerStore.projId = 42;
    const view = render(ComposerAttachmentsBar, {
      props: {
        variant: 'bubble',
        items: [
          {
            id: 'att-mac-1',
            name: 'shot.jpg',
            path: macAttach,
            sha256: 'deadbeef1234',
            mime: 'image/jpeg',
            size: 12000,
            kind: 'image',
          },
        ],
      },
    });
    await tick();
    await Promise.resolve();
    await tick();

    // Must NEVER emit file:///Users/... on Windows host; must call tool.file.preview_token with sha256 + file_path + proj_id
    const imgs = [...view.container.querySelectorAll('img')];
    for (const img of imgs) {
      expect(img.getAttribute('src') ?? '').not.toContain('file:///Users/');
    }
    expect(previewCalls).toHaveLength(1);
    expect(previewCalls[0]).toMatchObject({
      proj_id: 42,
      file_path: macAttach,
      sha256: 'deadbeef1234',
    });
    expect(imgs.some((img) => (img.getAttribute('src') ?? '').includes('/file/tok_win_fallback_1'))).toBe(true);
    view.unmount();
  });

  it('§3.1 Done pagination preservation: refresh(projId) and refreshAll([projId]) preserve 70 loaded DONE tasks without resetting back to 20', async () => {
    const makeDone = (start: number, count: number) =>
      Array.from({ length: count }, (_, idx) => ({
        id: start + idx,
        proj_id: 7,
        title: `Done #${start + idx}`,
        status: 'DONE',
      }));

    const first20 = makeDone(1001, 20);
    const next50 = makeDone(1021, 50);

    let callNum = 0;
    mockRpcTransport(async (req) => {
      const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as Record<string, unknown>;
      const params = (parsed.params && typeof parsed.params === 'object' ? parsed.params : parsed) as Record<string, unknown>;
      if (req.method === 'task.list') {
        callNum += 1;
        if (params.include_done === false) {
          return {
            ok: true,
            result: {
              items: [{ id: 1, proj_id: 7, title: 'Active 1', status: 'DOING' }],
              active_count: 1,
              done_total_count: 90,
              done_returned: 0,
              has_more_done: true,
              total_count: 91,
            },
          };
        }
        if (Number(params.offset ?? 0) === 20) {
          return {
            ok: true,
            result: {
              items: next50,
              active_count: 1,
              done_total_count: 90,
              done_returned: 50,
              has_more_done: true,
              total_count: 91,
            },
          };
        }
        return {
          ok: true,
          result: {
            items: [{ id: 1, proj_id: 7, title: 'Active 1', status: 'DOING' }, ...first20],
            active_count: 1,
            done_total_count: 90,
            done_returned: 20,
            has_more_done: true,
            total_count: 91,
          },
        };
      }
      return { ok: true, result: { items: [], decisions: [], schedules: [], paused_scopes: [] } };
    });

    await tasksStore.refresh(7);
    expect(tasksStore.tasks.filter((t) => t.projId === 7 && t.status === 'DONE')).toHaveLength(20);

    await tasksStore.loadMoreDone(7, 50);
    expect(tasksStore.tasks.filter((t) => t.projId === 7 && t.status === 'DONE')).toHaveLength(70);

    // Subsequent refresh(7) returns only done_limit=20, but store MUST retain all 70 loaded DONE tasks
    await tasksStore.refresh(7);
    expect(tasksStore.tasks.filter((t) => t.projId === 7 && t.status === 'DONE')).toHaveLength(70);
    expect(tasksStore.getProjectSummary(7)?.doneReturned).toBe(70);
    expect(tasksStore.getProjectSummary(7)?.hasMoreDone).toBe(true);

    // Subsequent refreshAll([7]) (include_done:false) MUST also retain all 70 loaded DONE tasks
    await tasksStore.refreshAll([7]);
    expect(tasksStore.tasks.filter((t) => t.projId === 7 && t.status === 'DONE')).toHaveLength(70);
    expect(callNum).toBeGreaterThanOrEqual(4);
  });

  it('§3.2 0-bot named_group Stop shimmer: skips optimistic stream on 0-bot send, settles stopActiveTurn immediately when botId/turnId=0 or cancelled=0, and auto-settles stuck cancelling after 5s', async () => {
    vi.useFakeTimers();
    chatStore.conversations = [
      {
        id: 88,
        projId: 1,
        title: 'Empty Group',
        isGroup: true,
        kind: 'named_group',
        memberBotIds: [],
        unreadCount: 0,
        dissolved: false,
      },
    ];
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.send') {
        return { ok: true, result: { id: 9001, conv_id: 88, conv_seq: 1, turn_id: 0 } };
      }
      if (req.method === 'agent.turn.cancel') {
        return { ok: true, result: { cancelled: 0 } };
      }
      return { ok: true, result: {} };
    });

    // Sending in 0-bot named_group must NOT leave a phantom optimistic stream active
    await chatStore.sendMessage(88, 'hello empty group', { botId: 0 });
    expect(streamStore.getHot(88)?.active ?? false).toBe(false);

    // Stopping when botId <= 0 or turnId <= 0 immediately settles stream instead of sticking in cancelling
    streamStore.beginOptimisticSend(88, { botId: 0 });
    expect(streamStore.getHot(88)?.active).toBe(true);
    await chatStore.stopActiveTurn(88, 0);
    expect(streamStore.getHot(88)?.active ?? false).toBe(false);

    // Stopping when backend returns { cancelled: 0 } also settles immediately
    streamStore.beginOptimisticSend(88, { botId: 5 });
    streamStore.bindActiveMsgId(88, 9002, 42);
    await chatStore.stopActiveTurn(88, 5);
    expect(streamStore.getHot(88)?.active ?? false).toBe(false);

    // Bounded 5s safety timeout clears stuck cancelling state if no turn_end arrives
    streamStore.beginOptimisticSend(88, { botId: 5 });
    streamStore.markCancelling(88);
    expect(streamStore.getHot(88)?.phase).toBe('cancelling');
    await vi.advanceTimersByTimeAsync(5_050);
    expect(streamStore.getHot(88)?.active ?? false).toBe(false);
  });

  it('§3.3 Linux idle CPU: pauses working animations on both bf-doc-hidden & bf-window-hidden and responds to powerMonitor lock/suspend IPC', async () => {
    const botCss = await readSrc('../view/common/bot-avatar.css');
    const procCss = await readSrc('../view/chat/turn-process-panel.css');
    const termCss = await readSrc('../view/workbench/terminal-tab.css');

    for (const css of [botCss, procCss, termCss]) {
      expect(css).toContain('html.bf-doc-hidden');
      expect(css).toContain('html.bf-window-hidden');
    }

    let powerCb: ((hidden: boolean) => void) | null = null;
    (window as { bfHost?: Record<string, unknown> }).bfHost = {
      onPowerVisibility: (cb: (hidden: boolean) => void) => {
        powerCb = cb;
        return () => {
          powerCb = null;
        };
      },
    };

    const coord = createAppCoreCoordinator({ onSyncedProject: () => undefined });
    const hiddenEvents: boolean[] = [];
    const unmount = mountAppLifecycle({
      coordinator: coord,
      needsInitialPair: true,
      getAppEl: () => undefined,
      getActiveProjId: () => 0,
      onToggleSidebar: () => undefined,
      onOpenWorkbenchTab: () => undefined,
      onApplyResponsiveWidth: () => undefined,
      onWindowHiddenChange: (h) => hiddenEvents.push(h),
    });

    expect(powerCb).not.toBeNull();
    // DPMS / lock-screen / suspend forces bf-doc-hidden + bf-window-hidden even when document.hidden is false
    powerCb!(true);
    expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(true);
    expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(true);
    expect(hiddenEvents.at(-1)).toBe(true);

    // unlock-screen / resume restores visible state
    powerCb!(false);
    expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
    expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(false);
    expect(hiddenEvents.at(-1)).toBe(false);

    unmount();
    coord.dispose();
  });

  it('§3.4 WIN follower storm coalescing: scheduleSyncAppliedRefresh cancels standalone 800ms store timers synchronously so 500ms coordinator fires once without duplicate fetches', async () => {
    vi.useFakeTimers();
    const rpcCounts = new Map<string, number>();
    vi.spyOn(rpcClient, 'call').mockImplementation((async (method: string) => {
      rpcCounts.set(method, (rpcCounts.get(method) ?? 0) + 1);
      if (method === 'chat.conv.list') return { convs: [{ id: 10, proj_id: 1, title: 'DM', kind: 'dm', member_bot_ids: [2] }] };
      return { items: [], tasks: [], decisions: [], schedules: [], paused_scopes: [], projects: [{ id: 1, proj_uid: 'p1', name: 'P1', archived: false }], bots: [] };
    }) as typeof rpcClient.call);

    routerStore.activePane = 'home';
    routerStore.projId = 1;
    workspaceStore.projects = [
      { id: 1, projUid: 'p1', name: 'P1', description: '', workspacePath: '/p1', archived: false, managerBotId: null, stages: [], homeModulesOrder: [] },
      { id: 2, projUid: 'p2', name: 'P2', description: '', workspacePath: '/p2', archived: false, managerBotId: null, stages: [], homeModulesOrder: [] },
    ];

    const coord = createAppCoreCoordinator({ onSyncedProject: () => undefined });

    // Trigger standalone store sync timers (800ms debounce) then sync_applied 50ms later
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_PROJ, payload: { event: 'sync', proj_id: 0 } });
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_CONV, payload: { event: 'sync' } });
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_TASK, payload: { event: 'sync', proj_id: 1 } });
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_TODO, payload: { event: 'sync' } });
    await vi.advanceTimersByTimeAsync(50);

    coord.scheduleSyncAppliedRefresh();
    await vi.advanceTimersByTimeAsync(1_200);

    // Exactly ONE snapshot, ONE todo list, ONE decision list (active proj 1 only; 0 bg proj 2 fan-out), ZERO duplicate 800ms fire
    expect(rpcCounts.get('chat.snapshot')).toBe(1);
    expect(rpcCounts.get('sec.todo.list')).toBe(1);
    expect(rpcCounts.get('task.decision.list')).toBe(1);
    coord.dispose();
  });

  it('§3.5 FilesExplorerView true read-LRU: insert 1..48 -> read hit 1 -> insert 49 evicts & revokes 2 (not 1)', async () => {
    const revoked: string[] = [];
    let blobSeq = 0;
    const origCreate = URL.createObjectURL;
    const origRevoke = URL.revokeObjectURL;
    const blobByToken = new Map<string, string>();
    const tokenQueue: string[] = [];
    URL.createObjectURL = vi.fn(() => {
      const tok = tokenQueue.shift() ?? `extra-${++blobSeq}`;
      const u = `blob:rc4-lru-${tok}`;
      blobByToken.set(tok, u);
      blobSeq += 1;
      return u;
    });
    URL.revokeObjectURL = vi.fn((u: string) => {
      revoked.push(u);
    });
    try {
    vi.spyOn(globalThis, 'fetch').mockImplementation(async (input) => {
      const url = String(input);
      const m = /tok_(\d+)/.exec(url);
      if (m) tokenQueue.push(m[1]!);
      return new Response(new Blob([url], { type: 'image/png' }), { status: 200 });
    });
    vi.spyOn(rpcClient, 'call').mockImplementation((async (method: string, params?: Record<string, unknown>) => {
      if (method === 'tool.file.preview_token') {
        return { url: `/file/tok_${String(params?.attach_id ?? 'x')}` };
      }
      return {};
    }) as typeof rpcClient.call);

    const makeItems = (ids: number[]) =>
      ids.map((id) => ({
        id,
        proj_id: 1,
        file_path: `img_${id}.png`,
        mime_type: 'image/png',
        size_bytes: 1024,
        created_ms: 1_700_000_000_000 + id,
      }));

    const baseProps = {
      folders: [],
      showFolders: false,
      viewMode: 'md-icons' as const,
      sortKey: 'date' as const,
      sortDir: 'asc' as const,
      projId: 1,
      workdir: null,
      loading: false,
      selectedIds: new Set<number>(),
      onOpenFolder: () => undefined,
      onSelectFile: () => undefined,
      onOpenFile: () => undefined,
      onPreviewToken: () => undefined,
      onHeaderSort: () => undefined,
    };

    // Mount with 48 items -> fills LRU cache [1..48]
    const initial48 = makeItems(Array.from({ length: 48 }, (_, i) => i + 1));
    const view = render(FilesExplorerView, {
      props: {
        ...baseProps,
        items: initial48,
      },
    });
    await vi.waitFor(() => expect(blobByToken.size).toBe(48));
    // Let final microtask commit rememberResolvedThumb for #48
    await tick();
    await Promise.resolve();
    expect(revoked).toHaveLength(0);

    // Re-render filtering to ONLY item 1 -> read hit on item 1 via thumbFor() moves 1 to MRU (making 2 the oldest!)
    await view.rerender({
      ...baseProps,
      items: [initial48[0]!],
    });
    await tick();

    // Now add item 49 -> must evict & revoke item 2 (`blob:rc4-lru-2`), NOT item 1 (`blob:rc4-lru-1`)!
    const item49 = makeItems([49])[0]!;
    await view.rerender({
      ...baseProps,
      items: [initial48[0]!, item49],
    });
    await vi.waitFor(() => expect(revoked.length).toBeGreaterThanOrEqual(1));
    expect(revoked).toContain('blob:rc4-lru-2');
    expect(revoked).not.toContain('blob:rc4-lru-1');
    view.unmount();
    } finally {
      URL.createObjectURL = origCreate;
      URL.revokeObjectURL = origRevoke;
    }
  });
});

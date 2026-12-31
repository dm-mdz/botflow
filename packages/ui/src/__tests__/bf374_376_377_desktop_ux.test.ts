import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { filesStore } from '../bindings/files.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import {
  computePlushRigDrawPx,
  computePlushStaticDrawPx,
} from '../components/common/plush_motion';
import FilesExplorerView from '../components/workbench/files/FilesExplorerView.svelte';
import FilesPane from '../components/workbench/files/FilesPane.svelte';
import {
  buildCoreThumbUrl,
  resolveFileThumbnailUrl,
} from '../components/workbench/files/file_explorer_model';
import HomeTaskBoard from '../shells/wide/home/HomeTaskBoard.svelte';
import { PRIMARY_RAIL_NAV } from '../shells/wide/sidebar/rail_items';
import TasksPane from '../components/workbench/tasks/TasksPane.svelte';
import { mockHostBridge, mockRpcTransport } from './test_harness';

describe('BF-374 / BF-376 / BF-377 Desktop UX Wave', () => {
  afterEach(() => {
    tasksStore.tasks = [];
    tasksStore.decisions = [];
    tasksStore.pausedScopes = [];
    filesStore.items = [];
  });

  it('BF-374: clock rail item is 定时任务 and TasksPane shows pure schedules view without board/decisions tabs', async () => {
    const clockItem = PRIMARY_RAIL_NAV.find((i) => i.id === 'tasks');
    expect(clockItem?.icon).toBe('clock');
    expect(clockItem?.label).toBe('定时任务');

    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p1',
        name: '演示项目',
        description: '',
        workspacePath: '/repo',
        archived: false,
        managerBotId: 11,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 11,
        projId: 1,
        groupId: null,
        name: '总控 Bot',
        role: '管理',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: true,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-local',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
    routerStore.projId = 1;
    const scheduleList: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'task.schedule.list') {
        return { ok: true, result: { schedules: [...scheduleList] } };
      }
      if (req.method === 'task.schedule.upsert') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes) || '{}') as Record<string, unknown>;
        const p = (parsed.params ?? parsed) as Record<string, unknown>;
        const id = Number(p.id ?? 0) || scheduleList.length + 1;
        const row = {
          id,
          proj_id: Number(p.proj_id ?? 1),
          bot_id: Number(p.bot_id ?? 11),
          conv_id: 0,
          cron_or_sec: String(p.cron_or_sec ?? p.expr ?? '0 9 * * *'),
          prompt_text: String(p.prompt_text ?? p.prompt ?? ''),
          enabled: p.enabled !== false,
          next_run_ms: 1700000000000,
        };
        const idx = scheduleList.findIndex((s) => s.id === id);
        if (idx >= 0) scheduleList[idx] = row;
        else scheduleList.push(row);
        return { ok: true, result: { id, schedule: row } };
      }
      return { ok: true, result: { ok: true, items: [] } };
    });

    const view = render(TasksPane, { projId: 1 });
    expect(screen.queryByTestId('tasks-back-btn')).toBeNull();
    expect(screen.getByTestId('tasks-refresh-btn')).toBeTruthy();
    expect(screen.getByTestId('tasks-schedules-heading').textContent).toContain('定时任务');
    expect(screen.getByTestId('schedules-tab')).toBeTruthy();
    expect(screen.queryByTestId('tasks-subtab-board')).toBeNull();
    expect(screen.queryByTestId('tasks-subtab-decisions')).toBeNull();
    // BF-388: Form starts collapsed so there is only one "+ 定时任务" CTA on screen
    expect(screen.queryByTestId('schedule-form')).toBeNull();
    const headerCta = screen.getByTestId('tasks-new-schedule-btn');
    expect(headerCta.textContent?.trim()).toBe('+ 定时任务');

    // Expand create form: header switches to "收起", submit button says "创建任务" (zero duplicate "+ 定时任务")
    await fireEvent.click(headerCta);
    expect(headerCta.textContent?.trim()).toBe('收起');
    expect(screen.getByTestId('schedule-save-btn').textContent?.trim()).toBe('创建任务');
    expect(document.activeElement).toBe(screen.getByTestId('schedule-prompt-input'));

    // Submit creation: auto-collapses form and displays unambiguous "已创建" status (never bare "保存")
    await fireEvent.input(screen.getByTestId('schedule-prompt-input'), {
      target: { value: '每日巡检构建状态' },
    });
    await fireEvent.click(screen.getByTestId('schedule-save-btn'));
    await waitFor(() => {
      expect(screen.queryByTestId('schedule-form')).toBeNull();
      expect(screen.getByTestId('schedule-feedback').textContent?.trim()).toBe('已创建');
    });
    expect(headerCta.textContent?.trim()).toBe('+ 定时任务');
    expect(screen.getByTestId('schedule-row-1')).toBeTruthy();

    // Edit existing schedule: opens form with "保存修改", saving collapses form and shows "已保存"
    await fireEvent.click(screen.getByRole('button', { name: '编辑' }));
    expect(headerCta.textContent?.trim()).toBe('收起');
    expect(screen.getByTestId('schedule-save-btn').textContent?.trim()).toBe('保存修改');
    await fireEvent.click(screen.getByTestId('schedule-save-btn'));
    await waitFor(() => {
      expect(screen.queryByTestId('schedule-form')).toBeNull();
      expect(screen.getByTestId('schedule-feedback').textContent?.trim()).toBe('已保存');
    });
    view.unmount();
  });

  it('BF-374: HomeTaskBoard supports in-place task creation, expand-all, status transitions, and decision answers without jumping', async () => {
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p1',
        name: '演示项目',
        description: '',
        workspacePath: '/repo',
        archived: false,
        managerBotId: 11,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 11,
        projId: 1,
        groupId: null,
        name: '执行 Bot',
        role: '开发',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: true,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-local',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
    tasksStore.tasks = [
      { id: 101, projId: 1, title: '待办任务', description: '', status: 'OPEN', assigneeBotId: 11, batchId: null, updatedAtMs: 1 },
      { id: 102, projId: 1, title: '待审任务', description: '', status: 'REVIEW', assigneeBotId: 11, batchId: null, updatedAtMs: 2 },
      { id: 103, projId: 1, title: '已完任务', description: '', status: 'DONE', assigneeBotId: 11, batchId: null, updatedAtMs: 3 },
    ];
    tasksStore.decisions = [
      { id: 201, projId: 1, question: '选用哪套图标？', options: ['方案A', '方案B'], status: 'OPEN' },
    ];

    const methods: string[] = [];
    mockRpcTransport(async (req) => {
      methods.push(req.method);
      return { ok: true, result: { ok: true, id: 104 } };
    });

    const jumped: number[] = [];
    const view = render(HomeTaskBoard, {
      projId: 1,
      onOpenBotConv: () => undefined,
      onOpenTasks: (pid: number) => jumped.push(pid),
    });

    // Clicking "+ 新建任务" opens TaskModal in-place instead of jumping
    await fireEvent.click(screen.getByTestId('htb-new-task-1'));
    expect(screen.getByTestId('task-create-form')).toBeTruthy();
    expect(jumped).toEqual([]);
    await fireEvent.click(screen.getByRole('button', { name: '取消' }));

    // Clicking "全部任务" expands done lane in-place instead of jumping
    expect(screen.queryByTestId('htb-lane-done-1')).toBeNull();
    await fireEvent.click(screen.getByTestId('htb-all-tasks-1'));
    expect(screen.getByTestId('htb-lane-done-1')).toBeTruthy();
    expect(screen.getByText('已完任务')).toBeTruthy();
    expect(jumped).toEqual([]);

    // In-place task status transitions and decision answer
    await fireEvent.click(screen.getByTestId('task-start-101'));
    await waitFor(() => expect(methods).toContain('task.update'));

    await fireEvent.click(screen.getByTestId('task-accept-102'));
    await waitFor(() => expect(methods).toContain('task.accept'));

    await fireEvent.click(screen.getByTestId('htb-dec-opt-201-0'));
    await waitFor(() => expect(methods).toContain('task.decision.answer'));
    expect(jumped).toEqual([]);
    view.unmount();
  });

  it('BF-376: FilesPane auto-fetches core preview_token ?thumb=1&w=320 thumbnails across views, caches by attachId, and degrades on error', async () => {
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41689' });
    routerStore.projId = 1;
    prefsStore.fileViewMode = 'grid'; // lg-icons
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p1',
        name: '素材库',
        description: '',
        workspacePath: '/repo',
        archived: false,
        managerBotId: 11,
        stages: [],
        homeModulesOrder: [],
      },
    ];

    // Non-/file/ image path does not emit broken botflow://__local_media URL
    expect(
      resolveFileThumbnailUrl(
        {
          id: 42,
          proj_id: 1,
          file_path: '.botflow/attachments/att_20261208_shot.png',
          mime_type: 'image/png',
          size_bytes: 2048,
          created_ms: 1000,
        },
        '/repo',
      ),
    ).toBeNull();
    expect(buildCoreThumbUrl('/file/tok_a', 320)).toBe(
      'http://127.0.0.1:41689/file/tok_a?thumb=1&w=320',
    );

    const tokenCalls: Array<{ attach_id?: number; file_path?: string }> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.attach.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                id: 42,
                proj_id: 1,
                file_path: '.botflow/attachments/att_20261208_shot.png',
                mime_type: 'image/png',
                size_bytes: 2048,
                created_ms: 3000,
              },
              {
                id: 43,
                proj_id: 1,
                file_path: '/repo/docs/spec.md',
                mime_type: 'text/markdown',
                size_bytes: 512,
                created_ms: 2000,
              },
              {
                id: 44,
                proj_id: 1,
                file_path: '/repo/media/demo.mp4',
                mime_type: 'video/mp4',
                size_bytes: 1024 * 1024,
                created_ms: 1000,
              },
            ],
          },
        };
      }
      if (req.method === 'tool.file.preview_token') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
          params?: { attach_id?: number; file_path?: string };
        };
        tokenCalls.push(body.params ?? {});
        return {
          ok: true,
          result: { token: 'tok_img_42', url: '/file/tok_img_42', max_uses: 3 },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(FilesPane, { projId: 1 });
    const expectedSrc = 'http://127.0.0.1:41689/file/tok_img_42?thumb=1&w=320';

    // lg-icons renders real thumbnail image
    await waitFor(() => {
      const card = screen.getByTestId('file-item-42');
      const img = card.querySelector('img') as HTMLImageElement | null;
      expect(img).toBeTruthy();
      expect(img?.src).toBe(expectedSrc);
    });
    expect(tokenCalls).toHaveLength(1);
    expect(tokenCalls[0]?.attach_id).toBe(42);

    // Switch to xl-icons, list, and details: cached thumb renders with ZERO extra preview_token calls
    for (const mode of ['xl-icons', 'list', 'details'] as const) {
      await fireEvent.click(screen.getByTestId('files-view-menu-btn'));
      await fireEvent.click(screen.getByTestId(`files-view-opt-${mode}`));
      await waitFor(() => {
        const node = screen.getByTestId('file-item-42');
        const img = node.querySelector('img') as HTMLImageElement | null;
        expect(img).toBeTruthy();
        expect(img?.src).toBe(expectedSrc);
      });
    }
    expect(tokenCalls).toHaveLength(1);

    // True image load failure: allows one refresh retry then degrades gracefully to placeholder icon
    const imgEl = screen.getByTestId('file-item-42').querySelector('img') as HTMLImageElement;
    await fireEvent.error(imgEl);
    await waitFor(() => expect(tokenCalls.length).toBeGreaterThanOrEqual(1));
    const retriedImg = screen.getByTestId('file-item-42').querySelector('img') as HTMLImageElement | null;
    if (retriedImg) {
      await fireEvent.error(retriedImg);
    }
    await waitFor(() => {
      expect(screen.getByTestId('file-item-42').querySelector('img')).toBeNull();
      expect(screen.getByTestId('file-item-42').querySelector('svg')).toBeTruthy();
    });
    expect(tokenCalls.length).toBeLessThanOrEqual(2);
    view.unmount();
  });

  it('BF-376 R-2: caches thumbnail as Blob ObjectURL across 5 view switches (1 token + 1 fetch), revokes on unmount, and retries once on 403', async () => {
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41689' });
    routerStore.projId = 1;
    prefsStore.fileViewMode = 'grid';
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p1',
        name: '素材库',
        description: '',
        workspacePath: '/repo',
        archived: false,
        managerBotId: 11,
        stages: [],
        homeModulesOrder: [],
      },
    ];

    const createdBlobs: string[] = [];
    const revokedBlobs: string[] = [];
    const origCreate = URL.createObjectURL;
    const origRevoke = URL.revokeObjectURL;
    URL.createObjectURL = vi.fn(() => {
      const u = `blob:bf376-thumb-${createdBlobs.length + 1}`;
      createdBlobs.push(u);
      return u;
    });
    URL.revokeObjectURL = vi.fn((u: string) => {
      revokedBlobs.push(u);
    });

    let tokenIssues = 0;
    let thumbFetches = 0;
    let firstThumb403 = true;

    vi.stubGlobal(
      'fetch',
      vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
        const url = typeof input === 'string' ? input : input instanceof URL ? input.toString() : input.url;
        if (url.includes('/file/')) {
          thumbFetches += 1;
          if (firstThumb403) {
            firstThumb403 = false;
            return { ok: false, status: 403 } as unknown as Response;
          }
          return {
            ok: true,
            status: 200,
            blob: async () => new Blob([new Uint8Array([137, 80, 78, 71])], { type: 'image/png' }),
          } as unknown as Response;
        }
        const bodyText = init?.body instanceof Uint8Array
          ? new TextDecoder().decode(init.body)
          : typeof init?.body === 'string'
            ? init.body
            : '{}';
        const parsed = JSON.parse(bodyText) as { method?: string };
        if (parsed.method === 'tool.file.attach.list') {
          return {
            ok: true,
            status: 200,
            json: async () => ({
              ok: true,
              result: {
                items: [
                  {
                    id: 77,
                    proj_id: 1,
                    file_path: '.botflow/attachments/att_blob_77.png',
                    mime_type: 'image/png',
                    size_bytes: 4096,
                    created_ms: 9000,
                  },
                ],
              },
            }),
          } as unknown as Response;
        }
        if (parsed.method === 'tool.file.preview_token') {
          tokenIssues += 1;
          return {
            ok: true,
            status: 200,
            json: async () => ({
              ok: true,
              result: { token: `tok_${tokenIssues}`, url: `/file/tok_${tokenIssues}`, max_uses: 3 },
            }),
          } as unknown as Response;
        }
        return { ok: true, status: 200, json: async () => ({ ok: true, result: {} }) } as unknown as Response;
      }),
    );

    try {
      const view = render(FilesPane, { projId: 1 });
      // First fetch gets 403 -> automatically re-issues token once and succeeds with Blob ObjectURL
      await waitFor(() => {
        const img = screen.getByTestId('file-item-77').querySelector('img') as HTMLImageElement | null;
        expect(img).toBeTruthy();
        expect(img?.src).toBe('blob:bf376-thumb-1');
      });
      expect(tokenIssues).toBe(2);
      expect(thumbFetches).toBe(2);

      // Switch across 5 views: ZERO extra preview_token RPCs and ZERO extra fetch GETs
      for (const mode of ['xl-icons', 'md-icons', 'sm-icons', 'list', 'details'] as const) {
        await fireEvent.click(screen.getByTestId('files-view-menu-btn'));
        await fireEvent.click(screen.getByTestId(`files-view-opt-${mode}`));
        await waitFor(() => {
          const img = screen.getByTestId('file-item-77').querySelector('img') as HTMLImageElement | null;
          expect(img?.src).toBe('blob:bf376-thumb-1');
        });
      }
      expect(tokenIssues).toBe(2);
      expect(thumbFetches).toBe(2);

      // R2-1: Filter search to empty (image temporarily absent from props.items) then clear back -> thumbnail stays intact without degrading to placeholder
      const searchInput = screen.getByTestId('files-search-input') as HTMLInputElement;
      await fireEvent.input(searchInput, { target: { value: 'no_such_doc_xyz' } });
      await waitFor(() => {
        expect(screen.queryByTestId('file-item-77')).toBeNull();
      });
      await fireEvent.input(searchInput, { target: { value: '' } });
      await waitFor(() => {
        const img = screen.getByTestId('file-item-77').querySelector('img') as HTMLImageElement | null;
        expect(img).toBeTruthy();
        expect(img?.src).toBe('blob:bf376-thumb-1');
      });
      expect(tokenIssues).toBe(2);
      expect(thumbFetches).toBe(2);
      expect(revokedBlobs).toEqual([]);

      // Unmount revokes cached Blob ObjectURL (zero memory leak)
      view.unmount();
      expect(revokedBlobs).toContain('blob:bf376-thumb-1');
    } finally {
      URL.createObjectURL = origCreate;
      URL.revokeObjectURL = origRevoke;
      vi.unstubAllGlobals();
    }
  });

  it('BF-376: direct /file/<tok> thumbnail failure falls back once to preview_token', async () => {
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41689' });
    let tokenCount = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        tokenCount += 1;
        return { ok: true, result: { token: 'fresh_tok', url: '/file/fresh_tok', max_uses: 3 } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(FilesExplorerView, {
      projId: 1,
      items: [
        {
          id: 99,
          proj_id: 1,
          file_path: '/file/stale_tok.png',
          mime_type: 'image/png',
          size_bytes: 1024,
          created_ms: 5000,
        },
      ],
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

    const staleImg = screen.getByTestId('file-item-99').querySelector('img') as HTMLImageElement;
    expect(staleImg.src).toBe('http://127.0.0.1:41689/file/stale_tok.png?thumb=1&w=320');
    expect(tokenCount).toBe(0);

    await fireEvent.error(staleImg);
    await waitFor(() => {
      const recovered = screen.getByTestId('file-item-99').querySelector('img') as HTMLImageElement;
      expect(recovered?.src).toBe('http://127.0.0.1:41689/file/fresh_tok?thumb=1&w=320');
    });
    expect(tokenCount).toBe(1);
    view.unmount();
  });

  it('BF-377: static and live-rig draw sizes stay 100% aligned across 1x/2x/3x DPR while preserving HD for large avatars', () => {
    for (const dpr of [1, 2, 3]) {
      for (const size of [20, 24, 28, 32, 44, 48, 56, 112]) {
        expect(computePlushStaticDrawPx(size, 448, dpr)).toBe(
          computePlushRigDrawPx(size, 448, dpr),
        );
      }
    }
    expect(computePlushStaticDrawPx(56, 448, 3)).toBe(234);
    expect(computePlushStaticDrawPx(112, 448, 3)).toBe(448);
  });
});

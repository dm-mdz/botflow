import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import AppModals from '../app/AppModals.svelte';
import TasksPane from '../components/workbench/tasks/TasksPane.svelte';
import {
  importMcpEntriesToC,
  mergeAssetsFromC,
  normalizeMcpEndpointSignature,
} from '../components/workbench/tools/tools_c_sync';
import { createDefaultToolsState, type McpConnectionItem } from '../components/workbench/tools/tools_data';
import {
  parseScannedMcpRows,
  runHostAssetsScan,
} from '../components/workbench/tools/tools_plugins_sync_helpers';
import MemoryTab from '../components/workbench/workbench/MemoryTab.svelte';
import HomeTaskBoard from '../shells/wide/home/HomeTaskBoard.svelte';
import NotificationDrawer from '../shells/wide/sidebar/NotificationDrawer.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const CJK_RE = /[\u4e00-\u9fff]/;

describe('Car FE-3: BF-889 Approvals Route, BF-891 Single Empty CTA, BF-892 i18n, BF-910 MCP Dedup', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    routerStore.activePane = 'home';
    routerStore.tasksViewMode = 'schedules';
    routerStore.projId = 1;
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-1',
        name: 'AlphaProj',
        description: '',
        workspacePath: '/tmp/alpha',
        managerBotId: 11,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 11,
        projId: 1,
        groupId: null,
        name: 'LeadBot',
        role: 'manager',
        vendor: 'codex',
        model: 'gpt-5',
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
    mockRpcTransport(async () => ({ ok: true, result: { ok: true, items: [], schedules: [], decisions: [] } }));
  });

  afterEach(() => {
    cleanup();
    prefsStore.setLang('zh-CN');
    routerStore.tasksViewMode = 'schedules';
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('BF-889: NotificationDrawer & AppModals "去审批中心" opens ApprovalsCenterPane while openSchedules restores SchedulesTab', async () => {
    const onClose = vi.fn();
    const modals = render(AppModals, {
      notifOpen: true,
      onCloseNotif: onClose,
      onJumpTodo: vi.fn(),
      onAnswerTodo: vi.fn(),
    });
    await fireEvent.click(screen.getByTestId('notification-go-approvals-btn'));
    expect(onClose).toHaveBeenCalled();
    expect(routerStore.activePane).toBe('tasks');
    expect(routerStore.tasksViewMode).toBe('approvals');
    modals.unmount();

    // TasksPane renders ApprovalsCenterPane when tasksViewMode === 'approvals'
    const tp = render(TasksPane, { projId: 1, paneVisible: true });
    expect(screen.getByTestId('approvals-center-pane')).toBeTruthy();
    expect(screen.queryByTestId('tasks-schedules-heading')).toBeNull();

    // Switching back via openSchedules() renders Schedules view again
    routerStore.openSchedules();
    await waitFor(() => expect(screen.getByTestId('tasks-schedules-heading')).toBeTruthy());
    expect(screen.queryByTestId('approvals-center-pane')).toBeNull();
    tp.unmount();

    // Standalone NotificationDrawer fallback (without onOpenApprovals prop) also routes to approvals
    routerStore.activePane = 'home';
    routerStore.tasksViewMode = 'schedules';
    const nd = render(NotificationDrawer, { open: true, onClose: vi.fn() });
    await fireEvent.click(screen.getByTestId('notification-go-approvals-btn'));
    expect(routerStore.activePane).toBe('tasks');
    expect(routerStore.tasksViewMode).toBe('approvals');
    nd.unmount();
  });

  it('BF-891: empty HomeTaskBoard renders strictly ONE "+ 新建任务" CTA button (no duplicate inside empty card)', () => {
    tasksStore.tasks = [];
    tasksStore.decisions = [];
    const view = render(HomeTaskBoard, { projId: 1, onOpenBotConv: vi.fn() });
    expect(screen.getByTestId('htb-empty-1')).toBeTruthy();
    const newTaskButtons = view.getAllByRole('button', { name: /\+\s*新建任务/ });
    expect(newTaskButtons).toHaveLength(1);
    expect(newTaskButtons[0]?.getAttribute('data-testid')).toBe('htb-new-task-1');
    expect(screen.getByTestId('htb-empty-1').querySelectorAll('button')).toHaveLength(0);
    view.unmount();
  });

  it('BF-892: HomeTaskBoard (empty & populated lanes) and MemoryTab render zero untranslated CJK in English mode', async () => {
    prefsStore.setLang('en-US');

    // 1. Empty HomeTaskBoard in English
    tasksStore.tasks = [];
    tasksStore.decisions = [];
    const emptyBoard = render(HomeTaskBoard, { projId: 1, onOpenBotConv: vi.fn() });
    expect(emptyBoard.container.textContent ?? '').not.toMatch(CJK_RE);
    expect(screen.getByTestId('htb-new-task-1').textContent?.trim()).toBe('+ New Task');
    emptyBoard.unmount();

    // 2. Populated HomeTaskBoard across Running / Review / Pending / Done lanes in English
    tasksStore.tasks = [
      { id: 101, projId: 1, title: 'Build Core', description: '', status: 'IN_PROGRESS', assigneeBotId: 11, batchId: null, updatedAtMs: 1 },
      { id: 102, projId: 1, title: 'Review PR', description: '', status: 'REVIEW', assigneeBotId: 11, batchId: null, updatedAtMs: 2 },
      { id: 103, projId: 1, title: 'Queued Job', description: '', status: 'OPEN', assigneeBotId: 11, batchId: null, updatedAtMs: 3 },
      { id: 104, projId: 1, title: 'Shipped Fix', description: '', status: 'DONE', assigneeBotId: 11, batchId: null, updatedAtMs: 4 },
    ];
    tasksStore.decisions = [
      { id: 201, projId: 1, question: 'Ship release?', options: ['Yes', 'No'], status: 'OPEN' },
    ];
    const fullBoard = render(HomeTaskBoard, { projId: 1, onOpenBotConv: vi.fn() });
    await fireEvent.click(screen.getByTestId('htb-all-tasks-1'));
    expect(fullBoard.container.textContent ?? '').not.toMatch(CJK_RE);
    fullBoard.unmount();

    // 3. MemoryTab (Global & Bot scopes + over-limit warning + Save status) in English
    const mem = render(MemoryTab, { projId: 1, initialBotId: 11, onSave: vi.fn().mockResolvedValue(undefined) });
    expect(mem.container.textContent ?? '').not.toMatch(CJK_RE);
    expect(mem.getByTestId('memory-tab').getAttribute('aria-label')).not.toMatch(CJK_RE);
    expect(mem.getByTestId('memory-textarea').getAttribute('placeholder')).not.toMatch(CJK_RE);

    await fireEvent.click(mem.getByTestId('memory-scope-bot'));
    expect(mem.container.textContent ?? '').not.toMatch(CJK_RE);
    expect(mem.getByTestId('memory-textarea').getAttribute('placeholder')).not.toMatch(CJK_RE);

    await fireEvent.input(mem.getByTestId('memory-textarea'), { target: { value: 'a'.repeat(4005) } });
    expect(mem.getByTestId('memory-limit-warning').textContent ?? '').not.toMatch(CJK_RE);

    await fireEvent.input(mem.getByTestId('memory-textarea'), { target: { value: 'English memory note' } });
    await fireEvent.click(mem.getByTestId('memory-save-btn'));
    await waitFor(() => expect(mem.container.textContent).toContain('Saved'));
    expect(mem.container.textContent ?? '').not.toMatch(CJK_RE);
    mem.unmount();
  });

  it('BF-910: MCP host scan & import deduplicates identical cua-driver rows within batch and against existing mcpList', async () => {
    const existing: McpConnectionItem[] = [
      {
        id: 'c-mcp-cua-driver',
        name: 'cua-driver',
        command: '/opt/botflow/bin/cua-driver',
        args: ['--mcp'],
        transport: 'stdio',
        projId: 'all',
        scope: 'all',
        enabled: true,
        source: 'local',
      },
    ];
    expect(normalizeMcpEndpointSignature(existing[0]!)).toBe('stdio|/opt/botflow/bin/cua-driver --mcp');

    // 1. parseScannedMcpRows deduplicates both same-name & same-endpoint aliases (cua-driver + cua-driver_a3df968b) + intra-batch duplicates
    const parsed = parseScannedMcpRows(
      [
        { name: 'cua-driver', transport: 'stdio', command: '/opt/botflow/bin/cua-driver', args: ['--mcp'] },
        { name: 'cua-driver_a3df968b', transport: 'stdio', command: '/opt/botflow/bin/cua-driver', args: ['--mcp'] },
        { name: 'dao', transport: 'stdio', command: '/usr/local/bin/dao', args: ['mcp'] },
        { name: 'DAO', transport: 'stdio', command: '/usr/local/bin/dao', args: ['mcp'] },
      ],
      'all',
      'all',
      existing,
    );
    expect(parsed.candidates.map((c) => c.name)).toEqual(['dao']);
    expect(parsed.skipped).toBe(3);

    // 2. importMcpEntriesToC also blocks duplicate endpoint signatures & duplicate names within entries
    let upsertCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.asset.upsert') {
        upsertCalls += 1;
        return { ok: true, result: { ok: true, id: 90 + upsertCalls } };
      }
      if (req.method === 'tool.host.assets.scan') {
        return {
          ok: true,
          result: {
            mcp: [
              { name: 'cua-driver', transport: 'stdio', command: '/opt/botflow/bin/cua-driver', args: ['--mcp'] },
              { name: 'cua-driver', transport: 'stdio', command: '/opt/botflow/bin/cua-driver', args: ['--mcp'] },
              { name: 'cua-driver_a3df968b', transport: 'stdio', command: '/opt/botflow/bin/cua-driver', args: ['--mcp'] },
              { name: 'fresh-tool', transport: 'http', url: 'http://127.0.0.1:9988/mcp/' },
              { name: 'fresh-tool-dup-url', transport: 'http', url: 'http://127.0.0.1:9988/mcp' },
            ],
            skills: [],
          },
        };
      }
      if (req.method === 'acct.asset.list') {
        return {
          ok: true,
          result: {
            items: [
              { id: 1, kind: 'mcp', name: 'cua-driver', spec_json: '{"transport":"stdio","command":"/opt/botflow/bin/cua-driver","args":["--mcp"],"enabled":true}' },
              { id: 2, kind: 'mcp', name: 'cua-driver_a3df968b', spec_json: '{"transport":"stdio","command":"/opt/botflow/bin/cua-driver","args":["--mcp"],"enabled":true}' },
            ],
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const impRes = await importMcpEntriesToC(
      [
        { id: 'i1', name: 'cua-driver-alias', command: '/opt/botflow/bin/cua-driver', args: ['--mcp'], transport: 'stdio', projId: 'all', scope: 'all', enabled: true, source: 'local' },
        { id: 'i2', name: 'unique-http', command: 'http://127.0.0.1:8081/mcp', url: 'http://127.0.0.1:8081/mcp', transport: 'http', projId: 'all', scope: 'all', enabled: true, source: 'local' },
        { id: 'i3', name: 'unique-http-2', command: 'http://127.0.0.1:8081/mcp/', url: 'http://127.0.0.1:8081/mcp/', transport: 'http', projId: 'all', scope: 'all', enabled: true, source: 'local' },
      ],
      existing,
    );
    expect(impRes.addedItems.map((m) => m.name)).toEqual(['unique-http']);
    expect(impRes.skippedNames).toEqual(['cua-driver-alias', 'unique-http-2']);

    // 3. runHostAssetsScan reports exact added & skipped counts (1 added, 4 skipped)
    const addedLive: McpConnectionItem[] = [];
    const state = { ...createDefaultToolsState(), mcpList: [...existing] };
    const summary = await runHostAssetsScan({
      kind: 'mcp',
      targetDeviceId: '',
      silentEmpty: false,
      liveCore: true,
      toolsState: state,
      selectedProjId: 'all',
      selectedScope: 'all',
      onAddLiveMcp: (items) => addedLive.push(...items),
      onUpdateOfflineMcp: vi.fn(),
      onUpdateSkills: vi.fn(),
    });
    expect(addedLive.map((m) => m.name)).toEqual(['fresh-tool']);
    expect(summary).toContain('新增 MCP 1 项');
    expect(summary).toContain('跳过重名 4 项');

    // 4. mergeAssetsFromC collapses identical endpoint rows from core DB so duplicates never coexist
    const merged = await mergeAssetsFromC(createDefaultToolsState());
    expect(merged?.mcpList).toHaveLength(1);
  });
});

import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';

async function readChatPaneCssSource(): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync('src/components/chat/chat_pane.css', 'utf-8');
}
import { InteractionRegistry } from '../lib/interaction_registry';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { catalogStore, normalizeHarnessDiagItem } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { minuteClock } from '../bindings/minute_clock.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { normalizeDecision, tasksStore } from '../bindings/tasks.svelte';
import { normalizeTodoItem, todosStore } from '../bindings/todos.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import ChatHeaderBar from '../components/chat/ChatHeaderBar.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import InteractionHost from '../components/chat/InteractionHost.svelte';
import { ensureBuiltinInteractions } from '../components/chat/register_builtin_interactions';
import BotAvatar from '../components/common/BotAvatar.svelte';
import TitleBar from '../components/common/TitleBar.svelte';
import HomeCompactCard from '../shells/wide/home/HomeCompactCard.svelte';
import BotModal from '../components/modals/BotModal.svelte';
import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
import NotificationDrawer from '../shells/wide/sidebar/NotificationDrawer.svelte';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import BotDynamicTab from '../components/workbench/workbench/BotDynamicTab.svelte';
import { mockRpcTransport } from './test_harness';

function decodeParams(bytes: Uint8Array): Record<string, unknown> {
  if (!bytes || bytes.byteLength === 0) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(bytes)) as { params?: Record<string, unknown> };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

function makeProject(id = 1): ProjectItem {
  return {
    id,
    projUid: `proj-${id}`,
    name: `Proj-${id}`,
    description: '',
    workspacePath: '/tmp/proj',
    managerBotId: 10,
    archived: false,
    stages: [],
    homeModulesOrder: [],
  };
}

function makeBot(id: number, overrides: Partial<BotItem> = {}): BotItem {
  return {
    id,
    projId: 1,
    groupId: null,
    name: `Bot-${id}`,
    role: '研发',
    vendor: 'agy',
    model: 'gemini-4-neon-high',
    reasoningTier: 'high',
    permMode: 'default',
    isManager: false,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'dev-local',
    bindEpoch: 1,
    extraDirs: [],
    ...overrides,
  };
}

describe('W1 QA UI Rework Fixes (QA-W1-04/05/06/08/09/10/11)', () => {
  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    presenceStore.byBot = {};
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    tasksStore.tasks = [];
    tasksStore.decisions = [];
    tasksStore.pausedScopes = [];
    todosStore.items = [];
    catalogStore.harnessDiag = {};
    catalogStore.liveModelsByVendor = {};
    catalogStore.liveDefaultModelByVendor = {};
    catalogStore.modelsLiveByVendor = {};
    catalogStore.lastRefreshedAt = 0;
    draftsStore.clearAll();
    routerStore.activePane = 'chat';
    routerStore.notificationsOpen = false;
    routerStore.botModalMode = null;
    routerStore.botModalTargetId = null;
    for (const key of Object.keys(streamStore.byConv)) {
      streamStore.clearConv(Number(key));
    }
  });

  it('QA-W1-04 (BF-528): unpacks nested detail_json.payload_json for multi-select & single-select structured questions and submits compliant answer_json', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push({ method: req.method, params: decodeParams(req.bodyBytes) });
      return { ok: true, result: { ok: true } };
    });

    // Exact C core shape from bf__rpc_h_sec_interaction_request: detail_json wraps payload_json as nested JSON string
    const multiTodo = normalizeTodoItem({
      todo_id: 'td_nested_multi',
      proj_id: 1,
      conv_id: 701,
      bot_id: 11,
      kind: 'question',
      title: '',
      detail_json: JSON.stringify({
        display_mode: 'inline_card',
        reason: '请选择需要开启的功能',
        payload_json: JSON.stringify({
          question: '选择启用的多选能力',
          multi_select: true,
          allow_free_text: true,
          options: [
            { id: 'opt_voice', label: '语音分段', desc: '实时分段上屏', recommended: true },
            { id: 'opt_handoff', label: '无感换班', desc: '上下文零压缩交接' },
          ],
        }),
      }),
    })!;

    // Single-select with string array options and object payload_json inside detail_json
    const singleTodo = normalizeTodoItem({
      todo_id: 'td_nested_single',
      proj_id: 1,
      conv_id: 701,
      bot_id: 11,
      kind: 'question',
      title: '发布渠道确认',
      detail_json: {
        display_mode: 'inline_card',
        payload_json: {
          multi_select: false,
          allow_free_text: false,
          options: ['灰度发布', '全量发布'],
        },
      },
    })!;

    expect(multiTodo.title).toBe('选择启用的多选能力');
    expect(multiTodo.multiSelect).toBe(true);
    expect(multiTodo.structuredOptions).toHaveLength(2);
    expect(singleTodo.multiSelect).toBe(false);
    expect(singleTodo.allowFreeText).toBe(false);
    expect(singleTodo.structuredOptions?.map((o) => o.label)).toEqual(['灰度发布', '全量发布']);

    todosStore.items = [multiTodo, singleTodo];
    const reg = new InteractionRegistry();
    ensureBuiltinInteractions(reg);
    const view = render(InteractionHost, {
      projId: 1,
      convId: 701,
      botId: 11,
      registry: reg,
      onOpenWorkbenchTab: () => undefined,
    });

    const multiCard = screen.getByTestId('approval-card-td_nested_multi');
    const cbs = multiCard.querySelectorAll('input[type="checkbox"]');
    expect(cbs).toHaveLength(2);
    await fireEvent.click(cbs[0]!);
    await fireEvent.click(cbs[1]!);
    const noteEl = multiCard.querySelector('[data-testid="structured-free-text"]') as HTMLInputElement;
    await fireEvent.input(noteEl, { target: { value: '优先灰度' } });
    await fireEvent.click(multiCard.querySelector('[data-testid="structured-submit-btn"]')!);

    await waitFor(() => {
      const call = rpcCalls.find(
        (c) => c.method === 'sec.todo.answer' && c.params.todo_id === 'td_nested_multi',
      );
      expect(call).toBeDefined();
      expect(call?.params.action).toBe('allow_once');
      expect(JSON.parse(String(call?.params.answer_json ?? '{}'))).toEqual({
        selected_ids: ['opt_voice', 'opt_handoff'],
        free_text: '优先灰度',
        action: 'submit',
      });
    });

    const singleCard = screen.getByTestId('approval-card-td_nested_single');
    const radios = singleCard.querySelectorAll('input[type="radio"]');
    expect(radios).toHaveLength(2);
    expect(singleCard.querySelector('[data-testid="structured-free-text"]')).toBeNull();
    await fireEvent.click(radios[0]!);
    await fireEvent.click(singleCard.querySelector('[data-testid="structured-submit-btn"]')!);

    await waitFor(() => {
      const call = rpcCalls.find(
        (c) => c.method === 'sec.todo.answer' && c.params.todo_id === 'td_nested_single',
      );
      expect(call).toBeDefined();
      expect(call?.params.action).toBe('allow_once');
      expect(JSON.parse(String(call?.params.answer_json ?? '{}'))).toEqual({
        selected_ids: ['灰度发布'],
        free_text: '',
        action: 'submit',
      });
    });

    view.unmount();
  });

  it('QA-W1-05 (BF-528): prefers task_decision channel on twin dedupe with zero resurrection, drops decision_todo_open phantoms, and deduplicates badge counts', async () => {
    todosStore.init();
    tasksStore.init();

    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push({ method: req.method, params: decodeParams(req.bodyBytes) });
      return { ok: true, result: { ok: true } };
    });

    const twinDec = normalizeDecision({
      id: 801,
      proj_id: 1,
      conv_id: 702,
      bot_id: 12,
      decision_uid: 'dec_twin_801',
      m4_todo_id: 'td_twin_801',
      title: '是否合并本轮改动？',
      options_json: JSON.stringify([
        { id: 'merge', label: '立即合并', recommended: true },
        { id: 'hold', label: '暂缓' },
      ]),
      status: 'OPEN',
    });
    const twinTodo = normalizeTodoItem({
      todo_id: 'td_twin_801',
      proj_id: 1,
      conv_id: 702,
      bot_id: 12,
      kind: 'decision',
      scope_pattern: 'dec_twin_801',
      title: '是否合并本轮改动？',
      options_json: JSON.stringify({ decision_id: 801, decision_uid: 'dec_twin_801' }),
    })!;
    const normalTodo = normalizeTodoItem({
      todo_id: 'td_plain_1',
      proj_id: 1,
      conv_id: 702,
      bot_id: 12,
      kind: 'approval',
      title: '允许执行构建命令',
    })!;

    todosStore.items = [twinTodo, normalTodo];
    tasksStore.decisions = [twinDec];

    // Push minimal C core decision_todo_open stub on TOPIC_TODO (must NOT create a phantom "待处理请求")
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TODO,
      payload: { event: 'decision_todo_open', id: 801, proj_id: 1 },
    });
    expect(todosStore.items.some((t) => t.title === '待处理请求')).toBe(false);
    expect(todosStore.items).toHaveLength(2);

    // BF-582: TitleBar omits duplicate bell; BotSidebar & NotificationDrawer badge count MUST be strictly 2 (1 deduped decision + 1 plain approval), NOT 3 or 4
    const tb = render(TitleBar, { showWorkbenchToggle: false });
    const sb = render(BotSidebar);
    const dr = render(NotificationDrawer, { open: true });
    expect(screen.queryByTestId('titlebar-notif-badge')).toBeNull();
    expect(screen.getByTestId('sidebar-notif-btn').textContent?.trim()).toBe('2');
    expect(screen.getByTestId('notification-count').textContent?.trim()).toBe('2');
    expect(screen.queryByTestId('notification-item-td_twin_801')).toBeNull();
    expect(screen.getByTestId('notification-decision-801')).toBeTruthy();
    dr.unmount();
    sb.unmount();
    tb.unmount();

    // InteractionHost renders 1 / 2 stepper (td_plain_1 + decision-card-801) and suppresses M4 twin td_twin_801
    const reg = new InteractionRegistry();
    ensureBuiltinInteractions(reg);
    const host = render(InteractionHost, {
      projId: 1,
      convId: 702,
      botId: 12,
      registry: reg,
      onOpenWorkbenchTab: () => undefined,
    });
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('1 / 2');
    expect(screen.getByTestId('approval-card-td_plain_1')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('2 / 2');
    const decCard = screen.getByTestId('decision-card-801');
    expect(screen.queryByTestId('approval-card-td_twin_801')).toBeNull();

    // Submitting answers via task.decision.answer AND optimistically removes M4 twin -> ZERO resurrection!
    const radio = decCard.querySelector('input[type="radio"]') as HTMLInputElement;
    await fireEvent.click(radio);
    await fireEvent.click(decCard.querySelector('[data-testid="structured-submit-btn"]')!);

    await waitFor(() => {
      expect(
        rpcCalls.some((c) => c.method === 'task.decision.answer' && c.params.decision_id === 801),
      ).toBe(true);
    });
    await tick();
    expect(screen.queryByTestId('decision-card-801')).toBeNull();
    expect(screen.queryByTestId('approval-card-td_twin_801')).toBeNull();
    expect(todosStore.items.find((t) => t.id === 'td_twin_801')).toBeUndefined();
    host.unmount();
  });

  it('QA-W1-06 (BF-520): WAITING_USER strictly overrides recent completion timestamp ("已完成 · X分前") across sidebar, chat header, avatar & home card, and survives clearLocalBusy', async () => {
    const now = Date.now();
    minuteClock.tickNow(now);
    const proj = makeProject(1);
    const alpha = makeBot(21, { name: 'AgyAlpha', dmConvId: 710, isManager: true });
    workspaceStore.projects = [{ ...proj, managerBotId: 21 }];
    workspaceStore.bots = [alpha];
    catalogStore.harnessDiag = {
      agy: normalizeHarnessDiagItem({
        vendor: 'agy',
        status: 'ok',
        installed: true,
        logged_in: true,
        path: '/usr/local/bin/agy',
      }),
    };
    catalogStore.lastRefreshedAt = now;
    chatStore.conversations = [
      { id: 710, projId: 1, title: 'AgyAlpha', isGroup: false, dissolved: false, memberBotIds: [21] },
    ];
    // Alpha just completed a turn 1 minute ago
    chatStore.messagesByConv = {
      710: [
        {
          id: 9001,
          convId: 710,
          convSeq: 1,
          senderRole: 'assistant',
          senderBotId: 21,
          senderName: 'AgyAlpha',
          content: '上一轮任务已完成',
          status: 'SENT',
          createdAtMs: now - 70_000,
          finishedAtMs: now - 65_000,
        },
      ],
    };

    // Enter WAITING_USER (decision)
    presenceStore.ingestTopicBot({
      bot_id: 21,
      state: 7,
      state_name: 'WAITING_USER',
      wait_kind: 'decision',
      wait_ref_id: 'dec_alpha_1',
      can_stop: true,
      presence_seq: 15,
    });

    // Stale clearLocalBusy from previous turn finish MUST NOT clobber WAITING_USER back to IDLE!
    presenceStore.clearLocalBusy(21, 710);
    expect(presenceStore.get(21).state).toBe('WAITING_USER');

    // 1. SidebarProjectTree shows '待拍板' + waiting dot (NOT '已完成 · 1分前' / green idle)
    const tree = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: 710,
      searchQuery: '',
      onSelectBot: () => undefined,
      onSelectConv: () => undefined,
      onOpenProjectMenu: () => undefined,
      onOpenProjectQuickAdd: () => undefined,
      onOpenBotMenu: () => undefined,
      onOpenGroupConvMenu: () => undefined,
    });
    const row = screen.getByTestId('sidebar-bot-21');
    expect(row.textContent).toContain('待拍板');
    expect(row.textContent).not.toContain('已完成');
    expect(row.querySelector('[data-testid="bot-status-dot"]')?.getAttribute('data-status')).toBe('waiting');
    tree.unmount();

    // 2. ChatHeaderBar avatar dot shows 'waiting'
    const header = render(ChatHeaderBar, {
      projId: 1,
      convId: 710,
      project: proj,
      conv: chatStore.conversations[0]!,
      primaryBot: alpha,
      recentConvs: [],
      perspective: 'dialog',
      workbenchOpen: false,
      handoffSummary: true,
      botPaused: false,
      onChangePerspective: () => undefined,
      onSelectConv: () => undefined,
      onCreateDirect: () => undefined,
      onCreateGroup: () => undefined,
      onToggleWorkbench: () => undefined,
      onOpenWorkbenchTab: () => undefined,
      onToggleHandoff: () => undefined,
      onLoadFullHistory: () => undefined,
      onTogglePauseBot: () => undefined,
      onCopyTranscript: () => undefined,
      onClearDraft: () => undefined,
    });
    expect(
      header.container.querySelector('[data-testid="bot-status-dot"]')?.getAttribute('data-status'),
    ).toBe('waiting');
    header.unmount();

    // 3. BotAvatar even with base status='done' elevates to real WAITING_USER presence
    const av = render(BotAvatar, { botId: 21, name: 'AgyAlpha', vendor: 'agy', status: 'done', showStatus: true });
    expect(av.container.querySelector('[data-testid="bot-status-dot"]')?.getAttribute('data-status')).toBe('waiting');
    av.unmount();

    // 4. HomeCompactCard hides recent completion badge while in WAITING_USER
    const hc = render(HomeCompactCard, {
      proj,
      leadBot: alpha,
      subBots: [],
      onOpenBotConv: () => undefined,
    });
    expect(screen.queryByTestId('home-compact-completed-21')).toBeNull();
    expect(hc.container.textContent).toContain('待确认');
    hc.unmount();
  });

  it('QA-W1-08 (BF-519 / EXP-03): opening NotificationDrawer pauses global type-to-focus and blurs underlying composer textarea so keystrokes never leak', async () => {
    routerStore.activePane = 'chat';
    workspaceStore.bots = [makeBot(31)];

    const comp = render(ComposerBar, { convId: 720, botId: 31 });
    const dr = render(NotificationDrawer);
    const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;

    // Focus composer first, then open NotificationDrawer via routerStore
    textarea.focus();
    expect(document.activeElement).toBe(textarea);

    routerStore.notificationsOpen = true;
    await tick();
    await waitFor(() => {
      expect(screen.getByTestId('notification-drawer')).toBeTruthy();
      expect(document.activeElement).not.toBe(textarea);
    });

    // Typing 'Z' while drawer is open MUST NOT hijack focus or write into composer
    await fireEvent.keyDown(window, { key: 'Z' });
    await tick();
    expect(draftsStore.get(720).text).toBe('');
    expect(document.activeElement).not.toBe(textarea);

    // Close drawer -> typing works again
    routerStore.notificationsOpen = false;
    await tick();
    textarea.blur();
    await fireEvent.keyDown(window, { key: 'k' });
    await tick();
    expect(draftsStore.get(720).text).toBe('k');

    dr.unmount();
    comp.unmount();
  });

  it('QA-W1-09 (BF-519): BotModal reactively refreshes and unlocks models after cold-start catalog.list transitions from empty to models_live=true', async () => {
    let probeReady = false;
    let catalogListCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'catalog.list') {
        catalogListCalls += 1;
        if (!probeReady) {
          return {
            ok: true,
            result: {
              vendors: [{ id: 'agy', label: 'Antigravity', default_model: '', models_live: false }],
              models: [],
            },
          };
        }
        return {
          ok: true,
          result: {
            vendors: [
              { id: 'agy', label: 'Antigravity', default_model: 'gemini-4-neon-high', models_live: true },
            ],
            models: [
              { vendor: 'agy', id: 'gemini-4-neon-high', display_name: 'Gemini 4 Neon (High)' },
              { vendor: 'agy', id: 'gemini-3-flash', display_name: 'Gemini 3 Flash' },
            ],
          },
        };
      }
      return { ok: true, result: { harnesses: [], vendors: [] } };
    });

    // Simulate cold-start refresh completing BEFORE backend CLI probe finishes (lastRefreshedAt > 0, liveModels empty)
    await catalogStore.refreshCatalog();
    expect(catalogStore.lastRefreshedAt).toBeGreaterThan(0);
    expect(catalogStore.hasLiveModels('agy')).toBe(false);

    // Backend probe completes asynchronously; user opens BotModal
    probeReady = true;
    routerStore.botModalMode = 'create';
    const modal = render(BotModal);

    await waitFor(() => {
      expect(catalogListCalls).toBeGreaterThanOrEqual(2);
      const modelSel = screen.getByTestId('bot-model-input') as HTMLSelectElement;
      expect(modelSel.disabled).toBe(false);
      expect(Array.from(modelSel.options).map((o) => o.value)).toEqual([
        'gemini-4-neon-high',
        'gemini-3-flash',
      ]);
      expect(modelSel.value).toBe('gemini-4-neon-high');
    });

    modal.unmount();
  });

  it('QA-W1-10 (BF-528) & QA-W1-11(1) (BF-518): dock CSS caps height with scroll, BotDynamicTab isolates current bot pending items, and ComposerBar placeholder resets immediately on stop/IDLE', async () => {
    // 1. chat-pane.css caps .bf-cards height with scroll and prevents child collapse
    const chatPaneCss = await readChatPaneCssSource();
    expect(chatPaneCss).toMatch(/\.bf-cards\s*\{[^}]*max-height:\s*min\([^)]+\)/);
    expect(chatPaneCss).toMatch(/\.bf-cards\s*\{[^}]*overflow-y:\s*auto/);
    expect(chatPaneCss).toMatch(/\.bf-cards\s*>\s*\*\s*\{[^}]*flex-shrink:\s*0/);

    // 2. Right-hand BotDynamicTab "待你确认" strictly shows ONLY current selected botId (deduped)
    const alpha = makeBot(41, { name: 'AgyAlpha', dmConvId: 731 });
    const beta = makeBot(42, { name: 'AgyBeta', dmConvId: 732 });
    workspaceStore.bots = [alpha, beta];
    chatStore.conversations = [
      { id: 731, projId: 1, title: 'AgyAlpha', isGroup: false, dissolved: false, memberBotIds: [41] },
      { id: 732, projId: 1, title: 'AgyBeta', isGroup: false, dissolved: false, memberBotIds: [42] },
    ];
    todosStore.items = [
      normalizeTodoItem({
        todo_id: 'td_alpha_1',
        proj_id: 1,
        conv_id: 731,
        bot_id: 41,
        kind: 'approval',
        title: 'Alpha 专属审批',
      })!,
      normalizeTodoItem({
        todo_id: 'td_beta_1',
        proj_id: 1,
        conv_id: 0,
        bot_id: 42,
        kind: 'approval',
        title: 'Beta后台任务待确认',
      })!,
    ];
    tasksStore.decisions = [
      normalizeDecision({
        id: 902,
        proj_id: 1,
        conv_id: 0,
        bot_id: 42,
        decision_uid: 'dec_beta_902',
        title: 'Beta 专属拍板',
        options: ['A', 'B'],
        status: 'OPEN',
      }),
    ];

    const dynAlpha = render(BotDynamicTab, { projId: 1, bot: alpha });
    const confirmSec = screen.getByTestId('bot-pending-confirm-section');
    expect(confirmSec.textContent).toContain('Alpha 专属审批');
    expect(confirmSec.textContent).toContain('待你确认 (1)');
    expect(confirmSec.textContent).not.toContain('Beta后台任务待确认');
    expect(confirmSec.textContent).not.toContain('Beta 专属拍板');
    dynAlpha.unmount();

    // 3. ComposerBar placeholder resets immediately when clicking Stop (cancelling) or returning to IDLE / WAITING_USER
    const convId = 740;
    workspaceStore.bots = [makeBot(51, { vendor: 'agy' })];
    presenceStore.ingestTopicBot({
      bot_id: 51,
      state: 3,
      state_name: 'STREAMING',
      conv_id: convId,
      turn_id: 88,
      can_stop: true,
      presence_seq: 1,
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 88,
      bot_id: 51,
      kind: 'delta',
      delta: '正在输出中…',
    });

    const comp = render(ComposerBar, { convId, botId: 51 });
    const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    expect(textarea.placeholder).toContain('Enter 立即插队介入');

    // Mark cancelling (Stop clicked) -> placeholder resets immediately!
    streamStore.markCancelling(convId);
    presenceStore.ingestTopicBot({
      bot_id: 51,
      state: 4,
      state_name: 'CANCELLING',
      conv_id: convId,
      turn_id: 88,
      can_stop: false,
      presence_seq: 2,
    });
    await tick();
    expect(textarea.placeholder).toBe('输入消息，Enter 发送，Shift+Enter 换行…');

    // Return to IDLE -> remains default placeholder even if streamState still briefly lingers
    presenceStore.ingestTopicBot({
      bot_id: 51,
      state: 0,
      state_name: 'IDLE',
      can_stop: false,
      presence_seq: 3,
    });
    await tick();
    expect(textarea.placeholder).toBe('输入消息，Enter 发送，Shift+Enter 换行…');

    // WAITING_USER with can_stop=true also must NOT show mid-turn steer placeholder
    presenceStore.ingestTopicBot({
      bot_id: 51,
      state: 7,
      state_name: 'WAITING_USER',
      wait_kind: 'decision',
      can_stop: true,
      presence_seq: 4,
    });
    await tick();
    expect(textarea.placeholder).toBe('输入消息，Enter 发送，Shift+Enter 换行…');

    comp.unmount();
  });
});

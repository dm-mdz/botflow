import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { VendorId } from '@botflow/core/protocol';
import {
  InteractionRegistry,
  type InteractionReceipt,
  type InteractionRequest,
} from '../lib/interaction_registry';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import {
  catalogStore,
  normalizeHarnessDiagItem,
  type HarnessDiagItem,
} from '../bindings/catalog.svelte';
import { routerStore, type WorkbenchTab } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { normalizeTodoItem, todosStore } from '../bindings/todos.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import ChatHeaderBar from '../components/chat/ChatHeaderBar.svelte';
import ComposerTelemetryPill from '../components/chat/ComposerTelemetryPill.svelte';
import InteractionHost from '../components/chat/InteractionHost.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';
import UnknownInteractionCard from '../components/chat/cards/UnknownInteractionCard.svelte';
import { ensureBuiltinInteractions } from '../components/chat/register_builtin_interactions';
import {
  buildStyleBBlocks,
  resolveActiveStepSummary,
  resolveHeaderIconName,
} from '../components/chat/turn_process_model';
import QuotaPopover from '../shells/wide/sidebar/QuotaPopover.svelte';
import {
  clearQuotaSwrCache,
  formatShortQuotaPoolLabel,
  shouldShowQuotaChannel,
} from '../lib/quota_fetch_helper';
import { mockRpcTransport } from './test_harness';

async function readUiFile(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

function decodeParams(bytes: Uint8Array): Record<string, unknown> {
  try {
    const raw = new TextDecoder().decode(bytes);
    const parsed = (raw ? JSON.parse(raw) : {}) as Record<string, unknown>;
    if (parsed && typeof parsed.params === 'object' && parsed.params !== null) {
      return parsed.params as Record<string, unknown>;
    }
    return parsed && typeof parsed === 'object' ? parsed : {};
  } catch {
    return {};
  }
}

function makeDiag(
  vendor: VendorId,
  status: 'ok' | 'unauthenticated' | 'missing',
): HarnessDiagItem {
  return normalizeHarnessDiagItem({
    vendor,
    cli: vendor,
    path: status === 'missing' ? '' : `/usr/local/bin/${vendor}`,
    status,
    logged_in: status === 'ok',
    installed: status !== 'missing',
  });
}

function makeBot(id: number, name: string, vendor: VendorId = 'agy'): BotItem {
  return {
    id,
    projId: 1,
    groupId: null,
    name,
    role: '开发',
    vendor,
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
  };
}

afterEach(() => {
  vi.useRealTimers();
  todosStore.items = [];
  tasksStore.decisions = [];
  workspaceStore.bots = [];
  acctUsageStore.providers = [];
  acctUsageStore.quotaByProvider = {};
  catalogStore.harnessDiag = {};
  routerStore.secureStoreTodoId = null;
  routerStore.workbenchTab = 'dynamic';
  clearQuotaSwrCache();
});

describe('BF-393 / BF-395 / BF-396 / BF-402 Desktop UI Polish & InteractionRegistry', () => {
  it('BF-393: 44px single-row ChatHeaderBar, Antigravity white 20px user pill, frameless AI + bottom SVG actions', async () => {
    const tokensCss = await readUiFile('src/styles/tokens.css');
    expect(tokensCss).toContain('--color-user-bubble: #ffffff;');
    expect(tokensCss).toContain('--color-user-bubble: #232730;');

    const headerCss = await readUiFile('src/components/chat/chat_header_bar.css');
    expect(headerCss).toContain('height: 44px;');

    const bot = makeBot(11, '开发助手');
    workspaceStore.bots = [bot];
    const noop = () => undefined;
    const hdr = render(ChatHeaderBar, {
      projId: 1,
      convId: 10,
      project: null,
      conv: {
        id: 10,
        projId: 1,
        title: '桌面端优化会话',
        isGroup: false,
        dissolved: false,
        unreadCount: 0,
        memberBotIds: [11],
      },
      primaryBot: bot,
      recentConvs: [],
      perspective: 'dialog',
      workbenchOpen: false,
      handoffSummary: false,
      botPaused: false,
      onChangePerspective: noop,
      onSelectConv: noop,
      onCreateDirect: noop,
      onCreateGroup: noop,
      onToggleWorkbench: noop,
      onToggleSearch: noop,
      onOpenWorkbenchTab: noop,
      onToggleHandoff: noop,
      onLoadFullHistory: noop,
      onTogglePauseBot: noop,
      onCopyTranscript: noop,
      onClearDraft: noop,
    });
    expect(screen.getByTestId('chat-header-title').textContent?.trim()).toBe('桌面端优化会话');
    expect(screen.getByTestId('chat-search-btn').querySelector('svg')).toBeTruthy();
    expect(screen.getByTestId('chat-more-btn').querySelector('svg')).toBeTruthy();
    // Single-row lightweight header removes duplicate top "生成中..." status pill
    expect(hdr.container.textContent).not.toContain('生成中');
    hdr.unmount();
    const aiMsg = render(MessageBubble, {
      msg: {
        key: 'ai-393',
        id: 393,
        convId: 10,
        convSeq: 2,
        senderRole: 'assistant',
        senderBotId: 11,
        senderName: '开发助手',
        content: '已完成桌面端对话流极简精修。',
        status: 'SENT',
        createdAtMs: Date.now(),
      },
    });
    const actions = screen.getByTestId('msg-quick-actions-393');
    expect(screen.getByTestId('msg-quick-copy-393').querySelector('svg')).toBeTruthy();
    expect(screen.getByTestId('msg-quick-reply-393').querySelector('svg')).toBeTruthy();
    expect(screen.getByTestId('msg-quick-regen-393').querySelector('svg')).toBeTruthy();
    expect(actions.textContent).toContain('复制');
    expect(actions.textContent).toContain('引用');
    expect(actions.textContent).toContain('重试');
    aiMsg.unmount();
  });

  it('BF-393: TurnProcessPanel preserves real-time server/engine stages in a single Codex frameless shimmer line & expands with 2px left rule', async () => {
    const procCss = await readUiFile('src/components/chat/turn_process_panel.css');
    expect(procCss).toContain('border-left: 2px solid');
    expect(procCss).toContain('bf-codex-shimmer');

    const activeBlocks = buildStyleBBlocks(
      undefined,
      '先检查布局和样式边界\n正在分析 window_win.ts',
      [{ id: 't1', title: 'read_file src/window_win.ts', status: 'running' }],
    );
    expect(
      resolveHeaderIconName({
        isStreaming: true,
        isPreOutputPhase: true,
        phase: 'connecting',
        blocks: [],
      }),
    ).toBe('network');
    expect(
      resolveHeaderIconName({
        isStreaming: true,
        isPreOutputPhase: false,
        phase: 'thinking',
        blocks: [],
      }),
    ).toBe('sparkles');
    expect(resolveActiveStepSummary(activeBlocks)).toBeTruthy();

    // Stage 1: server acknowledged
    const p1 = render(TurnProcessPanel, {
      status: 'streaming',
      phase: 'sending',
      hasContent: false,
    });
    const hd1 = screen.getByTestId('turn-process-toggle');
    expect(hd1.querySelector('.bf-proc-shimmer')).toBeTruthy();
    expect(hd1.textContent).toContain('主电脑');
    expect(hd1.querySelector('svg')).toBeTruthy();
    p1.unmount();

    // Stage 2: engine connecting
    const p2 = render(TurnProcessPanel, {
      status: 'streaming',
      phase: 'connecting',
      hasContent: false,
    });
    expect(screen.getByTestId('turn-process-toggle').textContent).toContain('正在连接引擎');
    p2.unmount();

    // Stage 3: thinking + live tool merged into ONE single shimmer line
    const p3 = render(TurnProcessPanel, {
      status: 'streaming',
      phase: 'thinking',
      reasoning: '先定位渲染管线，再检查窗口边距。',
      toolSteps: [{ id: 's1', title: '已检索 2 个文件', status: 'running' }],
      hasContent: false,
    });
    const hd3 = screen.getByTestId('turn-process-toggle');
    expect(hd3.querySelector('.bf-proc-shimmer')).toBeTruthy();
    expect(hd3.textContent).toContain('正在处理');
    expect(hd3.textContent).toContain('已检索 2 个文件');
    p3.unmount();

    // Done state collapses to "用时 Xs" and expands with reasoning + tool stream
    const p4 = render(TurnProcessPanel, {
      status: 'done',
      elapsedMs: 6200,
      reasoning: '根因已确认并验证通过。',
      toolSteps: [{ id: 's2', title: 'vitest run', status: 'completed' }],
    });
    const toggle = screen.getByTestId('turn-process-toggle');
    expect(toggle.textContent).toContain('用时 6s');
    await fireEvent.click(toggle);
    expect(screen.getByText('根因已确认并验证通过。')).toBeTruthy();
    expect(screen.getByText('vitest run')).toBeTruthy();
    p4.unmount();
  });

  it('BF-395: ComposerTelemetryPill renders 228px compact 3-row popover with 4-segment bar and Esc/click-outside dismiss', async () => {
    const pillCss = await readUiFile('src/components/chat/composer_telemetry_pill.css');
    expect(pillCss).toContain('width: 228px;');

    let compacted = false;
    streamStore.ingestTurnMetric({
      conv_id: 395,
      turn_id: 1,
      bot_id: 1,
      used_tokens: 24_000,
      context_window: 200_000,
      output_tps: 64.5,
      cache_hit_rate: 0.78,
      ttft_ms: 280,
      elapsed_ms: 3100,
    });

    const view = render(ComposerTelemetryPill, {
      convId: 395,
      vendor: 'claude',
      model: 'claude-sonnet-4-5',
      onCompact: () => {
        compacted = true;
      },
    });
    await fireEvent.click(screen.getByTestId('composer-telemetry-pill'));
    const pop = screen.getByTestId('composer-telemetry-popover');
    expect(pop.classList.contains('is-open')).toBe(true);
    expect(pop.textContent).toContain('上下文 12%');
    expect(pop.textContent).toContain('24K / 200K');
    expect(pop.querySelectorAll('.bf-seg-cell')).toHaveLength(4);
    expect(pop.textContent).toContain('64.5 tok/s');
    expect(pop.textContent).toContain('280 ms');
    expect(pop.textContent).toContain('3.1 s');
    expect(pop.textContent).toContain('78%');
    // No bulky close button in compact popover
    expect(pop.querySelector('[aria-label="关闭"]')).toBeNull();

    // Esc closes popover
    await fireEvent.keyDown(window, { key: 'Escape' });
    expect(pop.classList.contains('is-open')).toBe(false);

    // Reopen and trigger compact
    await fireEvent.click(screen.getByTestId('composer-telemetry-pill'));
    await fireEvent.click(screen.getByTestId('composer-compact-btn'));
    expect(compacted).toBe(true);
    expect(pop.classList.contains('is-open')).toBe(false);
    view.unmount();
  });

  it('BF-396 / BF-859: QuotaPopover uses 268px slim layout, hides idle zero-quota/zero-usage channels until active, renders 4-seg main & 2-seg compact dual pair bars', async () => {
    const qpCss = await readUiFile('src/shells/wide/sidebar/quota_popover.css');
    expect(qpCss).toContain('width: 268px;');

    // Pure helper unit assertions
    expect(shouldShowQuotaChannel(undefined, undefined)).toBe(false);
    expect(
      shouldShowQuotaChannel(undefined, {
        todayTurns: 0,
        totalTurns: 0,
        todayTokens: 0,
        totalTokens: 0,
        todayCostUsd: 0,
        totalCostUsd: 0,
        cacheHitPct: null,
      }),
    ).toBe(false);
    expect(
      shouldShowQuotaChannel(undefined, {
        todayTurns: 2,
        totalTurns: 2,
        todayTokens: 1500,
        totalTokens: 1500,
        todayCostUsd: 0.01,
        totalCostUsd: 0.01,
        cacheHitPct: 75,
      }),
    ).toBe(true);
    expect(formatShortQuotaPoolLabel('Claude · GPT')).toBe('Claude/GPT');

    catalogStore.harnessDiag = {
      agy: makeDiag('agy', 'ok'),
      claude: makeDiag('claude', 'ok'),
    };
    acctUsageStore.quotaByProvider = {
      1: {
        providerId: 1,
        vendor: 'agy',
        updatedAtMs: Date.now(),
        buckets: [
          { bucket: 'Gemini · 7d', used: 69, limit: 100 },
          { bucket: 'Gemini · 5h', used: 31, limit: 100 },
          { bucket: 'Claude · GPT · 7d', used: 10, limit: 100 },
          { bucket: 'Claude · GPT · 5h', used: 5, limit: 100 },
        ],
      },
    };

    let claudeHasUsage = false;
    mockRpcTransport(async (req) => {
      const body = decodeParams(req.bodyBytes);
      if (req.method === 'acct.usage.query') {
        const now = Date.now();
        return {
          ok: true,
          result: {
            turns: claudeHasUsage
              ? [
                  { vendor: 'agy', input_tokens: 428_000, output_tokens: 12_000, cost_usd: 0, ts_ms: now },
                  { vendor: 'claude', input_tokens: 12_000, output_tokens: 2_000, cost_usd: 0.05, ts_ms: now },
                ]
              : [{ vendor: 'agy', input_tokens: 428_000, output_tokens: 12_000, cost_usd: 0, ts_ms: now }],
          },
        };
      }
      if (req.method === 'acct.quota.probe' || req.method === 'acct.quota.get') {
        const vendor = String(body.vendor ?? '');
        if (vendor === 'agy') {
          return {
            ok: true,
            result: {
              vendor: 'agy',
              valid: true,
              buckets: [
                { bucket: 'Gemini · 7d', used: 69, limit: 100 },
                { bucket: 'Gemini · 5h', used: 31, limit: 100 },
                { bucket: 'Claude · GPT · 7d', used: 10, limit: 100 },
                { bucket: 'Claude · GPT · 5h', used: 5, limit: 100 },
              ],
            },
          };
        }
        return { ok: true, result: { vendor, valid: false, buckets: [] } };
      }
      return { ok: true, result: {} };
    });

    const qp1 = render(QuotaPopover, { open: true, onClose: () => {} });
    await waitFor(() => {
      expect(qp1.container.textContent).toContain('Antigravity');
      expect(qp1.container.textContent).toContain('Gemini');
      expect(qp1.container.textContent).toContain('Claude/GPT');
    });
    // Zero-quota + zero-usage Claude Code channel is hidden by default
    expect(qp1.container.textContent).not.toContain('Claude Code');
    // Stripped redundant boilerplate
    expect(qp1.container.textContent).not.toContain('本机官方登录');
    expect(qp1.container.textContent).not.toContain('官方配额');
    expect(qp1.container.textContent).not.toContain('未登录通道已自动隐藏');
    // BF-859 (51163d05 1:1 restore): 4 segments for primary pool rows, 2 segments for compact .bf-qb-dual pair
    const allBars = qp1.container.querySelectorAll('[data-testid="segmented-bar"]');
    const segCounts = Array.from(allBars).map((el) => el.querySelectorAll('.bf-seg-cell').length);
    expect(allBars).toHaveLength(4);
    expect(segCounts).toContain(4);
    expect(segCounts).toContain(2);
    qp1.unmount();

    // Once Claude Code has usage (turns > 0), it automatically appears
    clearQuotaSwrCache();
    claudeHasUsage = true;
    const qp2 = render(QuotaPopover, { open: true, onClose: () => {} });
    await waitFor(() => {
      expect(qp2.container.textContent).toContain('Claude Code');
    });
    qp2.unmount();
  });

  it('BF-402: InteractionRegistry + InteractionHost handles all 6 built-in kinds, computer vs browser takeover, unknown fallback, and dynamic plugin registration', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push({ method: req.method, params: decodeParams(req.bodyBytes) });
      return { ok: true, result: { ok: true } };
    });

    const reg = new InteractionRegistry();
    ensureBuiltinInteractions(reg);
    expect(reg.listRegisteredKinds()).toEqual(
      expect.arrayContaining([
        'takeover',
        'secure_input',
        'acp_perm',
        'mcp_tool',
        'elicitation',
        'task_decision',
      ]),
    );
    expect(reg.canonicalizeKind('browser_takeover')).toBe('takeover');
    expect(reg.canonicalizeKind('cua_takeover')).toBe('takeover');
    expect(reg.canonicalizeKind('secure_store')).toBe('secure_input');

    // Feed real protocol todos (preserving rawKind for mcp_tool / elicitation / cua_takeover / unknown)
    const rawTodos = [
      { todo_id: 't-acp', proj_id: 1, conv_id: 20, kind: 'acp_perm', title: 'npm test', command: 'npm test' },
      { todo_id: 't-mcp', proj_id: 1, conv_id: 20, kind: 'mcp_tool', title: 'github.create_pr' },
      { todo_id: 't-eli', proj_id: 1, conv_id: 20, kind: 'elicitation', title: '确认部署环境' },
      {
        todo_id: 't-comp',
        proj_id: 1,
        conv_id: 20,
        kind: 'cua_takeover',
        title: '电脑操作验证',
        detail: '请在主电脑完成系统授权弹窗',
      },
      {
        todo_id: 't-sec',
        proj_id: 1,
        conv_id: 20,
        kind: 'secure_input',
        title: '录入生产密钥',
        vault_key: 'prod_api_key',
      },
      {
        todo_id: 't-future',
        proj_id: 1,
        conv_id: 20,
        kind: 'oauth_consent_v2',
        title: '第三方 OAuth 授权',
        detail: '未知未来协议类型应走通用兜底卡',
      },
    ];
    todosStore.items = rawTodos
      .map((r) => normalizeTodoItem(r))
      .filter((x): x is NonNullable<typeof x> => x !== null);
    tasksStore.decisions = [
      {
        id: 77,
        projId: 1,
        question: '选择发布渠道',
        options: ['Canary', 'Stable'],
        status: 'OPEN',
      },
    ];

    const openedTabs: WorkbenchTab[] = [];
    const view = render(InteractionHost, {
      projId: 1,
      convId: 20,
      registry: reg,
      onOpenWorkbenchTab: (tab: WorkbenchTab) => openedTabs.push(tab),
    });

    // BF-558: InteractionHost renders 1 card at a time with a 1 / N stepper when >= 2 items are pending.
    // Step through all 6 built-in kinds + unknown fallback via unified host.
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('1 / 7');
    expect(screen.getByTestId('approval-card-t-acp').getAttribute('data-interaction-kind')).toBe('acp_perm');

    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('2 / 7');
    expect(screen.getByTestId('approval-card-t-mcp').getAttribute('data-interaction-kind')).toBe('mcp_tool');
    expect(screen.getByTestId('approval-card-t-mcp').textContent).toContain('MCP 工具审批');

    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    expect(screen.getByTestId('approval-card-t-eli').getAttribute('data-interaction-kind')).toBe('elicitation');

    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    expect(screen.getByTestId('takeover-card-t-comp').getAttribute('data-surface')).toBe('desktop');

    // Takeover opens 'computer' workbench tab & submits hand_back receipt (auto-advances to next card)
    await fireEvent.click(screen.getByTestId('takeover-open-t-comp'));
    expect(openedTabs).toEqual(['computer']);
    await fireEvent.click(screen.getByTestId('takeover-done-t-comp'));
    await waitFor(() => {
      expect(
        rpcCalls.some(
          (c) =>
            c.method === 'sec.todo.answer' &&
            c.params.todo_id === 't-comp' &&
            c.params.action === 'hand_back',
        ),
      ).toBe(true);
    });

    // After t-comp is removed, stepper automatically shows t-sec at index 3 (4 / 6)
    await waitFor(() => {
      expect(screen.getByTestId('secure-store-card-t-sec')).toBeTruthy();
    });
    // Secure input opens SecureStoreModal via registry receipt handler
    await fireEvent.click(screen.getByTestId('secure-store-open-t-sec'));
    expect(routerStore.secureStoreTodoId).toBe('t-sec');

    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    expect(screen.getByTestId('decision-card-77')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    expect(screen.getByTestId('unknown-interaction-card-t-future').textContent).toContain('oauth_consent_v2');

    // Unknown fallback card submits safe deny receipt
    await fireEvent.click(screen.getByTestId('unknown-interaction-deny-t-future'));
    await waitFor(() => {
      expect(
        rpcCalls.some(
          (c) =>
            c.method === 'sec.todo.answer' &&
            c.params.todo_id === 't-future' &&
            c.params.action === 'deny',
        ),
      ).toBe(true);
    });

    // Dynamic plugin kind registration works at runtime with ZERO edits to InteractionHost
    const customReceipts: InteractionReceipt[] = [];
    const customReq: InteractionRequest = {
      id: 'plug-1',
      source: 'custom',
      kind: 'plugin_quota_boost',
      rawKind: 'plugin_quota_boost',
      projId: 1,
      convId: 20,
      title: '插件自定义确认',
      detail: '无需改动聊天主链路即可接入',
      createdAtMs: Date.now(),
    };
    reg.register({
      kind: 'plugin_quota_boost',
      label: '插件确认',
      surface: 'inline_card',
      component: UnknownInteractionCard,
      onReceipt: async (_req, receipt) => {
        customReceipts.push(receipt);
      },
    });
    await view.rerender({
      projId: 1,
      convId: 20,
      registry: reg,
      extraRequests: [customReq],
      onOpenWorkbenchTab: (tab: WorkbenchTab) => openedTabs.push(tab),
    });
    // Step to the newly added dynamic plugin request (order=50 -> last in 6-item stepper)
    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    await waitFor(() => {
      expect(
        screen.getByTestId('unknown-interaction-card-plug-1').getAttribute('data-interaction-kind'),
      ).toBe('plugin_quota_boost');
    });
    await fireEvent.click(screen.getByTestId('unknown-interaction-allow-plug-1'));
    expect(customReceipts).toHaveLength(1);
    expect(customReceipts[0]?.action).toBe('allow_once');
    view.unmount();
  });
});

import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { STREAM_HEARTBEAT_TIMEOUT_MS, streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import ComposerModelPopover from '../components/chat/ComposerModelPopover.svelte';
import type { ChatPaneSendPayload } from '../components/chat/bot_perspective';
import type { ComposerVendorCapability } from '../components/chat/composer_selection';
import HomeBotStrip from '../shells/wide/home/HomeBotStrip.svelte';
import HomeCompactCard from '../shells/wide/home/HomeCompactCard.svelte';
import HomeTaskBoard from '../shells/wide/home/HomeTaskBoard.svelte';
import { stripMarkdownToPlainText } from '../shells/wide/home/home_task_board_helpers';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import DeviceSquareCard from '../components/workbench/workbench/DeviceSquareCard.svelte';
import { mockRpcTransport } from './test_harness';

async function readUiTextFile(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

function makeBot(id: number, overrides: Partial<(typeof workspaceStore.bots)[number]> = {}) {
  return {
    id,
    projId: 1,
    groupId: null,
    name: `Bot-${id}`,
    role: '开发',
    vendor: 'claude' as const,
    model: 'claude-sonnet-4-5',
    reasoningTier: 'medium',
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

describe('BF-473 L3 UX Polish (6 real-device 140% zoom & state fixes)', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    prefsStore.setLang('zh-CN');
    draftsStore.clearAll();
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    tasksStore.tasks = [];
    tasksStore.decisions = [];
    catalogStore.hiddenModelKeys = [];
    catalogStore.harnessDiag = {};
    presenceStore.byBot = {};
    routerStore.settingsOpen = false;
    routerStore.settingsTab = 'prefs';
    for (const cid of [9101, 9102, 9103, 9104, 9105]) {
      streamStore.clearConv(cid);
      chatStore.messagesByConv = { ...chatStore.messagesByConv, [cid]: [] };
    }
    chatStore.conversations = [];
  });

  it('1. DeviceSquareCard avoids rigid 1:1 clipping under 140% zoom and renders clear vertical hierarchy', () => {
    const view = render(DeviceSquareCard, {
      node: {
        deviceId: 'dev-mini',
        name: 'primary-mac-01',
        osLabel: 'macos',
        platform: 'darwin',
        deviceType: 'desktop',
        deviceFormFactor: 'desktop',
        roleTier: 20,
        isPrimary: true,
        remoteControlAllowed: true,
        harnessCaps: {},
        online: true,
        isLocal: true,
        rttMs: 0,
        addrLan: '',
      },
      managed: true,
      isCurrent: true,
      onToggleManaged: () => {},
      onConnect: () => {},
    });
    const card = screen.getByTestId('device-square-card-dev-mini');
    expect(card.textContent).toContain('primary-mac-01');
    expect(card.textContent).toContain('macos');
    expect(card.textContent).toContain('在线');
    // BF-557: Local device omits the self-remote-control button; remote device renders it.
    expect(screen.queryByTestId('device-connect-btn-dev-mini')).toBeNull();
    view.unmount();

    const remoteView = render(DeviceSquareCard, {
      node: {
        deviceId: 'dev-remote-win',
        name: 'Win-Workstation',
        osLabel: 'windows',
        platform: 'win32',
        deviceType: 'desktop',
        deviceFormFactor: 'desktop',
        roleTier: 20,
        isPrimary: false,
        remoteControlAllowed: true,
        harnessCaps: {},
        online: true,
        isLocal: false,
        rttMs: 12,
        addrLan: '192.168.1.20',
      },
      managed: true,
      isCurrent: false,
      onToggleManaged: () => {},
      onConnect: () => {},
    });
    expect(screen.getByTestId('device-connect-btn-dev-remote-win').textContent).toContain(
      '远程控制连接',
    );
    const remoteCard = screen.getByTestId('device-square-card-dev-remote-win');
    expect(remoteCard.textContent).toContain('Win-Workstation');
    expect(remoteCard.textContent).toContain('windows');
    remoteView.unmount();
  });

  it('2. Home detailed busy card never shows fake 58%, TaskBoard strips raw Markdown, and compact card stretches full width', async () => {
    const botA = makeBot(601, { name: 'WorkerA' });
    const botB = makeBot(602, { name: 'WorkerB' });
    workspaceStore.bots = [botA, botB];
    catalogStore.harnessDiag = {
      claude: {
        vendor: 'claude',
        installed: true,
        ready: true,
        unauthenticated: false,
        loggedIn: true,
        enabled: true,
        status: 'ok',
        version: '1.0',
        binPath: '/bin/claude',
      },
    };

    // BotA: busy with 2 tool steps (1 done) and no formal task -> must show real step progress, NEVER 58%
    presenceStore.ingestTopicBot({ bot_id: 601, state: 'TOOL_CALLING', presence_seq: 10 });
    streamStore.ingestStreamDelta({
      conv_id: 9101,
      turn_id: 701,
      bot_id: 601,
      kind: 'tool_step',
      tool: { id: 't1', name: 'read_file', status: 'done', summary: '读文件' },
    });
    streamStore.ingestStreamDelta({
      conv_id: 9101,
      turn_id: 701,
      bot_id: 601,
      kind: 'tool_step',
      tool: { id: 't2', name: 'edit_file', status: 'running', summary: '改代码' },
    });

    // BotB: busy with 1/2 formal tasks done -> real denominator 1/2 · 50%
    presenceStore.ingestTopicBot({ bot_id: 602, state: 'STREAMING', presence_seq: 10 });
    tasksStore.tasks = [
      {
        id: 1,
        projId: 1,
        batchId: null,
        title: '## **修复** `HomeTaskBoard` 标题',
        description: '',
        status: 'IN_PROGRESS',
        assigneeBotId: 602,
        updatedAtMs: 1000,
      },
      {
        id: 2,
        projId: 1,
        batchId: null,
        title: '### __已完成项__ [文档](https://example.com)',
        description: '',
        status: 'DONE',
        assigneeBotId: 602,
        updatedAtMs: 2000,
      },
    ];

    const strip = render(HomeBotStrip, {
      projId: 1,
      projName: 'BotFlow',
      bots: [botA, botB],
      section: 'active',
      onOpenBotConv: () => {},
    });
    expect(strip.container.textContent).not.toContain('58%');
    expect(strip.container.textContent).not.toContain('68%');
    expect(screen.getByTestId('home-bot-work-progress-601').textContent).toBe('已完成 1 步');
    expect(screen.getByTestId('home-bot-work-progress-602').textContent).toBe('1/2 · 50%');
    expect(screen.getByTestId('home-bot-work-602').textContent).toContain('修复 HomeTaskBoard 标题');
    expect(screen.getByTestId('home-bot-work-602').textContent).not.toContain('##');
    strip.unmount();

    // Markdown sanitizer keeps snake_case identifiers intact while stripping headings/emphasis/code/links
    expect(stripMarkdownToPlainText('## **排查** `foo_bar_baz` 与 [链接](https://x.y)')).toBe(
      '排查 foo_bar_baz 与 链接',
    );

    const board = render(HomeTaskBoard, {
      projId: 1,
      onOpenBotConv: () => {},
    });
    const runCard = screen.getByTestId('htb-run-task:1');
    expect(runCard.textContent).toContain('修复 HomeTaskBoard 标题');
    expect(runCard.textContent).not.toContain('##');
    expect(runCard.textContent).not.toContain('**');
    expect(runCard.textContent).not.toContain('`');
    board.unmount();

    // Compact card strips Markdown and CSS enforces full width stretch inside <button>
    const compact = render(HomeCompactCard, {
      proj: {
        id: 1,
        projUid: 'proj-1',
        name: 'BotFlow',
        description: '### **描述**',
        workspacePath: '/tmp/bf',
        archived: false,
        managerBotId: 602,
        stages: [],
        homeModulesOrder: [],
      },
      leadBot: botB,
      subBots: [],
      onOpenBotConv: () => {},
    });
    expect(compact.container.textContent).toContain('修复 HomeTaskBoard 标题');
    expect(compact.container.textContent).not.toContain('##');
    compact.unmount();

    const homePaneCss = await readUiTextFile('src/shells/wide/home/home_pane.css');
    expect(homePaneCss).toContain('align-items: stretch;');
    expect(homePaneCss).toMatch(/\.bf-hc-prog-bar-row\s*\{[^}]*width:\s*100%;[^}]*align-self:\s*stretch;/s);
    expect(homePaneCss).toMatch(/\.bf-hc-foot\s*\{[^}]*width:\s*100%;[^}]*align-self:\s*stretch;/s);
  });

  it('3. SidebarProjectTree separates Bot name row from 主控/状态 badges so Manager is never squished to M...', () => {
    const proj = {
      id: 1,
      projUid: 'proj-1',
      name: 'BotFlow',
      description: '',
      workspacePath: '/tmp/bf',
      archived: false,
      managerBotId: 701,
      stages: [],
      homeModulesOrder: [],
    };
    const lead = makeBot(701, { name: 'Manager', isManager: true });
    const sub = makeBot(702, { name: '代码审计工程师' });
    workspaceStore.projects = [proj];
    workspaceStore.bots = [lead, sub];
    catalogStore.harnessDiag = {
      claude: {
        vendor: 'claude',
        installed: true,
        ready: true,
        unauthenticated: false,
        loggedIn: true,
        enabled: true,
        status: 'ok',
        version: '1.0',
        binPath: '/bin/claude',
      },
    };

    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: null,
      searchQuery: '',
      onSelectBot: () => {},
      onSelectConv: () => {},
      onOpenProjectMenu: () => {},
      onOpenProjectQuickAdd: () => {},
      onOpenBotMenu: () => {},
      onOpenGroupConvMenu: () => {},
    });

    const leadBtn = screen.getByTestId('sidebar-bot-701');
    const nameRow = leadBtn.querySelector('.bf-tree-bot-top');
    const metaRow = leadBtn.querySelector('.bf-tree-bot-meta');
    expect(nameRow?.textContent).toContain('Manager');
    expect(nameRow?.querySelector('.bf-role-tag')).toBeNull();
    expect(metaRow?.querySelector('.bf-role-tag')?.textContent).toBe('一级管理');
    expect(metaRow?.querySelector('.bf-bot-status')?.textContent).toBe('空闲');
    expect(leadBtn.querySelector('.bf-tree-avatar-slot')).toBeTruthy();
    expect(leadBtn.querySelector('[data-testid="bot-director-star"]')).toBeTruthy();
    view.unmount();
  });

  it('4. ComposerModelPopover filters out 0-model vendor groups and offers Settings button when all models are empty/hidden', async () => {
    const claudeCap: ComposerVendorCapability = {
      id: 'claude',
      label: 'Claude',
      shortLabel: 'Claude',
      reserved: false,
      exeAvailable: true,
      modelsLive: true,
      models: ['claude-sonnet-4-5'],
      modelLabels: { 'claude-sonnet-4-5': 'Claude Sonnet 4.5' },
      defaultModel: 'claude-sonnet-4-5',
      reasoningTiers: ['medium'],
      defaultTier: 'medium',
      permModes: [],
      defaultPermMode: 'default',
      supportsFast: false,
      capAudio: false,
    };
    const emptyDeepseekCap: ComposerVendorCapability = {
      id: 'deepseek',
      label: 'DeepSeek',
      shortLabel: 'DeepSeek',
      reserved: false,
      exeAvailable: true,
      modelsLive: false,
      models: [],
      modelLabels: {},
      defaultModel: '',
      reasoningTiers: [],
      defaultTier: '',
      permModes: [],
      defaultPermMode: 'default',
      supportsFast: false,
      capAudio: false,
    };

    // Mixed catalog: DeepSeek with 0 models must be filtered out completely
    const mixed = render(ComposerModelPopover, {
      open: true,
      catalog: [claudeCap, emptyDeepseekCap],
      currentVendor: claudeCap,
      selectedVendor: 'claude',
      selectedModel: 'claude-sonnet-4-5',
      selectedTier: 'medium',
      onPickModel: () => {},
    });
    expect(screen.getByTestId('composer-vendor-group-claude')).toBeTruthy();
    expect(screen.queryByTestId('composer-vendor-group-deepseek')).toBeNull();
    expect(mixed.container.textContent).not.toContain('0 个模型');
    mixed.unmount();

    // All-empty catalog: shows friendly empty state + Settings jump button
    const empty = render(ComposerModelPopover, {
      open: true,
      catalog: [emptyDeepseekCap],
      currentVendor: emptyDeepseekCap,
      selectedVendor: 'deepseek',
      selectedModel: '',
      selectedTier: '',
      onPickModel: () => {},
    });
    expect(screen.queryByTestId('composer-vendor-group-deepseek')).toBeNull();
    expect(screen.getByTestId('composer-model-all-hidden')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('composer-model-open-settings'));
    expect(routerStore.settingsOpen).toBe(true);
    expect(routerStore.settingsTab).toBe('accounts');
    empty.unmount();
  });

  it('5. Heartbeat timeout & presence IDLE clear stuck red stop button; quoting synthetic timeout card opens quote bar cleanly', async () => {
    vi.useFakeTimers();
    const convId = 9103;
    const botId = 801;
    workspaceStore.bots = [makeBot(botId, { name: 'Manager' })];
    chatStore.conversations = [
      {
        id: convId,
        projId: 1,
        title: 'Manager',
        isGroup: false,
        memberBotIds: [botId],
        pinned: false,
        dissolved: false,
      },
    ];

    // Start streaming + set presence busy
    presenceStore.ingestTopicBot({
      bot_id: botId,
      state: 'STREAMING',
      presence_seq: 1,
      active_conv_id: convId,
      active_turn_id: 901,
      can_stop: true,
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 901,
      bot_id: botId,
      kind: 'phase',
      phase: 'thinking',
    });

    const barView = render(ComposerBar, { convId, botId });
    expect(screen.getByTestId('composer-stop-btn')).toBeTruthy();

    // BF-869: 0 client 120s watchdog timer -> backend emits canonical terminal timeout snapshot which clears BOTH streamStore.active AND presenceStore.canStop!
    await vi.advanceTimersByTimeAsync(STREAM_HEARTBEAT_TIMEOUT_MS + 50);
    expect(streamStore.get(convId)?.active).toBe(true);
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 901,
      bot_id: botId,
      event: 'turn_snapshot',
      reason: 'terminal',
      phase: 'error',
      err_code: 'HEARTBEAT_TIMEOUT',
      err_msg: '响应超时',
    });
    await tick();
    expect(streamStore.get(convId)?.active).toBe(false);
    expect(streamStore.get(convId)?.errorCode).toBe('HEARTBEAT_TIMEOUT');
    expect(presenceStore.get(botId).canStop).toBe(false);
    expect(screen.queryByTestId('composer-stop-btn')).toBeNull();
    expect(screen.getByTestId('composer-send-btn')).toBeTruthy();

    // Second scenario: presence switches to IDLE (even with stale can_stop: true) -> clears lingering active stream
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 902,
      bot_id: botId,
      kind: 'delta',
      delta: '半截回复',
    });
    presenceStore.ingestTopicBot({
      bot_id: botId,
      state: 'STREAMING',
      presence_seq: 2,
      active_conv_id: convId,
      can_stop: true,
    });
    await tick();
    expect(screen.getByTestId('composer-stop-btn')).toBeTruthy();

    presenceStore.ingestTopicBot({
      bot_id: botId,
      state: 'IDLE',
      presence_seq: 3,
      can_stop: true,
    });
    await tick();
    expect(presenceStore.get(botId).canStop).toBe(false);
    expect(streamStore.get(convId)?.active).toBe(false);
    expect(screen.queryByTestId('composer-stop-btn')).toBeNull();
    barView.unmount();

    // Third scenario: quoting a synthetic timeout card (empty content, errorMessage present)
    vi.useRealTimers();
    const sentPayloads: Array<Record<string, unknown>> = [];
    streamStore.clearConv(convId);
    chatStore.messagesByConv = {
      ...chatStore.messagesByConv,
      [convId]: [
        {
          id: 0,
          convId,
          convSeq: 0,
          clientMsgId: 'turn-timeout-905',
          senderRole: 'assistant',
          senderBotId: botId,
          senderName: 'Manager',
          content: '',
          turnId: 905,
          queueState: 'FAILED',
          status: 'FAILED',
          msgStatus: 'error',
          errorCode: 'HEARTBEAT_TIMEOUT',
          errorMessage: '响应超时（120 秒未收到引擎心跳），已自动停止等待',
          createdAtMs: Date.now(),
        },
      ],
    };
    const pane = render(ChatPane, {
      projId: 1,
      convId,
      onSendMessage: async (payload: ChatPaneSendPayload) => {
        sentPayloads.push(payload as unknown as Record<string, unknown>);
      },
    });
    await tick();

    // Click 引用 on the synthetic timeout card (id = 0)
    await fireEvent.click(screen.getByTestId('msg-quick-reply-0'));
    const quoteBar = await screen.findByTestId('composer-quote-bar');
    expect(quoteBar.textContent).toContain('Manager');
    expect(quoteBar.textContent).toContain('响应超时（120 秒未收到引擎心跳）');

    // Sending a reply with synthetic quote embeds legacy quote text without negative replyToMsgId
    const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    await fireEvent.input(textarea, { target: { value: '请重试刚才这一步' } });
    await fireEvent.click(screen.getByTestId('composer-send-btn'));
    await waitFor(() => expect(sentPayloads).toHaveLength(1));
    expect(sentPayloads[0]?.replyToMsgId).toBeUndefined();
    expect(String(sentPayloads[0]?.text ?? '')).toContain('> Manager: 响应超时');
    expect(String(sentPayloads[0]?.text ?? '')).toContain('请重试刚才这一步');
    pane.unmount();
  });

  it('6. ChatPane quick-nav jump to top immediately shows circular scroll-to-bottom button without wheel scroll', async () => {
    const convId = 9104;
    const botId = 802;
    workspaceStore.bots = [makeBot(botId, { name: 'Helper' })];
    chatStore.conversations = [
      {
        id: convId,
        projId: 1,
        title: 'Helper',
        isGroup: false,
        memberBotIds: [botId],
        pinned: false,
        dissolved: false,
      },
    ];
    chatStore.messagesByConv = {
      ...chatStore.messagesByConv,
      [convId]: Array.from({ length: 12 }, (_, idx) => ({
        id: 1000 + idx,
        convId,
        convSeq: idx + 1,
        senderRole: idx % 2 === 0 ? ('user' as const) : ('assistant' as const),
        senderBotId: idx % 2 === 0 ? undefined : botId,
        senderName: idx % 2 === 0 ? '我' : 'Helper',
        content: `第 ${idx + 1} 条测试消息内容`,
        status: 'SENT' as const,
        createdAtMs: 1_700_000_000_000 + idx * 1000,
      })),
    };

    const view = render(ChatPane, { projId: 1, convId });
    await tick();

    const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
    expect(listEl).toBeTruthy();
    Object.defineProperty(listEl, 'scrollHeight', { configurable: true, value: 2400 });
    Object.defineProperty(listEl, 'clientHeight', { configurable: true, value: 500 });
    listEl.scrollTop = 1900;

    // Initially pinned at bottom -> scroll-to-bottom button hidden
    expect(screen.queryByTestId('chat-scroll-bottom-btn')).toBeNull();

    // Click first tick in left quick-nav rail -> jumps to top (index 0) and shows circular arrow immediately
    const rail = screen.getByTestId('chat-message-rail');
    const firstTick = rail.querySelectorAll('button')[0]!;
    await fireEvent.click(firstTick);
    await waitFor(() => {
      expect(screen.getByTestId('chat-scroll-bottom-btn')).toBeTruthy();
    });

    // Clicking circular scroll-to-bottom button returns to bottom and hides the arrow
    await fireEvent.click(screen.getByTestId('chat-scroll-bottom-btn'));
    await waitFor(() => {
      expect(screen.queryByTestId('chat-scroll-bottom-btn')).toBeNull();
    });
    view.unmount();
  });
});

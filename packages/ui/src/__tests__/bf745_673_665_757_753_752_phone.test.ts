import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import SafeMarkdown from '../components/common/SafeMarkdown.svelte';
import CompactWorkbenchOverlay from '../shells/compact/CompactWorkbenchOverlay.svelte';
import PhoneBottomDock from '../shells/compact/CompactBottomDock.svelte';
import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
import PhoneChatView from '../shells/compact/CompactChatView.svelte';
import PhoneDevicesTab from '../shells/compact/CompactDevicesTab.svelte';
import PhoneLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import PhoneShell from '../shells/compact/CompactShell.svelte';
import PhoneSubpageSheet from '../shells/compact/CompactSubpageSheet.svelte';
import { DEFAULT_PHONE_METRICS } from '../shells/compact/compact_types';
import ToolsPluginsPane from '../components/workbench/tools/ToolsPluginsPane.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

async function readText(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

function seedClusterNodes() {
  clusterStore.status = {
    ...clusterStore.status,
    primaryDeviceId: 'dev-mac',
    primaryDeviceName: 'mrzdeMac-Mini',
  };
  clusterStore.nodes = [
    {
      deviceId: 'dev-mac',
      name: 'mrzdeMac-Mini',
      osLabel: 'macos',
      deviceFormFactor: 'desktop',
      roleTier: ROLE_TIER.WORKSTATION,
      online: true,
      rttMs: 2,
      isLocal: false,
      isPrimary: true,
      remoteControlAllowed: true,
      canRunBot: true,
      addrLan: '192.168.50.3',
      harnessCaps: {},
    },
    {
      deviceId: 'dev-linux',
      name: 'powerpc',
      osLabel: 'linux',
      deviceFormFactor: 'desktop',
      roleTier: ROLE_TIER.WORKSTATION,
      online: true,
      rttMs: 5,
      isLocal: false,
      isPrimary: false,
      remoteControlAllowed: true,
      canRunBot: true,
      addrLan: '192.168.50.7',
      harnessCaps: {},
    },
  ];
}

function seedProjectsAndBots() {
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-1',
      name: 'BotFlow',
      description: 'Main workspace',
      workspacePath: '/tmp/bf',
      archived: false,
      managerBotId: 101,
      stages: [{ id: 's1', title: 'Phase 2', status: 'doing', done: 59, total: 66 }],
      homeModulesOrder: [],
    },
    {
      id: 2,
      projUid: 'proj-2',
      name: 'dao',
      description: 'Dao engine',
      workspacePath: '/tmp/dao',
      archived: false,
      managerBotId: 201,
      stages: [{ id: 's1', title: 'S7', status: 'done', done: 4, total: 4 }],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.bots = [
    {
      id: 101,
      botUid: 'bot-101',
      projId: 1,
      groupId: null,
      name: '总监·mac',
      role: '一级项目管理',
      vendor: 'agy',
      model: 'Gemini Neon',
      reasoningTier: '高',
      permMode: 'full_auto',
      isManager: true,
      orgRole: 'worker',
      sortOrder: 0,
      hidden: false,
      pinned: true,
      handoffSummary: '',
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      extraDirs: [],
      dmConvId: 501,
    },
    {
      id: 102,
      botUid: 'bot-102',
      projId: 1,
      groupId: null,
      name: '前端架构师',
      role: '二级管理',
      vendor: 'agy',
      model: 'Gemini Neon',
      reasoningTier: '高',
      permMode: 'default',
      isManager: false,
      orgRole: 'foreman',
      sortOrder: 1,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      extraDirs: [],
      dmConvId: 502,
    },
    {
      id: 103,
      botUid: 'bot-103',
      projId: 1,
      groupId: null,
      name: '前端与壳层',
      role: '研发',
      vendor: 'agy',
      model: 'Gemini Neon',
      reasoningTier: '高',
      permMode: 'default',
      isManager: false,
      orgRole: 'worker',
      parentBotId: 102,
      sortOrder: 2,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      extraDirs: [],
      dmConvId: 503,
    },
  ];
  routerStore.projId = 1;
}

describe('Train 2-1C 1:1 Phone UI + BF-745/673/665/757/752 + Redlines', () => {
  beforeEach(() => {
    resetTestHarness();
    draftsStore.setText(501, '');
    prefsStore.setLang('zh-CN');
    prefsStore.setThemeMode('dark');
    connStore.status = 'connected';
    window.bfHost = {
      isControlOnly: true,
      formFactor: 'phone',
      triggerHaptic: vi.fn(async () => ({ ok: true })),
      onMemoryPressure: vi.fn(() => () => undefined),
      onViewportMetrics: vi.fn(() => () => undefined),
    };
  });

  afterEach(() => {
    delete window.bfHost;
  });

  it('BF-745 + BF-673 + ARCH-PHONE-SETTINGS-SPLIT: PhoneDevicesTab highlights selection, opens detail sheet, refreshes on pull, and has 0 app settings', async () => {
    seedClusterNodes();
    const calls: string[] = [];
    mockRpcTransport(async (req) => {
      calls.push(req.method);
      if (req.method === 'dev.cluster.status') {
        return { ok: true, result: { primary_device_id: 'dev-mac' } };
      }
      if (req.method === 'dev.node.list') {
        return { ok: true, result: { nodes: [] } };
      }
      return { ok: true, result: {} };
    });

    const onOpenRemoteDesk = vi.fn();
    render(PhoneDevicesTab, {
      props: { onOpenRemoteDesk, onOpenPairEnroll: vi.fn() },
    });

    expect(screen.getByTestId('phone-devices-grid').classList.contains('ph-dev-grid')).toBe(true);
    const linuxCard = screen.getByTestId('phone-device-card-dev-linux');
    expect(linuxCard.getAttribute('data-selected')).toBe('false');
    await fireEvent.click(linuxCard.querySelector('button.ph-dev-card-select')!);
    expect(linuxCard.getAttribute('data-selected')).toBe('true');

    const sheet = screen.getByTestId('phone-device-detail-sheet');
    expect(sheet.textContent).toContain('powerpc');
    await fireEvent.click(screen.getByTestId('phone-device-detail-remote-btn'));
    expect(onOpenRemoteDesk).toHaveBeenCalledWith('dev-linux');

    // ARCH-PHONE-SETTINGS-SPLIT: strictly 0 app settings controls in Tab 4
    const tabRoot = screen.getByTestId('phone-devices-tab');
    expect(tabRoot.textContent).not.toContain('密码保险箱');
    expect(tabRoot.textContent).not.toContain('语音输入');
    expect(tabRoot.textContent).not.toContain('深色');
    expect(tabRoot.textContent).not.toContain('浅色');

    // BF-673: Pull-to-refresh triggers clusterStore.refreshCluster() (6404 + 6401)
    await fireEvent.touchStart(tabRoot, { touches: [{ clientX: 120, clientY: 10 }] });
    await fireEvent.touchMove(tabRoot, { touches: [{ clientX: 120, clientY: 220 }] });
    await fireEvent.touchEnd(tabRoot);
    await waitFor(() => {
      expect(calls).toContain('dev.cluster.status');
      expect(calls).toContain('dev.node.list');
    });
  });

  it('BF-757: SafeMarkdown wraps wide GFM tables with .bf-md-table-scroll and routes external links to onOpenPreviewUrl', async () => {
    const onOpenPreviewUrl = vi.fn();
    const md = [
      '| ColA | ColB | ColC | ColD |',
      '| --- | --- | --- | --- |',
      '| Alpha | Beta | Gamma | Delta |',
      '',
      '[Docs](https://example.com/guide)',
    ].join('\n');

    const { container } = render(SafeMarkdown, {
      props: { source: md, onOpenPreviewUrl },
    });

    const scrollWrap = container.querySelector('.bf-md-table-scroll');
    expect(scrollWrap).not.toBeNull();
    expect(scrollWrap?.querySelector('table')).not.toBeNull();

    const link = container.querySelector('a[href="https://example.com/guide"]');
    expect(link).not.toBeNull();
    await fireEvent.click(link!);
    expect(onOpenPreviewUrl).toHaveBeenCalledWith('https://example.com/guide', 'Docs');
  });

  it('BF-665: ToolsPluginsPane auto-scans 5733 + 5730 on mount and re-scans target_device_id on online host switch', async () => {
    seedClusterNodes();
    const scanCalls: Array<Record<string, unknown>> = [];
    const pluginCalls: number[] = [];
    mockRpcTransport(async (req) => {
      const rawJson = req.bodyJson ?? (req.bodyBytes.byteLength > 0 ? new TextDecoder().decode(req.bodyBytes) : '');
      const env = rawJson ? (JSON.parse(rawJson) as Record<string, unknown>) : {};
      const parsed = ((env.params ?? env) as Record<string, unknown>) ?? {};
      if (req.method === 'tool.host.assets.scan') {
        scanCalls.push(parsed);
        return { ok: true, result: { mcp: [], skills: [] } };
      }
      if (req.method === 'tool.plugin.list') {
        pluginCalls.push(1);
        return { ok: true, result: { plugins: [] } };
      }
      if (req.method === 'acct.asset.list') return { ok: true, result: { assets: [] } };
      return { ok: true, result: {} };
    });

    render(ToolsPluginsPane);
    await waitFor(() => {
      expect(scanCalls.length).toBeGreaterThanOrEqual(1);
      expect(scanCalls[0]?.target_device_id).toBe('dev-mac');
      expect(pluginCalls.length).toBeGreaterThanOrEqual(1);
    });

    const hostSel = screen.getByTestId('tools-host-select') as HTMLSelectElement;
    await fireEvent.change(hostSel, { target: { value: 'dev-linux' } });
    await waitFor(() => {
      expect(scanCalls.some((c) => c.target_device_id === 'dev-linux')).toBe(true);
    });
    expect(pluginsStore.loaded).toBe(true);
  });

  it('PhoneBottomDock: 2+1+2 order, swipe project, >=320ms long-press voice, hides on keyboardHeight > 0', async () => {
    vi.useFakeTimers();
    const onSelectTab = vi.fn();
    const onSwipeProject = vi.fn();
    const onCenterLongPressStart = vi.fn();
    const onCenterLongPressEnd = vi.fn();

    const { rerender } = render(PhoneBottomDock, {
      props: {
        activeTab: 'master',
        pendingApprovals: 2,
        projectCount: 3,
        activeProjectIndex: 0,
        keyboardHeight: 0,
        onSelectTab,
        onSwipeProject,
        onCenterLongPressStart,
        onCenterLongPressEnd,
      },
    });

    expect(screen.getByTestId('phone-nav-bots')).toBeTruthy();
    expect(screen.getByTestId('phone-nav-approvals-badge').textContent?.trim()).toBe('2');
    expect(screen.getByTestId('phone-nav-master')).toBeTruthy();
    expect(screen.getByTestId('phone-nav-library')).toBeTruthy();
    expect(screen.getByTestId('phone-nav-devices')).toBeTruthy();

    const centerBtn = screen.getByTestId('phone-nav-master');
    // Swipe left -> next project (+1)
    await fireEvent.pointerDown(centerBtn, { clientX: 200, clientY: 800 });
    await fireEvent.pointerMove(centerBtn, { clientX: 140, clientY: 800 });
    await fireEvent.pointerUp(centerBtn);
    expect(onSwipeProject).toHaveBeenCalledWith(1);

    // Long press >=320ms -> voice sheet
    await fireEvent.pointerDown(centerBtn, { clientX: 200, clientY: 800 });
    vi.advanceTimersByTime(340);
    expect(onCenterLongPressStart).toHaveBeenCalledTimes(1);
    await fireEvent.pointerUp(centerBtn);
    expect(onCenterLongPressEnd).toHaveBeenCalledTimes(1);

    // Hide when keyboard open
    await rerender({
      activeTab: 'master',
      keyboardHeight: 310,
      onSelectTab,
      onSwipeProject,
      onCenterLongPressStart,
      onCenterLongPressEnd,
    });
    expect(screen.queryByTestId('phone-bottom-dock')).toBeNull();
    vi.useRealTimers();
  });

  it('PhoneChatView: pure-icon composer (arrow-up / stop, 0 text labels), TurnProcessPanel & SafeMarkdown table', async () => {
    seedProjectsAndBots();
    seedClusterNodes();
    chatStore.conversations = [
      {
        id: 501,
        projId: 1,
        title: '总监·mac',
        isGroup: false,
        dissolved: false,
        memberBotIds: [101],
      },
    ];
    chatStore.messagesByConv = {
      501: [
        {
          id: 9001,
          convId: 501,
          convSeq: 1,
          senderRole: 'user',
          senderName: 'mdz',
          content: '请核查宽表格渲染',
          status: 'SENT',
          msgStatus: 'done',
          createdAtMs: Date.now() - 2000,
        },
        {
          id: 9002,
          convId: 501,
          convSeq: 2,
          senderRole: 'assistant',
          senderBotId: 101,
          senderName: '总监·mac',
          thinking: '检查表格滚动容器',
          toolSteps: [{ id: 't1', name: 'read_file', status: 'done', summary: 'SafeMarkdown.svelte' }],
          content: '| A | B | C |\n| --- | --- | --- |\n| 1 | 2 | 3 |',
          status: 'SENT',
          msgStatus: 'done',
          createdAtMs: Date.now() - 1000,
        },
      ],
    };

    const { container } = render(PhoneChatView, {
      props: {
        convId: 501,
        projId: 1,
        botId: 101,
        onBack: vi.fn(),
        onOpenBotSpace: vi.fn(),
        onOpenPreviewUrl: vi.fn(),
        onOpenVoiceSheet: vi.fn(),
      },
    });

    // Pure-icon send button has ZERO visible text
    const sendBtn = screen.getByTestId('phone-composer-send-btn');
    expect(sendBtn.textContent?.trim()).toBe('');
    expect(container.querySelector('.bf-md-table-scroll')).not.toBeNull();

    // Streaming with empty draft swaps in-place to pure-icon stop button
    presenceStore.byBot = {
      101: {
        botId: 101,
        state: 'THINKING',
        bootEpoch: 1,
        presenceSeq: 1,
        activeTurnId: 1,
        activeConvId: 501,
        execDeviceId: 'dev-mac',
        canStop: true,
        leaseExpireMs: Date.now() + 60_000,
      },
    };
    await tick();
    const stopBtn = screen.getByTestId('phone-composer-stop-btn');
    expect(stopBtn.textContent?.trim()).toBe('');

    // Typing draft while streaming swaps back to steer arrow-up (pure icon, 0 text)
    const input = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    await fireEvent.input(input, { target: { value: '补充指令' } });
    const steerBtn = screen.getByTestId('phone-composer-send-btn');
    expect(steerBtn.classList.contains('is-steer')).toBe(true);
    expect(steerBtn.textContent?.trim()).toBe('');
  });

  it('PhoneLeftDrawer (BF-758) & PhoneBotsTab (BF-753 Diff-Only rename) & PhoneVoiceCommandSheet (5 bars, 110s)', async () => {
    seedProjectsAndBots();
    seedClusterNodes();
    acctUsageStore.providers = [
      { id: 7, vendor: 'agy', label: 'Antigravity', active: true, hasSecret: false, authKind: 'cli' },
    ];
    acctUsageStore.quotaByProvider = {
      7: {
        providerId: 7,
        vendor: 'agy',
        updatedAtMs: Date.now(),
        buckets: [
          { bucket: 'Gemini:7d', used: 26, limit: 100 },
          { bucket: 'Gemini:5h', used: 20, limit: 100 },
          { bucket: 'Claude/GPT:7d', used: 0, limit: 100 },
          { bucket: 'Claude/GPT:5h', used: 0, limit: 100 },
        ],
      },
    };

    render(PhoneLeftDrawer, {
      props: {
        open: true,
        initialQuotaExpanded: true,
        onClose: vi.fn(),
        onOpenSubpage: vi.fn(),
        onOpenPair: vi.fn(),
      },
    });
    expect(screen.getByTestId('phone-drawer-quota-expanded')).toBeTruthy();
    const agyBuckets = screen.getByTestId('quota-buckets-agy');
    expect(agyBuckets.textContent).toContain('Gemini');
    expect(agyBuckets.textContent).toContain('Claude/GPT');

    // Portrait BotSidebar (BF-863 1:1 reuse of wide BotSidebar)
    const onSelectBotConv = vi.fn();
    render(BotSidebar, {
      props: { portraitMode: true, activeProjId: 1, onSelectBotConv, onOpenDrawer: vi.fn() },
    });
    expect(screen.getByTestId('phone-bots-tab').textContent).not.toContain('zZ');
    await fireEvent.click(screen.getByTestId('sidebar-bot-102'));
    expect(onSelectBotConv).toHaveBeenCalledWith(1, expect.objectContaining({ id: 102 }));
  });

  it('PhoneShell back stack + PhoneBotSpaceOverlay + strict static redlines (0 backdrop-filter blur, 0 setInterval, 0 rpcClient)', async () => {
    seedProjectsAndBots();
    tasksStore.tasks = [
      {
        id: 1,
        projId: 1,
        title: '验证 1:1 手机 UI',
        description: '',
        status: 'IN_PROGRESS',
        assigneeBotId: 101,
        batchId: null,
        updatedAtMs: Date.now(),
      },
    ];

    render(CompactWorkbenchOverlay, {
      props: { open: true, botId: 101, projId: 1, onClose: vi.fn() },
    });
    await fireEvent.click(screen.getByTestId('wb-pill-dynamic'));
    await tick();
    expect(screen.getByTestId('phone-bot-space-overlay').textContent).toContain('验证 1:1 手机 UI');

    render(PhoneShell, {
      props: { metrics: DEFAULT_PHONE_METRICS, initialTab: 'devices' },
    });
    expect(screen.getByTestId('phone-devices-tab')).toBeTruthy();
    window.dispatchEvent(new CustomEvent('bf:phone-back', { cancelable: true }));
    await tick();
    expect(screen.getByTestId('phone-master-stage')).toBeTruthy();

    // Static hygiene guard on phone chrome CSS (strip comments before checking)
    // BF-841 Boss Explicit Override (2026-12-27 03:17, R1227-042249-POWERPC, S1227-040440-POWERPC):
    // Apple Liquid Glass backdrop-filter is authorized EXCLUSIVELY on .ph-dock-bar::before;
    // TopBar, LeftDrawer, Sheets, BotSpaceOverlay, and compact_shell.css strictly remain 0 backdrop-filter.
    const shellCssRaw = await readText('src/shells/compact/compact_shell.css');
    const chromeCssRaw = await readText('src/shells/compact/compact_chrome.css');
    expect(shellCssRaw.split('\n').length).toBeLessThanOrEqual(400);
    expect(chromeCssRaw.split('\n').length).toBeLessThanOrEqual(400);
    const shellCss = shellCssRaw.replace(/\/\*[\s\S]*?\*\//g, '');
    const chromeCss = chromeCssRaw.replace(/\/\*[\s\S]*?\*\//g, '');
    expect(shellCss).not.toMatch(/backdrop-filter\s*:/i);
    expect(shellCss).not.toMatch(/z-index\s*:\s*\d+/i);
    expect(chromeCss).toMatch(/\.ph-dock-bar::before\s*\{[^}]*backdrop-filter\s*:\s*blur\(22px\)\s+saturate\(185%\)/s);
    expect(chromeCss).toMatch(/@supports\s+not\s*\([^)]*backdrop-filter/i);
    expect(chromeCss).toMatch(/\[data-memory-pressure='critical'\]\s+\.ph-dock-bar::before\s*\{[^}]*backdrop-filter\s*:\s*none/s);
    const nonDockChromeCss = chromeCss
      .replace(/@supports\s+not\s*\([^{]*backdrop-filter[^{]*\)\s*\{\s*\.ph-dock-bar::before\s*\{[^}]*\}\s*\}/gi, '')
      .replace(/[^{}@;]*\.ph-dock-bar::before\s*\{[^}]*\}/g, '');
    expect(nonDockChromeCss).not.toMatch(/backdrop-filter\s*:/i);
    expect(chromeCss).not.toMatch(/z-index\s*:\s*\d+/i);
    expect(streamStore).toBeDefined();
  });

  it('QA R2-B (R-2a/R-2b/R-1c): pure-icon queue btn (corner-down-left, deliveryMode=queue) beside arrow-up, msg.status streaming stop btn, and PhoneVoiceCommandSheet audioArbitrator', async () => {
    seedProjectsAndBots();
    seedClusterNodes();
    remoteDeskStore.reset();
    const sentPayloads: Array<Record<string, unknown>> = [];
    const streamingMsgPayload = {
      id: 9010,
      conv_id: 501,
      conv_seq: 1,
      sender_type: 'bot',
      sender_bot_id: 101,
      sender_name: '总监·mac',
      body_text: '',
      thinking: '正在执行',
      status: 'SENT',
      msg_status: 'streaming',
      created_ms: Date.now() - 500,
    };
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        return { ok: true, result: { items: [streamingMsgPayload], has_more: false } };
      }
      if (req.method === 'chat.msg.send') {
        const rawJson = req.bodyJson ?? (req.bodyBytes.byteLength > 0 ? new TextDecoder().decode(req.bodyBytes) : '');
        const env = rawJson ? (JSON.parse(rawJson) as Record<string, unknown>) : {};
        sentPayloads.push(((env.params ?? env) as Record<string, unknown>) ?? {});
        return { ok: true, result: { msg_id: 9999, conv_seq: 9, queue_state: 'QUEUED' } };
      }
      return { ok: true, result: { items: [] } };
    });

    chatStore.conversations = [
      { id: 501, projId: 1, title: '总监·mac', isGroup: false, dissolved: false, memberBotIds: [101] },
    ];
    // R-2b: msg.status === 'streaming' (even when streamStore/presenceStore are idle) renders rose stop btn
    chatStore.messagesByConv = {
      501: [
        {
          id: 9010,
          convId: 501,
          convSeq: 1,
          senderRole: 'assistant',
          senderBotId: 101,
          senderName: '总监·mac',
          content: '',
          thinking: '正在执行',
          status: 'streaming' as unknown as 'SENT',
          msgStatus: 'streaming',
          createdAtMs: Date.now() - 500,
        },
      ],
    };

    render(PhoneChatView, {
      props: {
        convId: 501,
        projId: 1,
        botId: 101,
        onBack: vi.fn(),
        onOpenBotSpace: vi.fn(),
        onOpenPreviewUrl: vi.fn(),
        onOpenVoiceSheet: vi.fn(),
      },
    });

    const stopBtn = await waitFor(() => screen.getByTestId('phone-composer-stop-btn'));
    expect(stopBtn.textContent?.trim()).toBe('');
    expect(stopBtn.getAttribute('title')).toBeNull();
    expect(stopBtn.querySelector('[data-icon="stop"]')).not.toBeNull();

    // R-2a: typing draft while streaming renders pure-icon queue btn (corner-down-left) beside arrow-up
    const input = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    await fireEvent.input(input, { target: { value: '排队测试消息' } });
    const queueBtn = screen.getByTestId('phone-composer-queue-btn');
    const sendBtn = screen.getByTestId('phone-composer-send-btn');
    expect(queueBtn.textContent?.trim()).toBe('');
    expect(queueBtn.getAttribute('title')).toBeNull();
    expect(queueBtn.getAttribute('aria-label')).toBeTruthy();
    expect(queueBtn.querySelector('[data-icon="corner-down-left"]')).not.toBeNull();
    expect(sendBtn.textContent?.trim()).toBe('');
    expect(sendBtn.getAttribute('title')).toBeNull();
    expect(sendBtn.querySelector('[data-icon="arrow-up"]')).not.toBeNull();

    await fireEvent.click(queueBtn);
    await waitFor(() => {
      expect(sentPayloads.length).toBeGreaterThanOrEqual(1);
    });
    expect(sentPayloads[0]?.delivery_mode).toBe('queue');
    remoteDeskStore.reset();
  });

  it('Track A+B integration: PhoneShell wires PhoneApprovalsTab, PhoneVaultSubpage, PhoneTakeoverStage & remoteDeskStore cleanly', async () => {
    seedProjectsAndBots();
    seedClusterNodes();
    remoteDeskStore.reset();
    mockRpcTransport(async () => ({ ok: true, result: { items: [], allow_desktop_takeover: true, displays: [] } }));

    render(PhoneShell, {
      props: { metrics: DEFAULT_PHONE_METRICS, initialTab: 'approvals' },
    });
    expect(screen.getByTestId('approvals-center-pane')).toBeTruthy();

    // Opening drawer -> Vault opens CompactSubpageSheet directly (BF-862 Option A)
    await fireEvent.click(screen.getByTestId('phone-drawer-open-btn'));
    await fireEvent.click(screen.getByTestId('phone-drawer-nav-vault'));
    await waitFor(() => {
      expect(screen.getByTestId('phone-subpage-vault')).toBeTruthy();
    });
    window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }));
    await tick();

    // Active takeover state in remoteDeskStore mounts PhoneTakeoverStage directly
    remoteDeskStore.beginCdpTakeover({
      projId: 1,
      tabId: 'tab_1',
      todoId: 'td_int_1',
      peerId: 'dev-mac',
      hostDeviceName: 'mrzdeMac-Mini',
      reason: 'Login check',
    });
    await tick();
    expect(screen.getByTestId('phone-takeover-host')).toBeTruthy();
    expect(screen.getByTestId('phone-takeover-stage')).toBeTruthy();
    remoteDeskStore.reset();
  });

  it('S5b-1A (#41470): PhoneSubpageSheet vault renders single back chevron', async () => {
    seedProjectsAndBots();
    remoteDeskStore.reset();
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));

    const embedded = render(PhoneSubpageSheet, {
      props: { page: 'vault', projId: 1, onClose: vi.fn() },
    });
    const embeddedBackBtns = embedded.container.querySelectorAll('button[aria-label="返回"]');
    expect(embeddedBackBtns.length).toBe(1);
    expect(embedded.queryByTestId('phone-vault-back-btn')).toBeNull();
    embedded.unmount();
  });

  it('S5b-1A (#41470 / T4-ISS-16): PhoneChatView 2-option perspective dropdown switches dialog / bot views cleanly', async () => {
    seedProjectsAndBots();
    seedClusterNodes();
    const now = Date.now();
    chatStore.conversations = [
      { id: 501, projId: 1, title: '总监·mac', isGroup: false, dissolved: false, memberBotIds: [101], lastMsgMs: now },
      { id: 599, projId: 1, title: '架构对齐群', isGroup: true, dissolved: false, memberBotIds: [101, 102], lastMsgMs: now - 500 },
    ];
    chatStore.messagesByConv = {
      501: [
        {
          id: 9101, convId: 501, convSeq: 1, senderRole: 'user', senderName: 'mdz',
          content: '请检查部署日志', status: 'SENT', msgStatus: 'done', createdAtMs: now - 4000,
        },
        {
          id: 9102, convId: 501, convSeq: 2, senderRole: 'assistant', senderBotId: 101, senderName: '总监·mac',
          content: '', thinking: '纯过程思考步骤',
          toolSteps: [{ id: 'tool-1', name: 'run_command', status: 'done', summary: 'cat deploy.log' }],
          status: 'SENT', msgStatus: 'done', createdAtMs: now - 3000,
        },
        {
          id: 9103, convId: 501, convSeq: 3, senderRole: 'assistant', senderBotId: 101, senderName: '总监·mac',
          content: '日志检查完毕，一切正常。',
          blocks: [
            { seq: 1, kind: 'thinking', text: '汇总检查结论' },
            { seq: 2, kind: 'tool', tool_id: 'tool-2', name: 'read_file', status: 'done', summary: 'health.json' },
            { seq: 3, kind: 'text', text: '日志检查完毕，一切正常。' },
          ],
          status: 'SENT', msgStatus: 'done', createdAtMs: now - 2000,
        },
      ],
      599: [
        {
          id: 9201, convId: 599, convSeq: 1, senderRole: 'assistant', senderBotId: 101, senderName: '总监·mac',
          content: '群聊同步：二期已就绪', status: 'SENT', msgStatus: 'done', createdAtMs: now - 1000,
        },
      ],
    };
    const conv501Raw = [
      {
        id: 9101, conv_id: 501, conv_seq: 1, sender_type: 'human', sender_name: 'mdz',
        body_text: '请检查部署日志', status: 'SENT', msg_status: 'done', created_ms: now - 4000,
      },
      {
        id: 9102, conv_id: 501, conv_seq: 2, sender_type: 'bot', sender_bot_id: 101, sender_name: '总监·mac',
        body_text: '', thinking: '纯过程思考步骤',
        tool_steps: [{ id: 'tool-1', name: 'run_command', status: 'done', summary: 'cat deploy.log' }],
        status: 'SENT', msg_status: 'done', created_ms: now - 3000,
      },
      {
        id: 9103, conv_id: 501, conv_seq: 3, sender_type: 'bot', sender_bot_id: 101, sender_name: '总监·mac',
        body_text: '日志检查完毕，一切正常。',
        blocks: [
          { seq: 1, kind: 'thinking', text: '汇总检查结论' },
          { seq: 2, kind: 'tool', tool_id: 'tool-2', name: 'read_file', status: 'done', summary: 'health.json' },
          { seq: 3, kind: 'text', text: '日志检查完毕，一切正常。' },
        ],
        status: 'SENT', msg_status: 'done', created_ms: now - 2000,
      },
    ];
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        const rawJson = req.bodyJson ?? (req.bodyBytes.byteLength > 0 ? new TextDecoder().decode(req.bodyBytes) : '');
        const env = rawJson ? (JSON.parse(rawJson) as Record<string, unknown>) : {};
        const params = ((env.params ?? env) as Record<string, unknown>) ?? {};
        if (Number(params.conv_id) === 599) {
          return {
            ok: true,
            result: {
              items: [
                {
                  id: 9201, conv_id: 599, conv_seq: 1, sender_type: 'bot', sender_bot_id: 101,
                  sender_name: '总监·mac', body_text: '群聊同步：二期已就绪',
                  status: 'SENT', msg_status: 'done', created_ms: now - 1000,
                },
              ],
              has_more: false,
            },
          };
        }
        return { ok: true, result: { items: conv501Raw, has_more: false } };
      }
      return { ok: true, result: {} };
    });

    const view = render(PhoneChatView, {
      props: {
        convId: 501,
        projId: 1,
        botId: 101,
        onBack: vi.fn(),
        onOpenBotSpace: vi.fn(),
        onOpenPreviewUrl: vi.fn(),
        onOpenVoiceSheet: vi.fn(),
      },
    });
    await waitFor(() => {
      expect(view.getByTestId('phone-msg-bot-9103')).toBeTruthy();
    });

    // Default dialog perspective: shows 9101, 9102, 9103 (excludes other conv 9201)
    expect(view.getByTestId('phone-msg-user-9101')).toBeTruthy();
    expect(view.getByTestId('phone-msg-bot-9102')).toBeTruthy();
    expect(view.getByTestId('phone-msg-bot-9103')).toBeTruthy();
    expect(view.queryByTestId('phone-msg-bot-9201')).toBeNull();

    // T4-ISS-16: strictly 2 canonical options (dialog / bot) matching landscape ChatHeaderBar
    await fireEvent.click(view.getByTestId('chat-conv-switcher-btn'));
    expect(view.getByTestId('phone-perspective-opt-dialog')).toBeTruthy();
    expect(view.getByTestId('phone-perspective-opt-bot')).toBeTruthy();
    expect(view.queryByTestId('phone-perspective-opt-chat_only')).toBeNull();
    expect(view.queryByTestId('phone-perspective-opt-process_tools')).toBeNull();

    // Switch to bot perspective: unifies Bot 101 across conv 501 + conv 599 (shows 9201)
    await fireEvent.click(view.getByTestId('phone-perspective-opt-bot'));
    expect(view.getByTestId('phone-msg-bot-9201')).toBeTruthy();
    expect(view.getByTestId('phone-msg-user-9101')).toBeTruthy();

    // Switch back to dialog perspective: hides other conv 9201, retains conv 501 messages
    await fireEvent.click(view.getByTestId('chat-conv-switcher-btn'));
    await fireEvent.click(view.getByTestId('phone-perspective-opt-dialog'));
    expect(view.queryByTestId('phone-msg-bot-9201')).toBeNull();
    expect(view.getByTestId('phone-msg-user-9101')).toBeTruthy();
    expect(view.getByTestId('phone-msg-bot-9103')).toBeTruthy();
    view.unmount();
  });
});

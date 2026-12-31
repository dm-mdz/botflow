// @vitest-environment jsdom
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import type { RpcTransportRequest } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import { DEFAULT_PHONE_METRICS } from '../shells/compact/compact_types';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const decoder = new TextDecoder();
function decodeRpcParams(req: RpcTransportRequest): Record<string, unknown> {
  try {
    const parsed = JSON.parse(decoder.decode(req.bodyBytes)) as { params?: Record<string, unknown> };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

function seedBaseState(): void {
  resetTestHarness();
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-1',
      name: 'BotFlow_C',
      description: 'BF-812..815 test',
      workspacePath: '/tmp/bf',
      archived: false,
      managerBotId: 101,
      stages: [],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.bots = [
    {
      id: 101,
      botUid: 'bot-101',
      projId: 1,
      groupId: 10,
      name: '总监·mac',
      role: 'director',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      reasoningTier: 'high',
      permMode: 'default',
      isManager: true,
      orgRole: 'worker',
      hidden: false,
      pinned: false,
      sortOrder: 0,
      bindEpoch: 1,
      handoffSummary: '',
      extraDirs: [],
      dmConvId: 501,
      execDeviceId: 'dev_mac_1',
    },
    {
      id: 102,
      botUid: 'bot-102',
      projId: 1,
      groupId: 10,
      name: '对话研发',
      role: 'worker',
      parentBotId: 101,
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      reasoningTier: 'high',
      permMode: 'default',
      isManager: false,
      orgRole: 'worker',
      hidden: false,
      pinned: false,
      sortOrder: 1,
      bindEpoch: 1,
      handoffSummary: '',
      extraDirs: [],
      dmConvId: 502,
      execDeviceId: 'dev_mac_1',
    },
  ];
  chatStore.conversations = [
    {
      id: 501,
      projId: 1,
      title: '总监·mac',
      kind: 'dm_human',
      isGroup: false,
      memberBotIds: [101],
      unreadCount: 0,
      lastSeq: 3,
      dissolved: false,
    },
  ];
  routerStore.projId = 1;
  routerStore.convId = 0;
  routerStore.activePane = 'home';
  routerStore.settingsOpen = false;
  routerStore.botModalMode = null;
  routerStore.botModalTargetId = null;
}

describe('T4-R2-S3c BF-812 / BF-813 / BF-814 / BF-815 Compact Takeover, Queue/Steer Parity & Canonical Modals', () => {
  beforeEach(() => {
    cleanup();
    draftsStore.clear(501);
    streamStore.clearConv(501);
    remoteDeskStore.reset();
    seedBaseState();
  });

  afterEach(() => {
    cleanup();
    draftsStore.clear(501);
    streamStore.clearConv(501);
    remoteDeskStore.reset();
    routerStore.settingsOpen = false;
    routerStore.botModalMode = null;
    routerStore.botModalTargetId = null;
  });

  it('BF-813: Mobile portrait composer matches Desktop queue/steer delivery & pins queued strip inside composer with Promote + Withdraw', async () => {
    const rpcCalls: Array<{ method: string; body: Record<string, unknown> }> = [];
    mockRpcTransport(async (req: RpcTransportRequest) => {
      const body = decodeRpcParams(req);
      rpcCalls.push({ method: req.method, body });
      if (req.method === 'chat.msg.history') return { ok: true, result: { items: [], has_more: false } };
      if (req.method === 'chat.msg.send') return { ok: true, result: { msg_id: 9101, conv_seq: 10, status: 'QUEUED' } };
      return { ok: true, result: { ok: true } };
    });

    // Simulate active streaming turn + 1 queued message
    streamStore.beginOptimisticSend(501, { botId: 101 });
    chatStore.messagesByConv = {
      501: [
        {
          id: 9001,
          convId: 501,
          convSeq: 1,
          senderRole: 'assistant',
          senderName: '总监·mac',
          senderBotId: 101,
          content: '正在处理中…',
          status: 'SENT',
          queueState: 'SENT',
          msgStatus: 'streaming',
          createdAtMs: 1_760_000_001_000,
        },
      ],
    };
    chatStore.queuedByConv = {
      501: [
        {
          id: 9002,
          convId: 501,
          convSeq: 2,
          senderRole: 'user',
          senderName: '我',
          content: '稍后检查下日志',
          status: 'QUEUED',
          queueState: 'QUEUED',
          msgStatus: 'done',
          createdAtMs: 1_760_000_002_000,
        },
      ],
    };

    const view = render(CompactChatView, {
      convId: 501,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
      onOpenVoiceSheet: vi.fn(),
    });
    await tick();

    // 1) phone-queued-strip MUST live inside [data-testid="phone-chat-composer"] and NOT inside [data-testid="phone-chat-messages"]
    const composer = screen.getByTestId('phone-chat-composer');
    const msgList = screen.getByTestId('phone-chat-messages');
    const queuedStrip = screen.getByTestId('phone-queued-strip');
    expect(composer.contains(queuedStrip)).toBe(true);
    expect(msgList.contains(queuedStrip)).toBe(false);

    // Promote (steer now) & Withdraw buttons inside queued strip invoke real RPCs
    await fireEvent.click(screen.getByTestId('phone-queued-promote-9002'));
    await waitFor(() => expect(rpcCalls.some((c) => c.method === 'chat.msg.promote')).toBe(true));
    await fireEvent.click(screen.getByTestId('phone-queued-withdraw-9002'));
    await waitFor(() => expect(rpcCalls.some((c) => c.method === 'chat.msg.withdraw')).toBe(true));
    await tick();
    draftsStore.clear(501);

    // 2) T4-ISS-08 (Boss S1229-065259): Old spec hijacked Enter -> 'queue'; New spec sends direct 'steer' on Enter while streaming, and explicit Queue button sends 'queue'
    draftsStore.setText(501, '按回车插话');
    await tick();
    const queueBtn = screen.getByTestId('phone-composer-queue-btn');
    const sendBtn = screen.getByTestId('phone-composer-send-btn');
    expect(queueBtn.textContent?.trim()).toBe('');
    expect(sendBtn.textContent?.trim()).toBe('');

    const textarea = screen.getByTestId('phone-composer-input');
    await fireEvent.keyDown(textarea, { key: 'Enter' });
    await waitFor(() => {
      const sends = rpcCalls.filter((c) => c.method === 'chat.msg.send');
      expect(sends.length).toBeGreaterThanOrEqual(1);
      expect(String(sends[0]?.body.text ?? '')).toContain('按回车插话');
      expect(sends[0]?.body.delivery_mode).toBe('steer');
      expect(draftsStore.get(501).text).toBe('');
    });

    // Wait for handleSend finally() to finish before typing the next message
    await new Promise((r) => setTimeout(r, 20));
    await tick();

    // 3) Explicit Queue button click while streaming sends delivery_mode='queue'
    draftsStore.setText(501, '显式按钮排队');
    await tick();
    await waitFor(() => expect((screen.getByTestId('phone-composer-queue-btn') as HTMLButtonElement).disabled).toBe(false));
    await fireEvent.click(screen.getByTestId('phone-composer-queue-btn'));
    await waitFor(() => {
      const queueCall = rpcCalls.find((c) => c.method === 'chat.msg.send' && String(c.body.text ?? '').includes('显式按钮排队'));
      expect(queueCall).toBeTruthy();
      expect(queueCall?.body.delivery_mode).toBe('queue');
    });
    view.unmount();
  });

  it('BF-814 / BF-862 / BF-863: Portrait BotSidebar opens canonical BotModal (create/edit) & CompactShell left-drawer routes settings directly to CompactSubpageSheet', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [], schedules: [], plugins: [] } }));

    const bots = render(BotSidebar, {
      portraitMode: true,
      activeProjId: 1,
      onOpenDrawer: vi.fn(),
    });
    await tick();

    // Quick-add -> 新建 Bot -> canonical BotModal create mode
    await fireEvent.click(screen.getByTestId('sidebar-quick-add-btn'));
    await tick();
    await fireEvent.click(screen.getByRole('menuitem', { name: /新建 Bot/ }));
    await tick();
    expect(routerStore.botModalMode).toBe('create');
    expect(routerStore.projId).toBe(1);
    routerStore.botModalMode = null;

    // Bot "..." menu -> 修改 Bot -> canonical BotModal edit mode for exact bot
    await fireEvent.click(screen.getByTestId('sidebar-bot-more-101'));
    await tick();
    await fireEvent.click(screen.getByRole('menuitem', { name: /修改 Bot/ }));
    await tick();
    expect(routerStore.botModalMode).toBe('edit');
    expect(routerStore.botModalTargetId).toBe(101);
    routerStore.botModalMode = null;
    routerStore.botModalTargetId = null;
    bots.unmount();

    // CompactShell drawer settings entry opens CompactSubpageSheet directly & Escape closes it cleanly
    const shell = render(CompactShell, {
      metrics: DEFAULT_PHONE_METRICS,
      initialTab: 'master',
      initialDrawerOpen: true,
    });
    await tick();
    await fireEvent.click(screen.getByTestId('phone-drawer-nav-vault'));
    await tick();
    expect(screen.getByTestId('phone-subpage-vault')).toBeTruthy();

    window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }));
    await tick();
    expect(screen.queryByTestId('phone-subpage-vault')).toBeNull();
    shell.unmount();
  });
});

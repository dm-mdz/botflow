import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { BF_ERRORS } from '@botflow/core/protocol';
import { ROLE_TIER } from '@botflow/core/protocol';
import { clientDiagRing } from '../lib/client_diag_ring';
import type { RpcTransportRequest } from '../rpc/client';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { resetMonotonicMarkReadTracker } from '../bindings/chat_history';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import { resolveBotLastCompleted } from '../bindings/minute_clock.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import ComposerModelPopover from '../components/chat/ComposerModelPopover.svelte';
import { buildLiveVendorCatalog } from '../components/chat/composer_selection';
import BotModelSubTab from '../components/settings/settings/BotModelSubTab.svelte';
import {
  applyBotExecDeviceSwitch,
  normalizeNodeOsFamily,
  resetExecSwitchGuardThrottle,
} from '../components/settings/settings/bot_exec_helpers';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import { filterQuotaEligibleNodes } from '../lib/quota_fetch_helper';
import { findDirectConvId, markBotAndConvRead } from '../shells/wide/sidebar/sidebar_menu_builder';
import { mockRpcTransport } from './test_harness';

function parseParams(req: RpcTransportRequest): Record<string, unknown> {
  if (!req.bodyBytes || req.bodyBytes.byteLength === 0) return {};
  try {
    return (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> }).params ?? {};
  } catch {
    return {};
  }
}

function makeNode(overrides: Partial<ClusterNode> & { deviceId: string; name: string }): ClusterNode {
  return {
    osLabel: 'macOS', platform: 'darwin', deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION,
    online: true, rttMs: 2, isLocal: false, isPrimary: false, remoteControlAllowed: true, botCap: 'harness_ready',
    harnessCaps: { agy: { enabled: true }, codex: { enabled: true }, claude: { enabled: true } }, ...overrides,
  };
}

function makeBot(overrides: Partial<BotItem> & { id: number; projId: number; name: string }): BotItem {
  return {
    groupId: null, role: '研发', vendor: 'codex', model: 'gpt-6.2-sol', reasoningTier: 'medium',
    permMode: 'default', isManager: false, sortOrder: overrides.id, hidden: false, pinned: false,
    handoffSummary: '', execDeviceId: 'mac-mini', bindEpoch: 1, extraDirs: [], ...overrides,
  };
}

function makeProj(id: number, name: string, managerBotId: number | null = null): ProjectItem {
  return { id, projUid: `proj-${id}`, name, description: '', workspacePath: `/repo/${id}`, archived: false, managerBotId, stages: [], homeModulesOrder: [] };
}

describe('Train-2 W1 FE: BF-644 + BF-645 + BF-646 + BF-653 + BF-658', () => {
  afterEach(() => {
    vi.useRealTimers();
    mockRpcTransport(null);
    clientDiagRing.clear();
    resetExecSwitchGuardThrottle();
    resetMonotonicMarkReadTracker();
    clusterStore.nodes = [];
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    presenceStore.byBot = {};
    routerStore.projId = 0;
    routerStore.convId = 0;
    routerStore.activePane = 'chat';
    sidebarTreeStore.projExpandOverrides = {};
    sidebarTreeStore.leadExpandOverrides = {};
    sidebarTreeStore.initialExpandSeeded = false;
    catalogStore.harnessDiag = {};
  });

  it('1. BF-644: single-row 6427 forwards bot_uid, separates committed vs wait_idle pending, flags cross-OS via platform/osLabel, and device-only batch never clobbers vendor/model', async () => {
    expect(normalizeNodeOsFamily({ platform: 'darwin', osLabel: 'macOS' })).toBe('mac');
    expect(normalizeNodeOsFamily({ platform: 'win32', osLabel: 'Windows 11' })).toBe('win');
    expect(normalizeNodeOsFamily({ platform: 'linux', osLabel: 'Ubuntu' })).toBe('linux');
    expect(normalizeNodeOsFamily({ platform: '', osLabel: '桌面端' })).toBe('unknown');

    clusterStore.nodes = [
      makeNode({ deviceId: 'mac-mini', name: 'MacMini', isLocal: true, isPrimary: true, platform: 'darwin', osLabel: 'macOS' }),
      makeNode({ deviceId: 'desktop-win-01', name: 'desktop-win-01', platform: 'win32', osLabel: 'Windows 11' }),
      makeNode({ deviceId: 'linux-host-01', name: 'linux-host-01', platform: 'linux', osLabel: 'Linux', botCap: 'managed_only' }),
    ];
    workspaceStore.projects = [makeProj(1, 'Alpha'), makeProj(2, 'Beta')];
    workspaceStore.bots = [
      makeBot({ id: 11, botUid: 'uid-11', projId: 1, name: 'CodexDev', vendor: 'codex', execDeviceId: 'mac-mini', bindEpoch: 3 }),
      makeBot({ id: 12, botUid: 'uid-12', projId: 1, name: 'ClaudeDev', vendor: 'claude', model: 'claude-sonnet-4-5', execDeviceId: 'mac-mini', bindEpoch: 2 }),
      makeBot({ id: 21, botUid: 'uid-21', projId: 2, name: 'BetaDev', vendor: 'agy', model: 'gemini-4-neon', execDeviceId: 'mac-mini', bindEpoch: 1 }),
    ];
    presenceStore.ingestTopicBot({ bot_id: 12, presence_seq: 1, state: 'STREAMING', can_stop: true });

    const rpcLog: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = parseParams(req);
      rpcLog.push({ method: req.method, params });
      if (req.method === 'bot.exec_device.switch') {
        if (params.bot_id === 12) {
          return { ok: true, result: { ok: true, bot_id: 12, exec_device_id: 'mac-mini', bind_epoch: 2, state: 'pending' } };
        }
        return { ok: true, result: { ok: true, bot_id: params.bot_id, exec_device_id: params.target_device_id, bind_epoch: 4, state: 'committed' } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(BotModelSubTab, { projId: null });
    const devSel11 = screen.getByTestId('bot-model-device-11') as HTMLSelectElement;
    expect(Array.from(devSel11.options).map((o) => o.value)).toEqual(['mac-mini', 'desktop-win-01']);

    // Single-row committed cross-OS switch (mac -> win) forwards bot_uid
    await fireEvent.change(devSel11, { target: { value: 'desktop-win-01' } });
    await waitFor(() => {
      expect(view.container.textContent).toContain('已切换至 desktop-win-01，跨平台切机请核对项目工作目录');
    });
    expect(rpcLog.find((c) => c.method === 'bot.exec_device.switch' && c.params.bot_id === 11)?.params).toMatchObject({
      bot_uid: 'uid-11',
      target_device_id: 'desktop-win-01',
      mode: 'reject',
    });
    expect(workspaceStore.getBot(11)?.execDeviceId).toBe('desktop-win-01');

    // Busy bot (12) opens 4-option busy confirmation bar (0 RPC until user chooses wait_idle)
    const devSel12 = screen.getByTestId('bot-model-device-12') as HTMLSelectElement;
    await fireEvent.change(devSel12, { target: { value: 'desktop-win-01' } });
    expect(screen.getByTestId('settings-exec-switch-busy-confirm')).toBeTruthy();
    expect(rpcLog.filter((c) => c.method === 'bot.exec_device.switch' && c.params.bot_id === 12)).toHaveLength(0);
    await fireEvent.click(screen.getByTestId('settings-exec-switch-choice-wait_idle'));
    await waitFor(() => {
      expect(view.container.textContent).toContain('待当前轮次结束后切换至 desktop-win-01');
    });
    expect(workspaceStore.getBot(12)?.execDeviceId).toBe('mac-mini');
    expect(rpcLog.find((c) => c.method === 'bot.exec_device.switch' && c.params.bot_id === 12)?.params).toMatchObject({
      bot_uid: 'uid-12',
      mode: 'wait_idle',
    });

    // Open batch drawer: default vendor='' guards empty apply & pure device switch calls 0 chat.bot.update
    await fireEvent.click(screen.getByText('批量修改'));
    await fireEvent.click(screen.getByTestId('batch-apply-btn'));
    expect(screen.getByTestId('bot-model-error').textContent).toContain('请至少选择一项要批量修改的配置');

    // Scope to Beta (proj 2) and switch device only -> 0 chat.bot.update calls, only bot 21 switched
    await fireEvent.change(screen.getByTestId('batch-scope-select'), { target: { value: '2' } });
    await fireEvent.change(screen.getByTestId('batch-exec-device-select'), { target: { value: 'desktop-win-01' } });
    await fireEvent.click(screen.getByTestId('batch-apply-btn'));
    await waitFor(() => {
      expect(workspaceStore.getBot(21)?.execDeviceId).toBe('desktop-win-01');
    });
    expect(rpcLog.some((c) => c.method === 'chat.bot.update')).toBe(false);
    expect(workspaceStore.getBot(11)?.vendor).toBe('codex');
    expect(workspaceStore.getBot(12)?.vendor).toBe('claude');
    view.unmount();
  });

  it('2. BF-645: getHarnessReadyNodes & filterQuotaEligibleNodes exclude managed_only/control_only while ComposerModelPopover preserves historical managed_only display', async () => {
    clusterStore.nodes = [
      makeNode({ deviceId: 'mac-mini', name: 'MacMini', isLocal: true, botCap: 'harness_ready' }),
      makeNode({ deviceId: 'desktop-win-01', name: 'desktop-win-01', botCap: 'harness_ready', platform: 'win32', osLabel: 'Windows' }),
      makeNode({ deviceId: 'linux-host-01', name: 'linux-host-01', botCap: 'managed_only', platform: 'linux', osLabel: 'Linux', harnessCaps: { codex: { enabled: true } } }),
      makeNode({ deviceId: 'ipad-ctrl', name: 'iPad', botCap: 'control_only', deviceFormFactor: 'tablet', roleTier: ROLE_TIER.PORTABLE_CTRL }),
    ];
    expect(clusterStore.getDesktopComputeNodes().map((n) => n.deviceId)).toEqual(['mac-mini', 'desktop-win-01', 'linux-host-01']);
    expect(clusterStore.getHarnessReadyNodes().map((n) => n.deviceId)).toEqual(['mac-mini', 'desktop-win-01']);
    expect(filterQuotaEligibleNodes(clusterStore.nodes).map((n) => n.deviceId)).toEqual(['mac-mini', 'desktop-win-01']);

    workspaceStore.bots = [makeBot({ id: 30, botUid: 'uid-30', projId: 1, name: 'LegacyBot', execDeviceId: 'linux-host-01' })];
    presenceStore.ingestTopicBot({ bot_id: 30, presence_seq: 1, state: 'STREAMING', can_stop: true });
    let capturedSwitch: Record<string, unknown> | null = null;
    mockRpcTransport(async (req) => {
      if (req.method === 'bot.exec_device.switch') {
        capturedSwitch = parseParams(req);
        return { ok: true, result: { ok: true, exec_device_id: 'linux-host-01', bind_epoch: 1, state: 'pending' } };
      }
      return { ok: true, result: {} };
    });

    const cat = buildLiveVendorCatalog();
    const pop = render(ComposerModelPopover, {
      open: true,
      botId: 30,
      catalog: cat,
      currentVendor: cat[0] ?? null,
      selectedVendor: 'codex',
      selectedModel: 'gpt-6.2-sol',
      selectedTier: 'medium',
      onPickModel: () => {},
    });
    // Historical managed_only binding is honestly displayed (not faked as MacMini), while picker options exclude linux-host-01
    expect(screen.getByTestId('composer-exec-device-toggle').textContent).toContain('linux-host-01');
    await fireEvent.click(screen.getByTestId('composer-exec-device-toggle'));
    expect(screen.queryByTestId('composer-exec-device-item-linux-host-01')).toBeNull();
    expect(screen.getByTestId('composer-exec-device-item-desktop-win-01')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('composer-exec-device-item-desktop-win-01'));
    await fireEvent.click(screen.getByTestId('exec-switch-choice-wait-idle'));
    await waitFor(() => {
      expect(screen.getByTestId('composer-exec-device-notice').textContent).toContain('待当前轮次结束后切换至 desktop-win-01');
    });
    expect(capturedSwitch).toMatchObject({ bot_id: 30, bot_uid: 'uid-30', mode: 'wait_idle' });
    pop.unmount();
  });

  it('3. BF-646 + BF-653: monotonic 5908 mark_read_seq persists read state, suppresses dm_bot & pendingReview dots, and renders bare busy integer ONLY on tier-2 foreman across search', async () => {
    const readCalls: Array<{ convId: unknown; markReadSeq: unknown }> = [];
    let failFirstRead = true;
    mockRpcTransport(async (req) => {
      const p = parseParams(req);
      if (req.method === 'chat.conv.update') {
        readCalls.push({ convId: p.conv_id, markReadSeq: p.mark_read_seq });
        if (failFirstRead) {
          failFirstRead = false;
          return { ok: false, code: -100007, errorName: 'DM_TIMEOUT', message: 'timeout' };
        }
        return { ok: true, result: { ok: true } };
      }
      if (req.method === 'chat.msg.history') {
        return { ok: true, result: { items: [{ id: 501, conv_id: 101, conv_seq: 12, sender_type: 'bot', body_text: 'hi' }] } };
      }
      return { ok: true, result: { items: [] } };
    });

    workspaceStore.projects = [makeProj(1, 'Alpha', 100)];
    workspaceStore.bots = [
      makeBot({ id: 100, botUid: 'uid-dir', projId: 1, name: '总监', isManager: true, dmConvId: 100 }),
      makeBot({ id: 200, botUid: 'uid-fm', projId: 1, name: '前端工头', orgRole: 'foreman', dmConvId: 101 }),
      makeBot({ id: 201, botUid: 'uid-w1', projId: 1, name: '研发A', parentBotUid: 'uid-fm', dmConvId: 102 }),
      makeBot({ id: 202, botUid: 'uid-w2', projId: 1, name: '研发B', parentBotUid: 'uid-fm' }),
    ];
    chatStore.conversations = [
      { id: 100, projId: 1, title: '总监', isGroup: false, kind: 'dm_human', memberBotIds: [100], pinned: false, dissolved: false, unreadCount: 0, lastSeq: 5 },
      { id: 101, projId: 1, title: '前端工头', isGroup: false, kind: 'dm_human', memberBotIds: [200], pinned: false, dissolved: false, unreadCount: 2, lastSeq: 12 },
      { id: 102, projId: 1, title: '研发A', isGroup: false, kind: 'dm_human', memberBotIds: [201], pinned: false, dissolved: false, unreadCount: 0, lastSeq: 4 },
      { id: 999, projId: 1, title: '内部互聊', isGroup: false, kind: 'dm_bot', memberBotIds: [201, 202], pinned: false, dissolved: false, unreadCount: 9, lastSeq: 30 },
    ];
    chatStore.messagesByConv = {
      102: [{ id: 1, convId: 102, convSeq: 4, senderRole: 'assistant', senderBotId: 201, senderName: '研发A', content: 'done', status: 'SENT', createdAtMs: Date.now() - 2000 }],
    };

    // findDirectConvId ignores dm_bot; resolveBotLastCompleted never sets pendingReview from dm_bot
    expect(findDirectConvId(1, 202)).toBeNull();
    const botDone = resolveBotLastCompleted(workspaceStore.getBot(202)!, chatStore.conversations, () => [], () => null);
    expect(botDone).toBeNull();

    // First mark-read fails -> watermark rolls back; non-chat pane (home) must NEVER dispatch 5908
    markBotAndConvRead(1, 200);
    await waitFor(() => expect(readCalls).toHaveLength(1));
    await Promise.resolve();
    clientDiagRing.clear();
    routerStore.activePane = 'home';
    routerStore.convId = 101;
    await chatStore.loadHistory(101);
    chatStore.upsertMessage({ id: 502, convId: 101, convSeq: 13, senderRole: 'assistant', senderName: '前端工头', content: 'unseen', status: 'SENT', createdAtMs: Date.now() });
    expect(readCalls).toHaveLength(1);

    // Switching back to activePane='chat' dispatches monotonic 5908 on loadHistory & upsertMessage; dedups same seq
    routerStore.activePane = 'chat';
    await chatStore.loadHistory(101);
    expect(readCalls).toEqual([
      { convId: 101, markReadSeq: 12 },
      { convId: 101, markReadSeq: 12 },
    ]);
    chatStore.markConversationRead(101, 12);
    expect(readCalls).toHaveLength(2);
    chatStore.upsertMessage({ id: 503, convId: 101, convSeq: 14, senderRole: 'assistant', senderName: '前端工头', content: 'next', status: 'SENT', createdAtMs: Date.now() });
    expect(readCalls).toHaveLength(3);
    expect(readCalls[2]).toEqual({ convId: 101, markReadSeq: 14 });
    chatStore.markConversationRead(999, 30);
    expect(readCalls).toHaveLength(3);

    // BF-653: 0 busy -> hidden; 2 busy -> bare integer '2' ONLY on tier-2 foreman, preserved under search filter
    sidebarTreeStore.projExpandOverrides = { 1: true };
    sidebarTreeStore.leadExpandOverrides = { 200: false };
    sidebarTreeStore.initialExpandSeeded = true;
    const baseTreeProps = {
      activeProjId: 1, activeConvId: 100, searchQuery: '',
      onSelectBot: () => {}, onSelectConv: () => {}, onOpenProjectMenu: () => {},
      onOpenProjectQuickAdd: () => {}, onOpenBotMenu: () => {}, onOpenGroupConvMenu: () => {},
    };
    const tree = render(SidebarProjectTree, baseTreeProps);
    expect(screen.queryByTestId('sidebar-foreman-busy-count-200')).toBeNull();
    // Bot 201 has pendingReview=true (last msg assistant) & unread=0 -> 0 blue dot
    // Bot 202 only has dm_bot unread=9 -> 0 blue dot
    presenceStore.ingestTopicBot({ bot_id: 201, presence_seq: 1, state: 'STREAMING', can_stop: true });
    presenceStore.ingestTopicBot({ bot_id: 202, presence_seq: 1, state: 'STARTING', can_stop: true });
    await waitFor(() => {
      expect(screen.getByTestId('sidebar-foreman-busy-count-200').textContent).toBe('2');
    });
    expect(screen.queryByTestId('sidebar-foreman-busy-count-100')).toBeNull();
    expect(screen.queryByTestId('sidebar-foreman-busy-count-201')).toBeNull();

    // Search filters hitSubs to 研发A only, but foreman busySubCount STILL reports full subs count = 2
    await tree.rerender({ ...baseTreeProps, searchQuery: '研发A' });
    expect(screen.getByTestId('sidebar-foreman-busy-count-200').textContent).toBe('2');
    expect(screen.getByTestId('sidebar-bot-201').querySelector('.bf-unread-dot')).toBeNull();
    expect(clientDiagRing.snapshot()).toHaveLength(0);
    tree.unmount();
  });

  it('4. BF-658: 6427 RPC error logs exactly 1 RPC_FAIL via rpc/client.ts (0 duplicate) and non-harness guard throttles EXEC_SWITCH_GUARD at 60s', async () => {
    vi.useFakeTimers();
    vi.setSystemTime(new Date('2026-12-21T10:00:00Z'));
    clusterStore.nodes = [
      makeNode({ deviceId: 'mac-mini', name: 'MacMini', isLocal: true, botCap: 'harness_ready' }),
      makeNode({ deviceId: 'desktop-win-01', name: 'desktop-win-01', botCap: 'harness_ready' }),
      makeNode({ deviceId: 'linux-host-01', name: 'linux-host-01', botCap: 'managed_only' }),
    ];
    const bot = makeBot({ id: 44, projId: 1, name: 'DiagBot', execDeviceId: 'mac-mini' });
    mockRpcTransport(async () => ({
      ok: false,
      code: BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE,
      errorName: 'BF_CLUSTER_E_DEVICE_OFFLINE',
      message: 'REMOTE_EXEC_DENIED',
    }));

    const failRes = await applyBotExecDeviceSwitch(bot, 'codex', 'desktop-win-01');
    expect(failRes.ok).toBe(false);
    const rpcFailEntries = clientDiagRing.snapshot().filter((e) => e.ev === 'RPC_FAIL');
    expect(rpcFailEntries).toHaveLength(1);
    expect(clientDiagRing.getStats().suppressed).toBe(0);

    // Pre-RPC guard on managed_only target: 1st logs, 2nd within 60s throttled, 3rd after 60s reports suppressed=1
    clientDiagRing.clear();
    const g1 = await applyBotExecDeviceSwitch(bot, 'codex', 'linux-host-01');
    expect(g1.ok).toBe(false);
    expect(clientDiagRing.snapshot().filter((e) => e.ev === 'EXEC_SWITCH_GUARD')).toHaveLength(1);
    vi.advanceTimersByTime(10_000);
    await applyBotExecDeviceSwitch(bot, 'codex', 'linux-host-01');
    expect(clientDiagRing.snapshot().filter((e) => e.ev === 'EXEC_SWITCH_GUARD')).toHaveLength(1);
    vi.advanceTimersByTime(60_000);
    await applyBotExecDeviceSwitch(bot, 'codex', 'linux-host-01');
    const report = clientDiagRing.formatTextReport();
    expect(report).toContain('CLI_IPC/4/EXEC_SWITCH_GUARD');
    expect(report).toContain('suppressed=1');
    expect(report).not.toContain('linux-host-01');
  });

  it('5. [R2 P1-1 + P1-3] BotModelSubTab with concrete projId=1 supports cross-project batch scope, survives projId change, and runs mount refreshCluster at most once on empty nodes', async () => {
    let nodeListCalls = 0;
    const switchedIds: number[] = [];
    mockRpcTransport(async (req) => {
      const p = parseParams(req);
      if (req.method === 'dev.node.list') { nodeListCalls += 1; return { ok: true, result: { nodes: [] } }; }
      if (req.method === 'bot.exec_device.switch') {
        switchedIds.push(Number(p.bot_id));
        return { ok: true, result: { ok: true, bot_id: p.bot_id, exec_device_id: p.target_device_id, bind_epoch: 5, state: 'committed' } };
      }
      return { ok: true, result: { ok: true } };
    });

    clusterStore.nodes = [];
    workspaceStore.projects = [makeProj(1, 'Alpha'), makeProj(2, 'Beta')];
    workspaceStore.bots = [makeBot({ id: 61, projId: 1, name: 'AlphaBot' }), makeBot({ id: 62, projId: 2, name: 'BetaBot' })];
    const emptyView = render(BotModelSubTab, { projId: 1 });
    await waitFor(() => expect(nodeListCalls).toBe(1));
    await new Promise((r) => setTimeout(r, 30));
    expect(nodeListCalls).toBe(1);
    emptyView.unmount();

    clusterStore.nodes = [
      makeNode({ deviceId: 'mac-mini', name: 'MacMini', isLocal: true, platform: 'darwin', osLabel: 'macOS' }),
      makeNode({ deviceId: 'desktop-win-01', name: 'desktop-win-01', platform: 'win32', osLabel: 'Windows 11' }),
    ];
    const view = render(BotModelSubTab, { projId: 1 });
    await fireEvent.click(screen.getByText('批量修改'));
    const scopeSel = screen.getByTestId('batch-scope-select') as HTMLSelectElement;
    expect(Array.from(scopeSel.options).map((o) => o.value)).toEqual(['all', '1', '2']);
    await fireEvent.change(scopeSel, { target: { value: '1' } });
    await view.rerender({ projId: 2 });
    expect(screen.getByTestId('batch-apply-btn').textContent).toContain('(1)');
    await fireEvent.change(scopeSel, { target: { value: 'all' } });
    await fireEvent.change(screen.getByTestId('batch-exec-device-select'), { target: { value: 'desktop-win-01' } });
    await fireEvent.click(screen.getByTestId('batch-apply-btn'));
    await waitFor(() => expect(switchedIds.sort()).toEqual([61, 62]));
    view.unmount();
  });
});

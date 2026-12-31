import { cleanup, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { createAppCoreCoordinator } from '../app/app_lifecycle';
import { ROLE_TIER } from '@botflow/core/protocol';
import { resolveBotStatusDisplay } from '../lib/bot_status';
import { clientDiagRing } from '../lib/client_diag_ring';
import { ZH_TO_EN } from '../lib/i18n/i18n_dict';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS, type TopicPayloadHandler } from '../rpc/push_router';
import { accountStore } from '../bindings/account.svelte';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { classifyTopicDevClusterPush, clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import BotAvatar from '../components/common/BotAvatar.svelte';
import { pickBotPokeLine } from '../components/common/bot_poke_lines';
import { resolveEyeExpression } from '../components/common/plush_motion';

function makeNode(overrides: Partial<ClusterNode> = {}): ClusterNode {
  return {
    deviceId: 'dev_mac_01',
    name: 'primary-mac-01',
    osLabel: 'macOS',
    deviceFormFactor: 'desktop',
    roleTier: ROLE_TIER.WORKSTATION,
    online: false,
    isMetered: false,
    rttMs: 0,
    isLocal: false,
    isPrimary: true,
    remoteControlAllowed: true,
    headless: false,
    botCap: 'harness_ready',
    isExecDevice: true,
    isManaged: true,
    scopeMask: 0x07,
    harnessCaps: {
      agy: { enabled: true, version: '1.6.1', binName: 'agy' },
    },
    ...overrides,
  };
}

function makeBot(id: number, execDeviceId = 'dev_mac_01'): BotItem {
  return {
    id,
    projId: 1,
    name: `Bot-${id}`,
    role: '研发',
    vendor: 'agy',
    model: 'gemini-4',
    avatarKey: 'plush_bear',
    execDeviceId,
  } as unknown as BotItem;
}

describe('BF-682: Purge sleep/zZ/resting residue + race-free zero-storm desktop-win-01 offline self-heal', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    vi.useFakeTimers();
    clusterStore.destroy();
    clusterStore.nodes = [];
    clusterStore.status = {
      ...clusterStore.status,
      role: 'FOLLOWER_SYNCED',
      localDeviceId: 'dev_desktop-win-01_01',
      primaryDeviceId: 'dev_mac_01',
    };
    presenceStore.byBot = {};
    streamStore.activeBotPhase = {};
    tasksStore.pausedScopes = [];
    clientDiagRing.clear();
  });

  afterEach(() => {
    clusterStore.destroy();
    cleanup();
    vi.useRealTimers();
  });

  it('Scenario 1: BotAvatar in paused/offline renders 0 bot-prop-zzz, 0 zZ, 0 sleep eyes & 0 休眠/休息 copy', () => {
    for (const status of ['paused', 'offline'] as const) {
      const view = render(BotAvatar, {
        name: 'TestBot',
        status,
        size: 40,
        showProps: true,
      });
      expect(screen.queryByTestId('bot-prop-zzz')).toBeNull();
      expect(view.container.textContent).not.toContain('zZ');
      expect(screen.getByTestId('bot-status-dot').getAttribute('data-status')).toBe(status);
      expect(resolveEyeExpression(status, 'sparkle')).toBe('sparkle');
      expect(resolveEyeExpression(status, 'smile')).toBe('smile');
      view.unmount();

      for (let i = 0; i < 4; i += 1) {
        const line = pickBotPokeLine(status, i);
        expect(line).not.toMatch(/zZ|休眠|休息/);
      }
    }
    expect('休眠中' in ZH_TO_EN).toBe(false);
  });

  it('Scenario 2: Live TOPIC_BOT on cached-offline remote host heals online:true in 0ms, uses independent 300ms nodeHealRefreshTimer without swallowing topologyRefreshTimer, and clears idle bot offline state', async () => {
    const rpcCalls: string[] = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method: string) => {
      rpcCalls.push(method);
      if (method === 'dev.node.list') {
        return { nodes: [{ device_id: 'dev_mac_01', name: 'primary-mac-01', os: 'macos', online: true, role_tier: 20 }] };
      }
      return { role: 'FOLLOWER_SYNCED', primary_device_id: 'dev_mac_01', local_device_id: 'dev_desktop-win-01_01' };
    });

    const devListeners: TopicPayloadHandler[] = [];
    vi.spyOn(pushRouter, 'onTopic').mockImplementation((topic, handler) => {
      if (topic === TOPICS.TOPIC_DEV) devListeners.push(handler);
      return () => {
        const i = devListeners.indexOf(handler);
        if (i >= 0) devListeners.splice(i, 1);
      };
    });

    const localNode = makeNode({ deviceId: 'dev_desktop-win-01_01', name: 'desktop-win-01', isLocal: true, isPrimary: false, online: true });
    const staleMacNode = makeNode({ deviceId: 'dev_mac_01', online: false });
    clusterStore.nodes = [localNode, staleMacNode];
    clusterStore.init();

    // Before live presence arrives, idle bot on staleMacNode resolves as offline
    const idleBot = makeBot(86886, 'dev_mac_01');
    expect(resolveBotStatusDisplay(idleBot).status).toBe('offline');

    // Also test topology event classification for peer_online / peer_connected / node_reconnected
    expect(classifyTopicDevClusterPush({ event: 'peer_online' }).isTopologyEvent).toBe(true);
    expect(classifyTopicDevClusterPush({ event: 'peer_connected' }).isTopologyEvent).toBe(true);
    expect(classifyTopicDevClusterPush({ event: 'node_reconnected' }).isTopologyEvent).toBe(true);
    expect(classifyTopicDevClusterPush({ event: 'sync' }).isTopologyEvent).toBe(false);

    // Start a topology refresh timer FIRST, then trigger live presence heal -> MUST NOT swallow topologyRefreshTimer!
    for (const fn of devListeners) {
      fn(
        { event: 'peer_online', device_id: 'dev_mac_01' },
        { topic: TOPICS.TOPIC_DEV, seq: 1, payload: { event: 'peer_online', device_id: 'dev_mac_01' } },
      );
    }
    presenceStore.ingestTopicBot({
      bot_id: 88488,
      presence_seq: 10,
      boot_epoch: 5,
      state: 'THINKING',
      exec_device_id: 'dev_mac_01',
    });

    // 0ms in-memory heal: Mac node immediately online:true & sibling IDLE bot immediately 'idle' ('就绪在线')!
    expect(clusterStore.nodes.find((n) => n.deviceId === 'dev_mac_01')?.online).toBe(true);
    expect(resolveBotStatusDisplay(idleBot).status).toBe('idle');
    // BF-658 diagnostic recorded with whitelisted exec_dev key
    const entries = clientDiagRing.snapshot();
    const healEntry = entries.find((e) => e.ev === 'NODE_HEAL_ONLINE');
    expect(healEntry).toBeDefined();
    expect(healEntry?.fields.exec_dev).toBe('dev_mac_01');

    // Advancing 300ms runs the pending refreshCluster() (dev.cluster.status + dev.node.list) — NOT downgraded!
    await vi.advanceTimersByTimeAsync(310);
    expect(rpcCalls).toContain('dev.cluster.status');
    expect(rpcCalls).toContain('dev.node.list');

    // Second test without pending topologyRefreshTimer: standalone markNodeObservedOnline triggers only refreshNodes()
    rpcCalls.length = 0;
    clusterStore.nodes = [localNode, makeNode({ deviceId: 'dev_mac_01', online: false })];
    presenceStore.ingestTopicBot({
      bot_id: 88488,
      presence_seq: 11,
      boot_epoch: 5,
      state: 'STREAMING',
      exec_device_id: 'dev_mac_01',
    });
    expect(clusterStore.nodes.find((n) => n.deviceId === 'dev_mac_01')?.online).toBe(true);
    await vi.advanceTimersByTimeAsync(310);
    expect(rpcCalls).toEqual(['dev.node.list']);
  });

  it('Scenario 3: In-flight stale refreshNodes(online:false) started BEFORE heal is blocked; post-heal authoritative online:false is trusted & sets authoritativeOfflineAfterObserved', async () => {
    let resolveStale!: (v: unknown) => void;
    let callIdx = 0;
    vi.spyOn(rpcClient, 'call').mockImplementation((method: string) => {
      if (method !== 'dev.node.list') return Promise.resolve({});
      callIdx += 1;
      if (callIdx === 1) {
        return new Promise((resolve) => { resolveStale = resolve; });
      }
      return Promise.resolve({
        nodes: [{ device_id: 'dev_mac_01', name: 'primary-mac-01', os: 'macos', online: false, role_tier: 20 }],
      });
    });

    clusterStore.nodes = [makeNode({ deviceId: 'dev_mac_01', online: false })];
    clusterStore.init();

    // T=1000: Start an in-flight refreshNodes BEFORE live presence heal
    vi.setSystemTime(1_000);
    const stalePromise = clusterStore.refreshNodes();

    // T=1050: Live TOPIC_BOT heals dev_mac_01 -> online: true
    vi.setSystemTime(1_050);
    presenceStore.ingestTopicBot({
      bot_id: 88488,
      presence_seq: 20,
      boot_epoch: 6,
      state: 'THINKING',
      exec_device_id: 'dev_mac_01',
      lease_expire_ms: 60_000,
    });
    expect(clusterStore.nodes[0]?.online).toBe(true);

    // Stale RPC started at T=1000 returns online:false -> MUST NOT clobber online:true!
    resolveStale({
      nodes: [{ device_id: 'dev_mac_01', name: 'primary-mac-01', os: 'macos', online: false, role_tier: 20 }],
    });
    await stalePromise;
    expect(clusterStore.nodes[0]?.online).toBe(true);
    expect(clusterStore.isAuthoritativelyOffline('dev_mac_01')).toBe(false);

    // T=1400: Post-heal authoritative refreshNodes (started at T=1350 >= T=1050) returns online:false -> trusted unconditionally!
    await vi.advanceTimersByTimeAsync(350);
    expect(clusterStore.nodes[0]?.online).toBe(false);
    expect(clusterStore.isAuthoritativelyOffline('dev_mac_01')).toBe(true);

    // Authoritative offline vetoes even a fresh live peer entry in bot-status.ts
    const idleBot = makeBot(86886, 'dev_mac_01');
    expect(resolveBotStatusDisplay(idleBot).status).toBe('offline');
  });

  it('Scenario 4: Anti-ping-pong on static cmp===0/IDLE snapshots & anti-zombie false-online on expired presence', () => {
    const healSpy = vi.spyOn(clusterStore, 'markNodeObservedOnline');
    clusterStore.nodes = [makeNode({ deviceId: 'dev_mac_01', online: false })];
    clusterStore.init();

    // Snapshot with IDLE bot -> MUST NOT trigger markNodeObservedOnline
    presenceStore.applySnapshotPresence([
      { bot_id: 86886, presence_seq: 5, boot_epoch: 2, state: 'IDLE', exec_device_id: 'dev_mac_01' },
    ]);
    expect(healSpy).not.toHaveBeenCalled();

    // Seed busy entry at seq=5, then re-apply static cmp===0 snapshot -> MUST NOT trigger
    presenceStore.byBot = {
      88488: {
        botId: 88488,
        state: 'THINKING',
        activeTurnId: 1,
        activeConvId: 100,
        presenceSeq: 5,
        bootEpoch: 2,
        canStop: true,
        leaseExpireMs: Date.now() - 10_000, // expired zombie!
        turnStartedLocalMs: Date.now() - 300_000, // 5 min old zombie!
        execDeviceId: 'dev_mac_01',
      },
    };
    presenceStore.applySnapshotPresence([
      { bot_id: 88488, presence_seq: 5, boot_epoch: 2, state: 'THINKING', exec_device_id: 'dev_mac_01' },
    ]);
    expect(healSpy).not.toHaveBeenCalled();

    // Expired zombie THINKING (no active stream, expired lease, >120s old turn) MUST NOT make sibling IDLE bot appear online
    const idleBot = makeBot(86886, 'dev_mac_01');
    expect(resolveBotStatusDisplay(idleBot).status).toBe('offline');

    // Fresh live peer (active stream or valid lease) DOES counter-prove host alive when not authoritatively offline
    streamStore.activeBotPhase = { 88488: 'THINKING' };
    expect(resolveBotStatusDisplay(idleBot).status).toBe('idle');
  });

  it('Scenario 5: scheduleSyncAppliedRefresh refreshes nodes ONLY when offline remote node exists (0 extra calls when all online) & destroy() leaks 0 timers/listeners', async () => {
    vi.spyOn(workspaceStore, 'loadSnapshot').mockResolvedValue(undefined);
    vi.spyOn(todosStore, 'refresh').mockResolvedValue(undefined);
    vi.spyOn(tasksStore, 'refreshDecisions').mockResolvedValue(undefined);
    vi.spyOn(chatStore, 'loadConversations').mockResolvedValue([]);
    vi.spyOn(accountStore, 'refresh').mockResolvedValue(undefined);
    vi.spyOn(catalogStore, 'refreshCatalog').mockResolvedValue(undefined);
    vi.spyOn(acctUsageStore, 'refreshAll').mockResolvedValue(undefined);
    const refreshClusterSpy = vi.spyOn(clusterStore, 'refreshCluster').mockResolvedValue(undefined);
    const refreshNodesSpy = vi.spyOn(clusterStore, 'refreshNodes').mockResolvedValue(undefined);

    const lifecycle = createAppCoreCoordinator({
      onSyncedProject: () => {},
    });

    // All remote nodes online -> 0 refreshNodes & 0 refreshCluster calls on sync_applied
    clusterStore.nodes = [
      makeNode({ deviceId: 'dev_desktop-win-01_01', isLocal: true, online: true }),
      makeNode({ deviceId: 'dev_mac_01', isLocal: false, online: true }),
    ];
    lifecycle.scheduleSyncAppliedRefresh();
    await vi.advanceTimersByTimeAsync(550);
    expect(refreshNodesSpy).toHaveBeenCalledTimes(0);
    expect(refreshClusterSpy).toHaveBeenCalledTimes(0);

    // Offline remote node present -> respects 8000ms sync cooldown, then calls refreshNodes() (0 refreshCluster()!)
    clusterStore.nodes = [
      makeNode({ deviceId: 'dev_desktop-win-01_01', isLocal: true, online: true }),
      makeNode({ deviceId: 'dev_mac_01', isLocal: false, online: false }),
    ];
    lifecycle.scheduleSyncAppliedRefresh();
    await vi.advanceTimersByTimeAsync(4050);
    expect(refreshNodesSpy).toHaveBeenCalledTimes(0);
    await vi.advanceTimersByTimeAsync(4050);
    expect(refreshNodesSpy).toHaveBeenCalledTimes(1);
    expect(refreshClusterSpy).toHaveBeenCalledTimes(0);

    // destroy() clears pending nodeHealRefreshTimer & unsubscribes presence listener (0 leaks)
    refreshNodesSpy.mockClear();
    clusterStore.init();
    clusterStore.markNodeObservedOnline('dev_mac_01'); // schedules 300ms nodeHealRefreshTimer
    clusterStore.destroy();
    await vi.advanceTimersByTimeAsync(500);
    expect(refreshNodesSpy).toHaveBeenCalledTimes(0);

    // After destroy(), further TOPIC_BOT frames do NOT re-heal destroyed clusterStore
    clusterStore.nodes = [makeNode({ deviceId: 'dev_mac_01', online: false })];
    presenceStore.ingestTopicBot({
      bot_id: 88488,
      presence_seq: 99,
      boot_epoch: 9,
      state: 'THINKING',
      exec_device_id: 'dev_mac_01',
    });
    expect(clusterStore.nodes[0]?.online).toBe(false);
    lifecycle.dispose();
  });
});

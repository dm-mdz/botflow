import { cleanup, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { mountAppLifecycle } from '../app/app_lifecycle';
import { ROLE_TIER } from '@botflow/core/protocol';
import { rpcClient } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import ChatPane from '../components/chat/ChatPane.svelte';
import HomeBotStrip from '../shells/wide/home/HomeBotStrip.svelte';
import { buildHomeTaskBoardData } from '../shells/wide/home/home_task_board_helpers';
import VoiceAsrSettingsCard from '../components/settings/settings/VoiceAsrSettingsCard.svelte';
import McpConnectionsSection from '../components/workbench/tools/McpConnectionsSection.svelte';
import ToolsPluginsPane from '../components/workbench/tools/ToolsPluginsPane.svelte';
import BotDynamicTab from '../components/workbench/workbench/BotDynamicTab.svelte';
import { mockRpcTransport } from './test_harness';

async function readUiSource(relFromUiRoot: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync(relFromUiRoot, 'utf-8');
}

describe('#32744 S4 #26061 Cluster P0+P1 Closeout (5929 storm + presence/Overview CPU + controlOnly P2)', () => {
  const savedBfHost = (window as unknown as { bfHost?: unknown }).bfHost;

  beforeEach(() => {
    vi.restoreAllMocks();
    cleanup();
    mockRpcTransport(null);
    streamStore.clearVisibleConvOverride();
    streamStore.setDocumentHidden(false);
    presenceStore.setDocumentHidden(false);
    presenceStore.byBot = {};
    clusterStore.status.localDeviceId = 'mac-local';
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    mockRpcTransport(null);
    streamStore.clearVisibleConvOverride();
    streamStore.setDocumentHidden(false);
    presenceStore.setDocumentHidden(false);
    (window as unknown as { bfHost?: unknown }).bfHost = savedBfHost;
  });

  describe('1) P0-FE-5929-STORM: ChatPane Effect B untrack + entry-once + dedup:true + 3s throttle', () => {
    it('remote IDLE bot emits at most 1 entry 5929 probe and ZERO 5929 calls across 25 cluster heartbeats', async () => {
      const CONV_ID = 327441;
      const REMOTE_BOT_ID = 901;
      const OTHER_BOT_ID = 902;

      const remoteBot = normalizeBot({
        id: REMOTE_BOT_ID,
        proj_id: 1,
        name: 'WinRemoteBot',
        vendor: 'agy',
        model: 'gemini-4-neon-high',
        exec_device_id: 'desktop-win-01-REMOTE',
      });
      const otherBot = normalizeBot({
        id: OTHER_BOT_ID,
        proj_id: 1,
        name: 'OtherBot',
        vendor: 'agy',
        model: 'gemini-4-neon-high',
        exec_device_id: 'LINUX-REMOTE',
      });
      clusterStore.nodes = [
        {
          deviceId: 'desktop-win-01-REMOTE',
          name: 'desktop-win-01',
          platform: 'windows',
          osLabel: 'Windows',
          rttMs: 12,
          remoteControlAllowed: true,
          online: true,
          isPrimary: false,
          isLocal: false,
          roleTier: ROLE_TIER.WORKSTATION,
          deviceFormFactor: 'desktop',
          botCap: 'harness_ready',
          harnessCaps: { agy: { enabled: true } },
          isMetered: false,
          isManaged: true,
          scopeMask: 0x07,
        },
      ];
      workspaceStore.projects = [
        normalizeProject({ id: 1, name: 'Cluster', work_dir: '/repo', manager_bot_id: REMOTE_BOT_ID }),
      ];
      workspaceStore.bots = [remoteBot, otherBot];
      chatStore.conversations = [
        {
          id: CONV_ID,
          projId: 1,
          title: 'WinRemoteBot',
          isGroup: false,
          dissolved: false,
          memberBotIds: [REMOTE_BOT_ID],
          unreadCount: 0,
          pinned: false,
        },
      ];
      presenceStore.ingestTopicBot({
        bot_id: REMOTE_BOT_ID,
        state_name: 'IDLE',
        boot_epoch: 100,
        presence_seq: 1,
        exec_device_id: 'desktop-win-01-REMOTE',
      });

      let resumeCalls = 0;
      mockRpcTransport(async (req) => {
        if (req.method === 'chat.msg.history') return { ok: true, result: { items: [] } };
        if (req.method === 'chat.stream.resume') {
          resumeCalls += 1;
          return { ok: true, result: { streams: [] } };
        }
        return { ok: true, result: {} };
      });

      const view = render(ChatPane, { convId: CONV_ID, projId: 1 });
      await tick();
      await Promise.resolve();
      expect(resumeCalls).toBe(1);

      // Pump 25 cluster heartbeats for BOTH the remote IDLE bot and peer bots.
      for (let seq = 2; seq <= 26; seq += 1) {
        presenceStore.ingestTopicBot({
          bot_id: REMOTE_BOT_ID,
          state_name: 'IDLE',
          boot_epoch: 100,
          presence_seq: seq,
          lease_expire_ms: Date.now() + 60_000 + seq,
          exec_device_id: 'desktop-win-01-REMOTE',
        });
        presenceStore.ingestTopicBot({
          bot_id: OTHER_BOT_ID,
          state_name: seq % 2 === 0 ? 'THINKING' : 'STREAMING',
          boot_epoch: 200,
          presence_seq: seq,
          lease_expire_ms: Date.now() + 60_000 + seq,
          exec_device_id: 'LINUX-REMOTE',
        });
      }
      await tick();
      await Promise.resolve();

      // ZERO extra 5929 calls following cluster heartbeats!
      expect(resumeCalls).toBe(1);

      // Source invariant: zero `{ dedup: false }` in ChatPane.svelte
      const chatPaneSrc = await readUiSource('src/components/chat/ChatPane.svelte');
      expect(chatPaneSrc).not.toContain('dedup: false');
      view.unmount();
    });
  });

  describe('2) P1-FE-1B: presenceStore rawByBot no-op skip, fine-grained mutation, hidden buffer & zero byConv scans', () => {
    it('skips reactive writes on pure presenceSeq/leaseExpireMs heartbeats while preserving monotonic drop order and fine-grained byBot mutation', () => {
      const rootRefBefore = presenceStore.byBot;
      expect(
        presenceStore.ingestTopicBot({
          bot_id: 101,
          state_name: 'THINKING',
          boot_epoch: 50,
          presence_seq: 10,
          active_conv_id: 5001,
          active_turn_id: 7001,
          lease_expire_ms: 10_000,
        }),
      ).toBe(true);
      expect(
        presenceStore.ingestTopicBot({
          bot_id: 102,
          state_name: 'IDLE',
          boot_epoch: 50,
          presence_seq: 10,
        }),
      ).toBe(true);

      // Fine-grained mutation preserves root proxy reference & sibling entry reference
      expect(presenceStore.byBot).toBe(rootRefBefore);
      const bot101EntryBefore = presenceStore.byBot[101];
      const bot102EntryBefore = presenceStore.byBot[102];

      // Pure heartbeat bumps presenceSeq + leaseExpireMs with zero semantic change
      expect(
        presenceStore.ingestTopicBot({
          bot_id: 101,
          state_name: 'THINKING',
          boot_epoch: 50,
          presence_seq: 11,
          active_conv_id: 5001,
          active_turn_id: 7001,
          lease_expire_ms: 20_000,
        }),
      ).toBe(true);
      // Reactive entry reference did NOT change (0 Svelte invalidation!)
      expect(presenceStore.byBot[101]).toBe(bot101EntryBefore);
      expect(presenceStore.byBot[102]).toBe(bot102EntryBefore);
      expect(presenceStore.byBot).toBe(rootRefBefore);

      // Out-of-order seq=10 is STILL dropped via rawByBot (which recorded seq=11)!
      expect(
        presenceStore.ingestTopicBot({
          bot_id: 101,
          state_name: 'IDLE',
          boot_epoch: 50,
          presence_seq: 10,
        }),
      ).toBe(false);
      expect(presenceStore.get(101).state).toBe('THINKING');

      // Semantic change on bot 101 updates ONLY byBot[101], never touching root ref or bot 102
      expect(
        presenceStore.ingestTopicBot({
          bot_id: 101,
          state_name: 'IDLE',
          boot_epoch: 50,
          presence_seq: 12,
        }),
      ).toBe(true);
      expect(presenceStore.byBot).toBe(rootRefBefore);
      expect(presenceStore.get(101).state).toBe('IDLE');
      expect(presenceStore.byBot[102]).toBe(bot102EntryBefore);
    });

    it('buffers semantic presence changes while document.hidden===true and flushes once on visible (wired in app-lifecycle)', () => {
      presenceStore.ingestTopicBot({
        bot_id: 201,
        state_name: 'IDLE',
        boot_epoch: 10,
        presence_seq: 1,
      });
      const beforeEntry = presenceStore.byBot[201];

      let hiddenFlag = true;
      const desc = Object.getOwnPropertyDescriptor(document, 'hidden');
      Object.defineProperty(document, 'hidden', { configurable: true, get: () => hiddenFlag });

      const unsub = mountAppLifecycle({
        coordinator: {
          syncProjectData: vi.fn(async () => {}),
          bootstrapCoreData: vi.fn(async () => {}),
          scheduleSyncAppliedRefresh: vi.fn(),
          startCoreConnections: vi.fn(),
          markPushStarted: vi.fn(),
          dispose: vi.fn(),
        },
        needsInitialPair: true,
        getAppEl: () => undefined,
        getActiveProjId: () => 1,
        onToggleSidebar: vi.fn(),
        onOpenWorkbenchTab: vi.fn(),
        onApplyResponsiveWidth: vi.fn(),
        onWindowHiddenChange: vi.fn(),
      });

      // Hidden semantic transition is buffered — ZERO reactive mutation while hidden
      presenceStore.ingestTopicBot({
        bot_id: 201,
        state_name: 'THINKING',
        boot_epoch: 10,
        presence_seq: 2,
        active_conv_id: 6001,
      });
      expect(presenceStore.byBot[201]).toBe(beforeEntry);
      expect(presenceStore.get(201).state).toBe('IDLE');

      // Become visible -> single flush applies latest buffered state
      hiddenFlag = false;
      document.dispatchEvent(new Event('visibilitychange'));
      expect(presenceStore.get(201).state).toBe('THINKING');
      expect(presenceStore.get(201).activeConvId).toBe(6001);

      unsub();
      if (desc) Object.defineProperty(document, 'hidden', desc);
      else Reflect.deleteProperty(document, 'hidden');
    });

    it('eliminates Object.values(streamStore.byConv) full scans in HomeTaskBoard/HomeBotStrip/BotDynamicTab while keeping active stream projection intact', async () => {
      const files = [
        'src/shells/wide/home/home_task_board_helpers.ts',
        'src/shells/wide/home/HomeBotStrip.svelte',
        'src/components/workbench/workbench/BotDynamicTab.svelte',
      ];
      for (const rel of files) {
        const src = await readUiSource(rel);
        expect(src).not.toContain('Object.values(streamStore.byConv)');
      }

      const bot = normalizeBot({
        id: 301,
        proj_id: 30,
        name: 'OverviewBot',
        vendor: 'agy',
        model: 'gemini-4-neon-high',
      });
      clusterStore.nodes = [
        {
          deviceId: 'desktop-win-01-REMOTE',
          name: 'desktop-win-01',
          platform: 'windows',
          osLabel: 'Windows',
          rttMs: 12,
          remoteControlAllowed: true,
          online: true,
          isPrimary: false,
          isLocal: false,
          roleTier: ROLE_TIER.WORKSTATION,
          deviceFormFactor: 'desktop',
          botCap: 'harness_ready',
          harnessCaps: { agy: { enabled: true } },
          isMetered: false,
          isManaged: true,
          scopeMask: 0x07,
        },
      ];
      workspaceStore.projects = [normalizeProject({ id: 30, name: 'P30', work_dir: '/p30', manager_bot_id: 301 })];
      workspaceStore.bots = [bot];
      tasksStore.tasks = [];
      chatStore.conversations = [
        { id: 3001, projId: 30, title: 'OverviewBot', isGroup: false, dissolved: false, memberBotIds: [301], unreadCount: 0, pinned: false },
      ];
      routerStore.projId = 30;
      routerStore.convId = 3001;

      streamStore.setVisibleConv(3001, true);
      streamStore.ingestStreamDelta({
        conv_id: 3001,
        bot_id: 301,
        turn_id: 77,
        turn_uid: 'turn_77',
        kind: 'text',
        delta: 'Working on task board projection',
      });

      expect(streamStore.activeBotPhase[301]).toBe('STREAMING');
      expect(streamStore.getActiveConvIdForBot(301)).toBe(3001);

      const board = buildHomeTaskBoardData(30);
      expect(board.running.some((r) => r.bot?.id === 301 && r.kind === 'stream')).toBe(true);

      const strip = render(HomeBotStrip, {
        projId: 30,
        projName: 'P30',
        bots: [bot],
        onOpenBotConv: vi.fn(),
      });
      expect(strip.container.textContent).toContain('OverviewBot');
      strip.unmount();

      vi.spyOn(rpcClient, 'call').mockResolvedValue({});
      const dyn = render(BotDynamicTab, { projId: 30, bot });
      expect(dyn.container.textContent).toContain('生成回复');
      dyn.unmount();
    });
  });

  describe('3) P2 #27571: controlOnly (iPad) removes residual "本机" wording in Tools/MCP/VoiceASR', () => {
    it('replaces "本机" copy with primary/core wording when isControlOnlyHost() is true', async () => {
      (window as unknown as { bfHost?: unknown }).bfHost = {
        platform: 'ios',
        roleTier: 3,
        isControlOnly: true,
        isTouchTablet: true,
      };
      mockRpcTransport(async (req) => {
        if (req.method === 'voice.asr.config.get') {
          return {
            ok: true,
            result: { enabled: true, mode: 'local', endpoint_url: 'http://192.168.1.7:8765/v1/audio/transcriptions' },
          };
        }
        return { ok: true, result: { items: [] } };
      });

      const toolsView = render(ToolsPluginsPane, { projId: null });
      expect(toolsView.container.textContent).toContain('导入主设备配置');
      expect(toolsView.container.textContent).not.toContain('导入本机配置');
      toolsView.unmount();

      const mcpEmptyView = render(McpConnectionsSection, {
        mcpList: [],
        onUpdateMcp: vi.fn(),
      });
      expect(screen.getByTestId('mcp-connections-empty').textContent).toContain('从主设备导入');
      expect(screen.getByTestId('mcp-connections-empty').textContent).not.toContain('本机');
      mcpEmptyView.unmount();

      const mcpItemView = render(McpConnectionsSection, {
        mcpList: [
          {
            id: 'm1',
            name: 'core-git',
            transport: 'stdio',
            command: 'npx',
            args: ['-y', 'git'],
            source: 'local',
            projId: 'all',
            scope: 'global',
            enabled: true,
          },
        ],
        onUpdateMcp: vi.fn(),
      });
      expect(mcpItemView.container.textContent).toContain('核心 MCP');
      expect(mcpItemView.container.textContent).not.toContain('本机 MCP');
      mcpItemView.unmount();

      const asrView = render(VoiceAsrSettingsCard);
      await waitFor(() => {
        expect(asrView.container.textContent).toContain('支持主设备、局域网或云端');
        expect(asrView.container.textContent).toContain('当前生效代理：当前连接电脑');
      });
      expect(asrView.container.textContent).not.toContain('支持本机');
      expect(asrView.container.textContent).not.toContain('可填本机');
      expect(asrView.container.textContent).not.toContain('本机');
      asrView.unmount();
    });
  });
});

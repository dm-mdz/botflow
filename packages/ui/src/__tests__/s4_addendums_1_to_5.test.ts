import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { mountAppLifecycle } from '../app/app_lifecycle';
import { findActiveStreamForBot, resolveBotStatusDisplay } from '../lib/bot_status';
import { rpcClient } from '../rpc/client';
import { catalogStore, type HarnessDiagItem } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { fetchProjectConversationsRpc } from '../bindings/chat_history';
import { clusterStore, normalizeClusterNode } from '../bindings/cluster.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore, type BotPresenceEntry } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import ComposerStopButton from '../components/chat/ComposerStopButton.svelte';
import { isComposerConvStreaming } from '../components/chat/composer_selection';
import MessageBubble from '../components/chat/MessageBubble.svelte';

async function readTextFile(relPathFromTestFile: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: URL, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(new URL(relPathFromTestFile, import.meta.url), 'utf-8');
}

function makeBot(overrides: Partial<BotItem> = {}): BotItem {
  return {
    id: 101,
    projId: 1,
    groupId: null,
    name: 'Coder',
    role: 'dev',
    vendor: 'codex',
    model: 'gpt-5',
    reasoningTier: 'medium',
    permMode: 'workspace-write',
    isManager: false,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'primary-mac-01',
    bindEpoch: 1,
    extraDirs: [],
    ...overrides,
  };
}

function makePresence(overrides: Partial<BotPresenceEntry> = {}): BotPresenceEntry {
  return {
    botId: 101,
    state: 'IDLE',
    bootEpoch: 1,
    activeConvId: null,
    activeTurnId: null,
    turnUid: '',
    execDeviceId: '',
    canStop: false,
    leaseExpireMs: 0,
    waitKind: '',
    errorSummary: '',
    presenceSeq: 1,
    ...overrides,
  };
}

function makeDiag(overrides: Partial<HarnessDiagItem> = {}): HarnessDiagItem {
  return {
    vendor: 'codex',
    installed: false,
    ready: false,
    unauthenticated: false,
    loggedIn: false,
    enabled: false,
    version: '',
    binPath: '',
    status: 'missing',
    ...overrides,
  };
}

describe('S4 #26061 Addendums #1-#5 Regression Suite', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    cleanup();
    streamStore.clearVisibleConvOverride();
    streamStore.setDocumentHidden(false);
    document.documentElement.classList.remove('bf-doc-hidden', 'bf-window-hidden');
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    streamStore.clearVisibleConvOverride();
    streamStore.setDocumentHidden(false);
    document.documentElement.classList.remove('bf-doc-hidden', 'bf-window-hidden');
  });

  describe('Addendum #1A (P1-FE-1): activeBotPhase O(1) map & hidden-window throttling', () => {
    it('maintains coarse activeBotPhase reference across steady streaming deltas and reads in O(1)', () => {
      streamStore.setVisibleConv(501, true);
      streamStore.beginOptimisticSend(501, { botId: 101 });

      expect(streamStore.activeBotPhase[101]).toBe('THINKING');
      expect(findActiveStreamForBot(101)?.phase).toBe('thinking');

      // Transition to streaming text updates coarse phase once.
      streamStore.ingestStreamDelta({
        conv_id: 501,
        bot_id: 101,
        turn_id: 11,
        turn_uid: 'turn_11',
        kind: 'text',
        delta: 'Hello ',
      });
      expect(streamStore.activeBotPhase[101]).toBe('STREAMING');
      const stablePhaseMapRef = streamStore.activeBotPhase;

      // Steady deltas and heartbeats MUST NOT replace activeBotPhase object reference.
      for (let i = 0; i < 10; i += 1) {
        streamStore.ingestStreamDelta({
          conv_id: 501,
          bot_id: 101,
          turn_id: 11,
          turn_uid: 'turn_11',
          kind: 'text',
          delta: `chunk-${i} `,
        });
      }
      streamStore.ingestStreamDelta({
        conv_id: 501,
        bot_id: 101,
        turn_id: 11,
        turn_uid: 'turn_11',
        kind: 'heartbeat',
      });
      expect(streamStore.activeBotPhase).toBe(stablePhaseMapRef);
      expect(findActiveStreamForBot(101)?.phase).toBe('streaming');

      // Terminal clears bot from activeBotPhase.
      streamStore.finishConv(501, { turnId: 11, turnUid: 'turn_11' });
      expect(streamStore.activeBotPhase[101]).toBeUndefined();
      expect(findActiveStreamForBot(101)).toBeNull();
    });

    it('defers non-visible byConv reactive mutations while document is hidden and reconciles on visible', () => {
      const rpcSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({ active: false });
      streamStore.setVisibleConv(501, true);
      streamStore.setDocumentHidden(true);

      const beforeRef = streamStore.byConv;
      streamStore.enqueueStreamDelta({
        conv_id: 502,
        bot_id: 202,
        turn_id: 22,
        turn_uid: 'turn_22',
        kind: 'thinking',
        delta: 'hidden bg thinking',
      });
      // Non-visible update deferred while hidden: zero reactive byConv mutation.
      expect(streamStore.byConv).toBe(beforeRef);
      expect(streamStore.byConv[502]).toBeUndefined();

      // Becoming visible flushes deferred state in a single reconcile.
      streamStore.setDocumentHidden(false);
      expect(streamStore.byConv[502]?.active).toBe(true);
      expect(streamStore.byConv[502]?.lightweightOnly).toBe(true);
      expect(streamStore.activeBotPhase[202]).toBe('THINKING');
      expect(rpcSpy).not.toHaveBeenCalled();
    });

    it('toggles html.bf-doc-hidden on visibilitychange and pauses avatar CSS animations', async () => {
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

      try {
        expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(true);
        hiddenFlag = false;
        document.dispatchEvent(new Event('visibilitychange'));
        expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
      } finally {
        unsub();
        if (desc) Object.defineProperty(document, 'hidden', desc);
        else Reflect.deleteProperty(document, 'hidden');
      }

      const css = await readTextFile('../components/common/bot_avatar.css');
      expect(css).toContain('html.bf-doc-hidden .bf-avatar-stage *');
      expect(css).toContain('animation-play-state: paused !important;');
    });
  });

  describe('Addendum #1B (P1-FE-2): Linux Follower remote idle bot status', () => {
    it('does NOT mark remote online idle bot as 未安装 when local catalog lacks vendor CLI', () => {
      clusterStore.status.localDeviceId = 'linux-host-01-linux';
      clusterStore.nodes = [
        normalizeClusterNode(
          { device_id: 'linux-host-01-linux', name: 'linux-host-01', online: true, isLocal: true },
          'primary-mac-01',
          'linux-host-01-linux',
        ),
        normalizeClusterNode(
          { device_id: 'primary-mac-01', name: 'MacMini', online: true, harnesses: [] },
          'primary-mac-01',
          'linux-host-01-linux',
        ),
      ];
      // Local Linux Follower does NOT have codex installed
      catalogStore.lastRefreshedAt = Date.now();
      catalogStore.harnessDiag = {
        codex: makeDiag({ vendor: 'codex', ready: false, installed: false, status: 'missing' }),
      };

      const remoteBot = makeBot({ id: 301, vendor: 'codex', execDeviceId: 'primary-mac-01' });
      const res = resolveBotStatusDisplay(remoteBot);
      expect(res.status).toBe('idle');
      expect(res.title).toBe('就绪在线');

      // Local bot on linux-host-01-linux still accurately reports uninstalled
      const localBot = makeBot({ id: 302, vendor: 'codex', execDeviceId: 'linux-host-01-linux' });
      expect(resolveBotStatusDisplay(localBot).status).toBe('uninstalled');
    });

    it('reports offline when remote exec node is offline and uninstalled when remote harnesses explicitly exclude vendor', () => {
      clusterStore.status.localDeviceId = 'linux-host-01-linux';
      clusterStore.nodes = [
        normalizeClusterNode(
          { device_id: 'mac-offline', name: 'MacOffline', online: false },
          'mac-offline',
          'linux-host-01-linux',
        ),
        normalizeClusterNode(
          {
            device_id: 'mac-explicit',
            name: 'MacExplicit',
            online: true,
            harnesses: [{ vendor: 'claude', enabled: true }, { vendor: 'codex', enabled: false }],
          },
          'mac-explicit',
          'linux-host-01-linux',
        ),
      ];

      expect(resolveBotStatusDisplay(makeBot({ id: 303, execDeviceId: 'mac-offline' })).status).toBe(
        'offline',
      );
      expect(
        resolveBotStatusDisplay(makeBot({ id: 304, vendor: 'codex', execDeviceId: 'mac-explicit' }))
          .status,
      ).toBe('uninstalled');
      expect(
        resolveBotStatusDisplay(
          makeBot({ id: 305, vendor: 'claude', execDeviceId: 'mac-explicit' }),
        ).status,
      ).toBe('idle');
    });
  });

  describe('Addendum #2 (BF-639-D): cancelled message without abort_reason shows stop chip and 0 continue buttons', () => {
    it('renders stopChipLabel="已停止" and zero continue buttons for cancelled aborted message with empty abortReason', () => {
      prefsStore.setLanguage('zh-CN');
      const bot = makeBot({ id: 401 });
      workspaceStore.bots = [bot];
      presenceStore.byBot = { 401: makePresence({ botId: 401, state: 'IDLE' }) };

      const cancelledMsg: ChatTimelineMsg = {
        key: 'msg:9001',
        id: 9001,
        convId: 601,
        convSeq: 2,
        senderRole: 'assistant',
        senderBotId: 401,
        senderName: 'Coder',
        content: 'partial output',
        status: 'CANCELLED' as unknown as ChatTimelineMsg['status'],
        msgStatus: 'aborted',
        cancelled: true,
        aborted: true,
        abortReason: '',
        streaming: false,
        createdAtMs: Date.now(),
        normalizedTools: [],
      };
      chatStore.messagesByConv = { 601: [cancelledMsg] };

      const { queryByTestId } = render(MessageBubble, {
        props: {
          msg: cancelledMsg,
          isLatestAssistantInConv: true,
        },
      });

      const stopChip = queryByTestId('msg-stop-chip-9001');
      expect(stopChip).not.toBeNull();
      expect(stopChip?.textContent?.trim()).toBe('已停止');
      expect(queryByTestId('msg-continue-btn-9001')).toBeNull();
    });
  });

  describe('Addendum #3 (iPad Follower P0 Stream Guard): 3s-throttled single-flight 5929 self-heal', () => {
    it('throttles single-flight 5929 resume to 3s for visible inactive conv and skips background/active convs', async () => {
      vi.useFakeTimers();
      vi.setSystemTime(new Date('2026-12-20T03:00:00Z'));
      const rpcSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({ active: false });

      streamStore.setVisibleConv(701, true);

      // Background conv is rejected (0 RPC)
      expect(streamStore.requestVisibleBusySelfHealResume(702)).toBe(false);
      expect(rpcSpy).not.toHaveBeenCalled();

      // Visible inactive conv fires once immediately, then throttled for 3s
      expect(streamStore.requestVisibleBusySelfHealResume(701)).toBe(true);
      expect(streamStore.requestVisibleBusySelfHealResume(701)).toBe(false);
      expect(rpcSpy).toHaveBeenCalledTimes(1);
      expect(rpcSpy).toHaveBeenCalledWith('chat.stream.resume', { conv_id: 701 });

      // Flush in-flight promise and advance 3s cooldown -> fires 2nd single-flight 5929
      await vi.advanceTimersByTimeAsync(3000);
      expect(streamStore.requestVisibleBusySelfHealResume(701)).toBe(true);
      expect(rpcSpy).toHaveBeenCalledTimes(2);

      // Once stream becomes active locally, self-heal stops (0 RPC)
      streamStore.beginOptimisticSend(701, { botId: 101 });
      await vi.advanceTimersByTimeAsync(5000);
      expect(streamStore.requestVisibleBusySelfHealResume(701)).toBe(false);
      expect(rpcSpy).toHaveBeenCalledTimes(2);
    });
  });

  describe('Addendum #4 (P1 Follower Stop Button + P2 iPad Table Clip)', () => {
    it('treats remote Follower THINKING/TOOL_CALLING/STREAMING/STARTING presence with canStop=false as streaming', () => {
      for (const state of ['STARTING', 'THINKING', 'TOOL_CALLING', 'STREAMING'] as const) {
        expect(
          isComposerConvStreaming({
            convId: 801,
            streamState: null,
            presenceEntry: makePresence({
              botId: 101,
              state,
              canStop: false,
              activeConvId: null,
              activeTurnId: 0,
            }),
          }),
        ).toBe(true);
      }
      // Different convId is NOT treated as streaming here
      expect(
        isComposerConvStreaming({
          convId: 801,
          streamState: null,
          presenceEntry: makePresence({
            botId: 101,
            state: 'THINKING',
            canStop: false,
            activeConvId: 999,
          }),
        }),
      ).toBe(false);
    });

    it('renders ComposerStopButton for Follower THINKING with canStop=false and sends clean { conv_id, bot_id } when turnId=0', async () => {
      const rpcSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({});
      presenceStore.byBot = {
        101: makePresence({
          botId: 101,
          state: 'THINKING',
          canStop: false,
          activeConvId: null,
          activeTurnId: 0,
        }),
      };

      const { getByTestId } = render(ComposerStopButton, {
        props: { convId: 801, botId: 101 },
      });
      const btn = getByTestId('composer-stop-btn');
      await fireEvent.click(btn);
      expect(rpcSpy).toHaveBeenCalledWith('agent.turn.cancel', { conv_id: 801, bot_id: 101 });
    });

    it('enforces horizontal scroll container styles for markdown tables to prevent iPad right-edge clipping', async () => {
      const bubbleCss = await readTextFile('../components/chat/message_bubble.css');
      const safeMd = await readTextFile('../components/common/SafeMarkdown.svelte');
      expect(bubbleCss).toMatch(/\.bf-md-table-wrap[\s\S]*display:\s*block;[\s\S]*max-width:\s*100%;[\s\S]*overflow-x:\s*auto;/);
      expect(safeMd).toMatch(/\.bf-md-table-wrap[\s\S]*display:\s*block;[\s\S]*max-width:\s*100%;[\s\S]*overflow-x:\s*auto;/);
    });
  });

  describe('Addendum #5 (BF-629): chat_conv_ops conv.id deduplication across project switches', () => {
    it('deduplicates cross-project dm_bot retaining original proj_id when switching ProjA -> ProjB', async () => {
      const prevConvs = [
        {
          id: 500,
          projId: 1,
          title: 'Cross-Project DM',
          kind: 'dm_bot',
          isGroup: false,
          dissolved: false,
          pinned: false,
          memberBotIds: [10, 20],
        },
        {
          id: 501,
          projId: 1,
          title: 'ProjA Only',
          kind: 'direct',
          isGroup: false,
          dissolved: false,
          pinned: false,
          memberBotIds: [10],
        },
      ];

      vi.spyOn(rpcClient, 'call').mockResolvedValueOnce({
        items: [
          {
            id: 500,
            proj_id: 1,
            title: 'Cross-Project DM',
            kind: 'dm_bot',
            cross_project: true,
            last_msg_ms: 1700000000000,
            bots: [10, 20],
          },
          {
            id: 600,
            proj_id: 2,
            title: 'ProjB Direct',
            kind: 'direct',
            bots: [30],
          },
        ],
      });

      const { all, projList } = await fetchProjectConversationsRpc(2, false, prevConvs);
      const ids = all.map((c) => c.id);
      expect(ids.filter((id) => id === 500)).toHaveLength(1);
      expect(ids).toEqual([501, 500, 600]);
      expect(projList.map((c) => c.id)).toEqual([500, 600]);
    });
  });
});

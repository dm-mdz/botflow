import { cleanup, render } from '@testing-library/svelte';
import { flushSync, tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { createAppCoreCoordinator, mountAppLifecycle } from '../app-lifecycle';
import {
  resolveBotStatusDisplay,
  resolveUnifiedTurnPhaseLabel,
} from '../lib/bot-status';
import { clientDiagRing } from '../lib/client-diag-ring';
import {
  computeMonotonicElapsedMs,
  getHostClockOffsetMs,
  isHostClockCalibrated,
  observeHostServerClock,
  resetHostServerClock,
  resolveStreamLocalAnchorStartMs,
} from '../lib/server-clock';
import { rpcClient } from '../rpc/client';
import { WS_HELLO_TIMEOUT_MS } from '../rpc/ws_hello_guard';
import { chatStore } from '../stores/chat.svelte';
import { controlPrimaryRedirector } from '../stores/control_primary_redirector.svelte';
import { presenceStore } from '../stores/presence.svelte';
import { routerStore } from '../stores/router.svelte';
import { streamStore, type TurnStreamState } from '../stores/stream.svelte';
import { applyImmediatePayloadToState } from '../stores/stream_event_apply';
import { isSameTurnIdentity, resolveOrCreateTurnStreamState } from '../stores/stream_metrics';
import { mergeResumeSnapshotItems } from '../stores/stream_transitions';
import { deriveCoarseBotPhase } from '../stores/stream_visibility';
import { tasksStore } from '../stores/tasks.svelte';
import { workspaceStore, type BotItem } from '../stores/workspace.svelte';
import TurnProcessPanel from '../view/chat/TurnProcessPanel.svelte';
import {
  buildHomeTaskBoardData,
  formatTurnPhaseSummary,
} from '../view/home/home-task-board-helpers';
import HomeBotStrip from '../view/home/HomeBotStrip.svelte';
import HomeTaskBoard from '../view/home/HomeTaskBoard.svelte';

function makeBot(id: number, projId: number, name: string, dmConvId = 0): BotItem {
  return {
    id,
    projId,
    groupId: null,
    name,
    role: 'dev',
    vendor: 'codex',
    model: 'gpt-5',
    reasoningTier: 'medium',
    permMode: 'default',
    isManager: false,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'dev_mac',
    bindEpoch: 1,
    extraDirs: [],
    dmConvId,
  };
}

function makeStream(overrides: Partial<TurnStreamState> & { convId: number }): TurnStreamState {
  return {
    turnId: 0,
    turnUid: '',
    botId: 101,
    activeMsgId: 0,
    activeConvSeq: 0,
    active: true,
    optimistic: false,
    phase: 'thinking',
    phaseLabel: '',
    startedAtMs: 0,
    lastHeartbeatMs: 0,
    plan: [],
    contextUsed: 0,
    contextSize: 0,
    contextRatio: 0,
    ttftMs: 0,
    tps: 0,
    cacheHitRate: 0,
    ...overrides,
  };
}

describe('BF-673 (Dual-Domain Cross-Device Clock) + BF-674 (Sync / R1 / ws_hello / HomeBoard)', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    vi.useRealTimers();
    clientDiagRing.reset();
    resetHostServerClock();
    streamStore.resetForHostSwitch();
    presenceStore.clearLocalClearedOnReconnect();
    presenceStore.byBot = {};
    presenceStore.setDocumentHidden(false);
    streamStore.setDocumentHidden(false);
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    tasksStore.tasks = [];
    tasksStore.decisions = [];
    workspaceStore.bots = [];
    workspaceStore.projects = [];
    routerStore.activePane = 'home';
    routerStore.projId = 10;
    routerStore.convId = 0;
    controlPrimaryRedirector.reset();
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    rpcClient.disconnectPush();
    delete window.bfHost;
  });

  it('DT1: strict dual-domain clock isolation (Mac 0s + linux-host-01 +66s concurrent 0 cross-pollution, desktop-win-01 -4s host cal, legacy elapsed_ms, smooth & reset)', () => {
    const localNow = 1_760_000_100_000;
    vi.spyOn(Date, 'now').mockReturnValue(localNow);

    // 1. Calibrate direct connected host (desktop-win-01 -4s) via top-level sample
    expect(observeHostServerClock(localNow - 4_000, localNow)).toBe(true);
    expect(isHostClockCalibrated()).toBe(true);
    expect(getHostClockOffsetMs()).toBe(-4_000);
    expect(clientDiagRing.snapshot().some((e) => e.ev === 'CLK_SYNC')).toBe(true);

    // 2. Concurrent interleaved streams: Mac (0s skew, running 12s) + linux-host-01 (+66s skew, running 25s)
    const resumed = mergeResumeSnapshotItems(
      {},
      [
        {
          conv_id: 301,
          bot_id: 1,
          turn_id: 10,
          turn_uid: 'turn_mac',
          phase: 'thinking',
          turn_started_ms: localNow - 12_000,
          server_now_ms: localNow,
        },
        {
          conv_id: 302,
          bot_id: 2,
          turn_id: 0,
          turn_uid: 'turn_ppc',
          phase: 'thinking',
          turn_started_ms: localNow + 66_000 - 25_000,
          server_now_ms: localNow + 66_000,
        },
      ],
      () => {},
    );
    expect(localNow - (resumed.nextMap[301]?.startedAtMs ?? 0)).toBe(12_000);
    expect(localNow - (resumed.nextMap[302]?.startedAtMs ?? 0)).toBe(25_000);
    // Global connected-host offset MUST remain -4000ms (0 pollution from linux-host-01 +66s stream item!)
    expect(getHostClockOffsetMs()).toBe(-4_000);

    // 3. Legacy core without server_now_ms anchors via elapsed_ms
    const legacy = resolveStreamLocalAnchorStartMs({
      turnStartedMs: 0,
      itemServerNowMs: 0,
      elapsedMs: 18_500,
      localNowMs: localNow,
    });
    expect(localNow - legacy.startedAtMs).toBe(18_500);
    expect(legacy.hasAuthoritativeStart).toBe(true);

    // 4. Small jitter (<2s) smooths monotonically; >=2s hard realigns; reset clears calibration
    const smoothed = resolveStreamLocalAnchorStartMs({
      turnStartedMs: localNow - 11_400,
      itemServerNowMs: localNow,
      existingAnchorMs: localNow - 12_000,
      existingAuthoritative: true,
      sameTurn: true,
      localNowMs: localNow,
    });
    expect(smoothed.startedAtMs).toBe(localNow - 11_850);
    expect(computeMonotonicElapsedMs(localNow - 11_500, localNow, 12_000)).toBe(12_000);
    expect(computeMonotonicElapsedMs(localNow - 5_000, localNow, 12_000)).toBe(5_000);

    resetHostServerClock();
    expect(isHostClockCalibrated()).toBe(false);
    expect(getHostClockOffsetMs()).toBe(0);
  });

  it('DT2: R1 sameExecHost accepts Follower IDLE with empty execDeviceId, clears deferredHiddenByBot on reconnect, and drops state=null noise frames', () => {
    // 1. Remote Mac host reports THINKING with high bootEpoch
    expect(
      presenceStore.ingestTopicBot({
        bot_id: 9,
        presence_seq: 500,
        boot_epoch: 1_797_778_428_701,
        exec_device_id: 'dev_mac',
        state: 'THINKING',
        active_conv_id: 55,
      }),
    ).toBe(true);
    expect(presenceStore.get(9).state).toBe('THINKING');

    // Follower sends IDLE with empty exec_device_id and lower boot_epoch -> MUST NOT be dropped!
    expect(
      presenceStore.ingestTopicBot({
        bot_id: 9,
        presence_seq: 10,
        boot_epoch: 1_797_778_113_789,
        exec_device_id: '',
        state: 'IDLE',
      }),
    ).toBe(true);
    expect(presenceStore.get(9).state).toBe('IDLE');
    expect(presenceStore.get(9).execDeviceId).toBe('');

    // Both-empty execDeviceId still preserves strict monotonic order
    expect(
      presenceStore.ingestTopicBot({
        bot_id: 9,
        presence_seq: 5,
        boot_epoch: 1_797_778_113_789,
        exec_device_id: '',
        state: 'THINKING',
      }),
    ).toBe(false);
    expect(presenceStore.get(9).state).toBe('IDLE');

    // 2. Hidden tab queues stale high seq=7282 -> reconnect clears deferredHiddenByBot & watermarks
    presenceStore.setDocumentHidden(true);
    presenceStore.ingestTopicBot({
      bot_id: 9,
      presence_seq: 7282,
      boot_epoch: 1_797_778_428_701,
      exec_device_id: 'dev_ppc',
      state: 'STREAMING',
    });
    presenceStore.clearLocalClearedOnReconnect();
    presenceStore.setDocumentHidden(false);
    expect(presenceStore.get(9).state).toBe('IDLE'); // stale deferred seq=7282 never replayed!
    expect(clientDiagRing.snapshot().some((e) => e.ev === 'PRES_WATERMARK_RESET')).toBe(true);

    // New primary starts at seq=1 -> accepted immediately!
    expect(
      presenceStore.ingestTopicBot({
        bot_id: 9,
        presence_seq: 1,
        boot_epoch: 100,
        exec_device_id: 'dev_ppc',
        state: 'THINKING',
      }),
    ).toBe(true);
    expect(presenceStore.get(9).state).toBe('THINKING');

    // 3. state=null && state_name=null noise frame strictly dropped
    expect(
      presenceStore.ingestTopicBot({
        bot_id: 9,
        presence_seq: 99,
        state: null,
        conv_id: 0,
      }),
    ).toBe(false);
    expect(presenceStore.get(9).state).toBe('THINKING');
  });

  it('DT3: cold-start backgroundOnly 5929 protects chatStore, host switch resets stream caches, tablet resume overrides hidden, and ws_hello_guard enforces auth + 5s timeout', async () => {
    // (1) bootstrapCoreData in activePane='home' hydrates 7 streams lightweight without dumping into chatStore
    routerStore.activePane = 'home';
    const streams7 = Array.from({ length: 7 }, (_, i) => ({
      conv_id: 700 + i,
      bot_id: 800 + i,
      turn_id: i + 1,
      turn_uid: `tu_${i + 1}`,
      phase: 'thinking',
      reply_text: `secret_body_${i}`,
      active: true,
    }));
    const rpcSpy = vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'chat.snapshot') return { projects: [{ id: 10, name: 'P' }], bots: [], server_now_ms: Date.now() };
      if (method === 'chat.stream.resume') return { active_streams: streams7, server_now_ms: Date.now() };
      return { items: [], accounts: [], nodes: [], convs: [] };
    });
    const coord = createAppCoreCoordinator({ onSyncedProject: () => {} });
    await coord.bootstrapCoreData();
    expect(rpcSpy).toHaveBeenCalledWith('chat.stream.resume', {});
    expect(Object.keys(streamStore.byConv)).toHaveLength(7);
    expect(streamStore.byConv[700]?.lightweightOnly).toBe(true);
    expect(streamStore.byConv[700]?.needsHydrate).toBe(true);
    expect(streamStore.activeBotPhase[800]).toBe('THINKING');
    expect(chatStore.getMessages(700)).toHaveLength(0);
    coord.dispose();

    // (2) resetForHostSwitch clears hot/cold/activeBotPhase completely
    streamStore.resetForHostSwitch();
    expect(Object.keys(streamStore.byConv)).toHaveLength(0);
    expect(Object.keys(streamStore.activeBotPhase)).toHaveLength(0);
    expect(streamStore.getActiveConvIdForBot(800)).toBe(0);

    // (3) iPad bf-tablet-resume overrides transient document.hidden=true and flushes presence
    const hiddenDesc = Object.getOwnPropertyDescriptor(Document.prototype, 'hidden');
    Object.defineProperty(document, 'hidden', { configurable: true, get: () => true });
    let lastHidden = true;
    const stopLifecycle = mountAppLifecycle({
      coordinator: coord,
      needsInitialPair: true,
      getAppEl: () => undefined,
      getActiveProjId: () => 10,
      onToggleSidebar: () => {},
      onOpenWorkbenchTab: () => {},
      onApplyResponsiveWidth: () => {},
      onWindowHiddenChange: (h) => {
        lastHidden = h;
      },
    });
    expect(lastHidden).toBe(true);
    presenceStore.ingestTopicBot({ bot_id: 50, presence_seq: 1, state: 'THINKING' });
    expect(presenceStore.get(50).state).toBe('IDLE'); // held while hidden
    window.dispatchEvent(new Event('bf-tablet-resume'));
    expect(lastHidden).toBe(false);
    expect(presenceStore.get(50).state).toBe('THINKING'); // flushed immediately on resume
    stopLifecycle();
    if (hiddenDesc) Object.defineProperty(Document.prototype, 'hidden', hiddenDesc);
    else delete (document as unknown as Record<string, unknown>).hidden;

    // (4) ws_hello_guard: defers wsOpenListeners until ok:true, blocks on ok:false, enforces 5000ms timeout
    vi.useFakeTimers();
    const origWs = globalThis.WebSocket;
    const sockets: FakeSocket[] = [];
    class FakeSocket {
      static OPEN = 1;
      static CONNECTING = 0;
      static CLOSING = 2;
      static CLOSED = 3;
      readyState = 1;
      sent: string[] = [];
      closed = false;
      onopen: (() => void) | null = null;
      onmessage: ((ev: { data: string }) => void) | null = null;
      onclose: ((ev: { code?: number; reason?: string }) => void) | null = null;
      onerror: (() => void) | null = null;
      send(d: string): void { this.sent.push(d); }
      close(): void { this.closed = true; this.readyState = 3; }
      constructor() { sockets.push(this); }
    }
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeSocket as unknown as typeof WebSocket;
    const openEvents: boolean[] = [];
    const offOpen = rpcClient.onWsOpen((isReconn) => openEvents.push(isReconn));
    try {
      // Case A: ok:false rejects without firing wsOpenListeners
      rpcClient.connectPush();
      const s1 = sockets[0]!;
      s1.onopen?.();
      expect(openEvents).toHaveLength(0);
      const h1 = JSON.parse(s1.sent[0]!) as { id: number };
      s1.onmessage?.({ data: JSON.stringify({ id: h1.id, ok: false }) });
      expect(s1.closed).toBe(true);
      expect(openEvents).toHaveLength(0);

      // Case B: 5000ms timeout closes socket and logs WS_HELLO_TIMEOUT
      rpcClient.reconnectNow();
      const s2 = sockets[1]!;
      s2.onopen?.();
      vi.advanceTimersByTime(WS_HELLO_TIMEOUT_MS + 10);
      expect(s2.closed).toBe(true);
      expect(openEvents).toHaveLength(0);
      expect(clientDiagRing.snapshot().some((e) => e.ev === 'WS_HELLO_TIMEOUT')).toBe(true);

      // Case C: ok:true fires wsOpenListeners exactly once and records WS_HELLO_OK
      rpcClient.reconnectNow();
      const s3 = sockets[2]!;
      s3.onopen?.();
      const h3 = JSON.parse(s3.sent[0]!) as { id: number };
      s3.onmessage?.({ data: JSON.stringify({ id: h3.id, ok: true }) });
      s3.onmessage?.({ data: JSON.stringify({ id: h3.id, ok: true }) });
      expect(openEvents).toEqual([false]);
      expect(clientDiagRing.snapshot().some((e) => e.ev === 'WS_HELLO_OK')).toBe(true);
    } finally {
      offOpen();
      rpcClient.disconnectPush();
      (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = origWs;
    }
  });

  it('DT4: HomeBoard presence fallback & 0 quasi-polling, unified status labels, TOOL_CALLING coarse phase, and turn_id=0 turn_uid isolation', async () => {
    const bot1 = makeBot(101, 10, '开发A', 1001);
    const bot2 = makeBot(102, 10, '开发B', 1002);
    const bot3 = makeBot(103, 10, '开发C', 1003);
    workspaceStore.bots = [bot1, bot2, bot3];

    // 1. Presence-only busy bot (no Topic 5 stream) appears in HomeTaskBoard running list
    presenceStore.ingestTopicBot({ bot_id: 101, presence_seq: 1, state: 'THINKING' });
    // 2. Two turn_id=0 streams with distinct turn_uid never collide
    const sA = makeStream({ convId: 1002, botId: 102, turnId: 0, turnUid: 'tu_remote_a', phase: 'tool_calling' });
    const sB = makeStream({ convId: 1003, botId: 103, turnId: 0, turnUid: 'tu_remote_b', phase: 'working_silent' });
    streamStore.byConv = { 1002: sA, 1003: sB };
    streamStore.activeBotPhase = {
      102: deriveCoarseBotPhase(sA),
      103: deriveCoarseBotPhase(sB),
    };
    expect(deriveCoarseBotPhase(sA)).toBe('TOOL_CALLING');
    expect(deriveCoarseBotPhase(sB)).toBe('THINKING');
    expect(isSameTurnIdentity(0, 'tu_remote_a', 0, 'tu_remote_b')).toBe(false);
    expect(isSameTurnIdentity(0, 'tu_remote_a', 0, 'tu_remote_a')).toBe(true);

    // resolveOrCreateTurnStreamState keeps distinct turn_id=0 turn_uid separate
    const fresh = resolveOrCreateTurnStreamState({
      existing: sA,
      convId: 1002,
      turnId: 0,
      turnUid: 'tu_remote_c',
      botId: 102,
      defaultActive: true,
      resetIfInactive: true,
      now: Date.now(),
    });
    expect(fresh.turnUid).toBe('tu_remote_c');

    // explicit phase='thinking' wins over stale content
    chatStore.messagesByConv = {
      1003: [
        {
          id: 50,
          convId: 1003,
          convSeq: 1,
          senderRole: 'assistant',
          senderBotId: 103,
          senderName: '开发C',
          content: '已有历史正文',
          status: 'SENT',
          msgStatus: 'streaming',
          createdAtMs: Date.now(),
        },
      ],
    };
    expect(resolveUnifiedTurnPhaseLabel('thinking', false, true)).toBe('思考中');
    expect(formatTurnPhaseSummary(sB)).toBe('思考中');

    // HomeBotStrip: working_silent + STREAMING presence shows unified '思考中' left & '' right (0 contradiction, BF-496 busy preserved!)
    presenceStore.ingestTopicBot({ bot_id: 103, presence_seq: 1, state: 'STREAMING' });
    expect(resolveBotStatusDisplay(bot3).status).toBe('busy');
    // TOOL_CALLING stream refines IDLE/STREAMING title to '调用工具中'
    presenceStore.ingestTopicBot({ bot_id: 102, presence_seq: 1, state: 'STREAMING' });
    expect(resolveBotStatusDisplay(bot2)).toEqual({ status: 'busy', title: '调用工具中' });
    const spyGetActiveForStrip = vi.spyOn(streamStore, 'getActiveConvIdForBot').mockImplementation((bid) => (bid === 103 ? 1003 : 0));
    const strip = render(HomeBotStrip, {
      projId: 10,
      projName: 'P',
      bots: [bot3],
      section: 'active',
      onOpenBotConv: () => {},
    });
    expect(strip.getByTestId('home-bot-work-103').textContent).toContain('思考中');
    expect(strip.getByTestId('home-bot-work-103').textContent).not.toContain('进行中');
    expect(strip.getByTestId('home-bot-work-progress-103').textContent?.trim()).toBe('');
    strip.unmount();
    spyGetActiveForStrip.mockRestore();

    // HomeTaskBoard includes presence-only bot1 + distinct turn_uid stream keys
    const spyGetActive = vi.spyOn(streamStore, 'getActiveConvIdForBot').mockImplementation((bid) => (bid === 102 ? 1002 : bid === 103 ? 1003 : 0));
    const board = buildHomeTaskBoardData(10);
    expect(board.running.map((r) => r.key)).toEqual(['stream:tu_remote_a', 'stream:tu_remote_b', 'presence:101']);
    spyGetActive.mockRestore();

    // Mounting HomeTaskBoard triggers at most 1 one-shot 5929; rapid presence updates trigger 0 extra 5929!
    const resumeSpy = vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(0);
    const htb = render(HomeTaskBoard, { projId: 10, onOpenBotConv: () => {} });
    flushSync();
    await tick();
    expect(resumeSpy).toHaveBeenCalledTimes(1);
    expect(resumeSpy).toHaveBeenCalledWith(undefined, { backgroundOnly: true });
    for (let i = 2; i <= 10; i += 1) {
      presenceStore.ingestTopicBot({ bot_id: 101, presence_seq: i, state: i % 2 === 0 ? 'TOOL_CALLING' : 'THINKING' });
      flushSync();
    }
    await tick();
    expect(resumeSpy).toHaveBeenCalledTimes(1);
    htb.unmount();
  });

  it('DT5: authoritative (turn_started_ms, server_now_ms) overwrites local optimistic start and TurnProcessPanel renders aligned seconds', async () => {
    const localNow = 1_760_000_200_000;
    vi.spyOn(Date, 'now').mockReturnValue(localNow);

    // Local optimistic start was 66s skewed; server says turn started 14s ago on linux-host-01 (+66s clock)
    const optimisticCur = makeStream({
      convId: 901,
      botId: 101,
      active: true,
      optimistic: true,
      startedAtMs: localNow,
      hasAuthoritativeStart: false,
    });
    const { next } = applyImmediatePayloadToState(
      optimisticCur,
      {
        kind: 'phase',
        phase: 'thinking',
        turn_started_ms: localNow + 66_000 - 14_000,
        server_now_ms: localNow + 66_000,
      },
      localNow,
    );
    expect(next.hasAuthoritativeStart).toBe(true);
    expect(localNow - (next.startedAtMs ?? 0)).toBe(14_000);

    const view = render(TurnProcessPanel, {
      status: 'streaming',
      phase: 'thinking',
      startedAt: next.startedAtMs,
    });
    await tick();
    expect(view.container.textContent).toContain('14');
  });
});

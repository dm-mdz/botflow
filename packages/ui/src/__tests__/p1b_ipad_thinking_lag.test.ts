import { cleanup, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { createAppCoreCoordinator, mountAppLifecycle } from '../app/app_lifecycle';
import { ROLE_TIER } from '@botflow/core/protocol';
import { resolveBotStatusDisplay } from '../lib/bot_status';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { catalogStore, normalizeHarnessDiagItem } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { startReconnectReconcile } from '../bindings/reconnect_reconcile';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { StreamDeltaBatcher } from '../bindings/stream_batcher';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import ChatPane from '../components/chat/ChatPane.svelte';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';
import { dispatchChatComposerSend } from '../components/chat/bot_perspective';
import { parseThoughtParagraphs } from '../components/chat/thought_format';
import { resolveBotLiveStatus } from '../components/common/bot_poke_lines';
import { mockRpcTransport } from './test_harness';

describe('P1-B: iPad thinking-status half-beat lag root-cause fixes', () => {
  const CONV_ID = 64801;
  const BOT_ID = 86886;
  const origHost = window.bfHost;

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    mockRpcTransport(null);
    window.bfHost = origHost;
    document.documentElement.classList.remove('bf-window-hidden');
    streamStore.clearConv(CONV_ID);
    presenceStore.byBot = {};
    catalogStore.harnessDiag = {};
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    clusterStore.nodes = [];
    pushRouter.resetSeqs();
  });

  it('B1: optimistic send immediately transitions resolveBotStatusDisplay and BotAvatar live status to thinking on frame 0 and clears cleanly on rollback', () => {
    const bot = normalizeBot({
      id: BOT_ID,
      proj_id: 1,
      name: 'iPadBot',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      is_manager: true,
    });
    catalogStore.harnessDiag = {
      agy: normalizeHarnessDiagItem({
        vendor: 'agy',
        status: 'ok',
        logged_in: true,
        installed: true,
        path: '/bin/agy',
      }),
    };
    catalogStore.lastRefreshedAt = Date.now();
    presenceStore.byBot = {};

    expect(resolveBotStatusDisplay(bot).status).toBe('idle');
    expect(resolveBotLiveStatus(BOT_ID, 'idle')).toBe('idle');

    streamStore.beginOptimisticSend(CONV_ID, { botId: BOT_ID });
    expect(resolveBotStatusDisplay(bot).status).toBe('thinking');
    expect(resolveBotLiveStatus(BOT_ID, 'idle')).toBe('thinking');

    // Rollback (RPC error or offline-queued) returns immediately to idle
    streamStore.clearOptimistic(CONV_ID);
    expect(resolveBotStatusDisplay(bot).status).toBe('idle');
    expect(resolveBotLiveStatus(BOT_ID, 'idle')).toBe('idle');
  });

  it('B2: first thinking/text delta via enqueueStreamDelta commits synchronously on frame 0 while steady-state deltas still batch', () => {
    vi.useFakeTimers();
    streamStore.enqueueStreamDelta({
      conv_id: CONV_ID,
      turn_id: 901,
      turn_uid: 'turn_p1b_1',
      bot_id: BOT_ID,
      kind: 'thinking',
      delta: '首帧思考',
    });

    // Synchronous — zero rAF or 80ms batcher wait on first thinking transition
    const afterFirst = streamStore.getHot(CONV_ID);
    expect(afterFirst?.active).toBe(true);
    expect(afterFirst?.phase).toBe('thinking');
    expect(resolveBotLiveStatus(BOT_ID, 'idle')).toBe('thinking');

    // Subsequent same-phase thinking chunk uses batcher (does not regress BF-623 1-rAF batching)
    streamStore.enqueueStreamDelta({
      conv_id: CONV_ID,
      turn_id: 901,
      turn_uid: 'turn_p1b_1',
      bot_id: BOT_ID,
      kind: 'thinking',
      delta: '后续思考',
    });
    expect(streamStore.getHot(CONV_ID)?.phase).toBe('thinking');

    // Subsequent text deltas preserve BF-623 single-rAF batching and flush cleanly to streaming/busy
    streamStore.enqueueStreamDelta({
      conv_id: CONV_ID,
      turn_id: 901,
      turn_uid: 'turn_p1b_1',
      bot_id: BOT_ID,
      kind: 'text',
      delta: '首字输出',
    });
    streamStore.flushPending(CONV_ID);
    expect(streamStore.getHot(CONV_ID)?.phase).toBe('streaming');
    expect(resolveBotLiveStatus(BOT_ID, 'idle')).toBe('busy');
  });

  it('B3: on iPad host, window.blur while visible does NOT add bf-window-hidden or freeze TurnProcessPanel thinking timer', async () => {
    vi.useFakeTimers();
    window.bfHost = { isControlOnly: true, hostPlatform: 'ipad', windowChromeStyle: 'linux' };
    let hiddenFlag = false;
    const coordinator = createAppCoreCoordinator({ onSyncedProject: () => {} });
    const dispose = mountAppLifecycle({
      coordinator,
      needsInitialPair: true,
      getAppEl: () => undefined,
      getActiveProjId: () => 1,
      onToggleSidebar: () => {},
      onOpenWorkbenchTab: () => {},
      onApplyResponsiveWidth: () => {},
      onWindowHiddenChange: (h) => { hiddenFlag = h; },
    });

    const startedAt = Date.now();
    const view = render(TurnProcessPanel, {
      status: 'streaming',
      phase: 'thinking',
      reasoning: '思考中内容',
      startedAt,
      convId: CONV_ID,
    });

    window.dispatchEvent(new Event('blur'));
    await tick();
    expect(hiddenFlag).toBe(false);
    expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(false);

    vi.advanceTimersByTime(3100);
    await tick();
    expect(view.container.textContent).toContain('3s');

    view.unmount();
    dispose();
  });

  it('B4: bf-tablet-resume immediately triggers WS foreground nudge + snapshot/stream reconcile, and tablet shell wires native resume + pooled URLSession', async () => {
    window.bfHost = { isControlOnly: true, hostPlatform: 'ipad', windowChromeStyle: 'linux' };
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'BF', work_dir: '/repo', manager_bot_id: BOT_ID })];
    routerStore.projId = 1;
    routerStore.convId = CONV_ID;

    const calledMethods: string[] = [];
    mockRpcTransport(async (req) => {
      calledMethods.push(req.method);
      if (req.method === 'chat.snapshot') return { ok: true, result: { projects: [], bots: [], presences: [] } };
      if (req.method === 'chat.stream.resume') return { ok: true, result: { active: false, active_streams: [] } };
      return { ok: true, result: { items: [], tasks: [] } };
    });

    const nudgeSpy = vi.spyOn(rpcClient, 'nudgeOnForeground');
    const stop = startReconnectReconcile();
    window.dispatchEvent(new CustomEvent('bf-tablet-resume', { detail: { tsMs: Date.now() } }));
    await new Promise((r) => setTimeout(r, 20));
    stop();

    expect(nudgeSpy).toHaveBeenCalledWith({ forceProbe: true });
    expect(calledMethods).toContain('chat.snapshot');
    expect(calledMethods).toContain('chat.stream.resume');
    nudgeSpy.mockRestore();

    // Verify tablet_shell native bridge & Swift foreground/pooled-session wiring
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    const shimJs = fsMod.readFileSync('../../clients/mobile_shells/bridge/bf_mobile_host_shim.js', 'utf8');
    const appSwift = fsMod.readFileSync('../../clients/mobile_shells/ios/BotFlowTabletApp.swift', 'utf8');
    const vcSwift = fsMod.readFileSync('../../clients/mobile_shells/ios/TabletWebViewController.swift', 'utf8');

    expect(shimJs).toContain('__bfTabletDidBecomeActive');
    expect(shimJs).toContain('bf-tablet-resume');
    expect(appSwift).toContain('notifyForegroundResume()');
    expect(vcSwift).toContain('func notifyForegroundResume()');
    expect(vcSwift).toContain('makePooledEphemeralSession');
    expect(vcSwift).toContain('httpMaximumConnectionsPerHost');
    expect(vcSwift).not.toContain('defer { session.invalidateAndCancel() }');
  });

  it('B5: dispatchChatComposerSend enters optimistic THINKING at 0ms before model-sync RTT and rolls back cleanly on sync error', async () => {
    const bot = normalizeBot({
      id: BOT_ID,
      proj_id: 1,
      name: 'SyncBot',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      reasoning_tier: 'high',
      perm_mode: 'default',
      is_manager: true,
    });
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'BF', work_dir: '/repo', manager_bot_id: BOT_ID })];
    workspaceStore.bots = [bot];
    const conv = {
      id: CONV_ID,
      projId: 1,
      title: 'SyncBot',
      isGroup: false,
      dissolved: false,
      memberBotIds: [BOT_ID],
      unreadCount: 0,
      pinned: false,
    };
    chatStore.conversations = [conv];

    let releaseUpdate!: () => void;
    let sawOptimisticDuringUpdate = false;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.bot.update') {
        sawOptimisticDuringUpdate =
          streamStore.getHot(CONV_ID)?.optimistic === true &&
          resolveBotStatusDisplay(bot).status === 'thinking';
        await new Promise<void>((r) => {
          releaseUpdate = r;
        });
        return { ok: false, error: { code: -1, name: 'ERR_SYNC', message: 'sync failed' } };
      }
      return { ok: true, result: {} };
    });

    const sendPromise = dispatchChatComposerSend({
      projId: 1,
      conv,
      primaryBot: bot,
      payload: {
        convId: CONV_ID,
        text: '测试提前乐观态',
        vendor: 'agy',
        model: 'gemini-4-neon-medium',
        tier: 'medium',
      },
    });
    await new Promise((r) => setTimeout(r, 5));
    expect(sawOptimisticDuringUpdate).toBe(true);
    releaseUpdate();
    const res = await sendPromise;
    expect(res.ok).toBe(false);
    expect(streamStore.getHot(CONV_ID)?.active ?? false).toBe(false);
  });

  it('B6: StreamDeltaBatcher leadingEdge flushes first chunk synchronously then coalesces burst; parseThoughtParagraphs caches; TurnProcessPanel ignores window.blur', async () => {
    vi.useFakeTimers();
    const flushes: string[] = [];
    const batcher = new StreamDeltaBatcher(
      (_cid, batch) => {
        flushes.push(batch.thinkingAppend || batch.textAppend);
      },
      { leadingEdge: true, leadingCooldownMs: 16, hiddenIntervalMs: 80 },
    );
    batcher.enqueue(CONV_ID, 'thinking', '首包', { turn_id: 1, bot_id: BOT_ID }, 1000, 1);
    expect(flushes).toEqual(['首包']);
    batcher.enqueue(CONV_ID, 'thinking', '连发1', { turn_id: 1, bot_id: BOT_ID }, 1004, 1);
    batcher.enqueue(CONV_ID, 'thinking', '连发2', { turn_id: 1, bot_id: BOT_ID }, 1008, 1);
    expect(flushes).toEqual(['首包']);
    batcher.flushConvNow(CONV_ID);
    expect(flushes).toEqual(['首包', '连发1连发2']);
    batcher.dispose();

    const rawThought = '**步骤一**\n读取 `stream.ts`\n\n**步骤二**\n分析根因';
    const firstParsed = parseThoughtParagraphs(rawThought);
    const secondParsed = parseThoughtParagraphs(rawThought);
    expect(secondParsed).toBe(firstParsed);
    const extended = parseThoughtParagraphs(`${rawThought}\n继续补充`);
    expect(extended.length).toBeGreaterThanOrEqual(firstParsed.length);

    // On touch tablet hosts, window.blur must not freeze TurnProcessPanel timer while visible (desktop keeps ANOM-13 CPU guard)
    window.bfHost = { isControlOnly: true, hostPlatform: 'ipad', windowChromeStyle: 'linux' };
    const view = render(TurnProcessPanel, {
      status: 'streaming',
      phase: 'thinking',
      reasoning: '平板失焦不冻表',
      startedAt: Date.now(),
      convId: CONV_ID,
    });
    window.dispatchEvent(new Event('blur'));
    await tick();
    vi.advanceTimersByTime(2100);
    await tick();
    expect(view.container.textContent).toContain('2s');
    view.unmount();
  });

  it('B7 (BF-630): cross-host Follower snapshot order, unsequenced seq=0 relay, cross-host execDeviceId bootEpoch, and remote-exec ChatPane resume', async () => {
    // 1. workspaceStore.applySnapshot applies presences BEFORE active_streams so stale IDLE never kills hydrated active stream
    workspaceStore.applySnapshot({
      projects: [{ id: 1, name: 'BF', work_dir: '/repo', manager_bot_id: BOT_ID }],
      bots: [{ id: BOT_ID, proj_id: 1, name: '总监·mac', vendor: 'agy', model: 'gemini-4-neon-high', exec_device_id: 'primary-mac-01' }],
      presences: [{ bot_id: BOT_ID, state_name: 'IDLE', boot_epoch: 5000, presence_seq: 10, exec_device_id: 'desktop-win-01' }],
      active_streams: [
        { conv_id: CONV_ID, turn_id: 88, turn_uid: 'turn_remote_88', bot_id: BOT_ID, active: true, phase: 'thinking', thinking: '跨机思考中' },
      ],
    });
    expect(streamStore.getHot(CONV_ID)?.active).toBe(true);
    expect(presenceStore.get(BOT_ID).state).toBe('THINKING');

    // 2. Cross-host execDeviceId change accepts remote execution host presence even if its bootEpoch < Follower's bootEpoch
    presenceStore.byBot = {};
    presenceStore.ingestTopicBot({
      bot_id: BOT_ID,
      state_name: 'IDLE',
      boot_epoch: 9000,
      presence_seq: 50,
      exec_device_id: 'desktop-win-01',
    });
    expect(
      presenceStore.ingestTopicBot({
        bot_id: BOT_ID,
        state_name: 'THINKING',
        boot_epoch: 1000,
        presence_seq: 1,
        exec_device_id: 'primary-mac-01',
        active_conv_id: CONV_ID,
      }),
    ).toBe(true);
    expect(presenceStore.get(BOT_ID).state).toBe('THINKING');
    expect(presenceStore.get(BOT_ID).execDeviceId).toBe('primary-mac-01');

    // 3. pushRouter does not drop unsequenced seq=0 relayed frames after higher sequenced push
    const received: Record<string, unknown>[] = [];
    const unsub = pushRouter.onTopic(TOPICS.TOPIC_TURN_STREAM, (p) => received.push(p));
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_TURN_STREAM, seq: 10, payload: { conv_id: CONV_ID, kind: 'thinking', delta: 'a' } });
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_TURN_STREAM, seq: 0, payload: { conv_id: CONV_ID, kind: 'thinking', delta: 'b' } });
    unsub();
    expect(received.map((r) => r.delta)).toEqual(['a', 'b']);

    // 4. Remote-execution bot on Follower proactively calls chat.stream.resume even when presence is IDLE
    streamStore.clearConv(CONV_ID);
    presenceStore.byBot = {};
    clusterStore.nodes = [
      {
        deviceId: 'desktop-win-01',
        name: 'desktop-win-01',
        osLabel: 'Windows',
        deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.WORKSTATION,
        online: true,
        rttMs: 1,
        isLocal: true,
        isPrimary: false,
        remoteControlAllowed: true,
        platform: 'win32',
        harnessCaps: {},
      },
      {
        deviceId: 'primary-mac-01',
        name: 'primary-mac-01',
        osLabel: 'macOS',
        deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.WORKSTATION,
        online: true,
        rttMs: 2,
        isLocal: false,
        isPrimary: true,
        remoteControlAllowed: true,
        platform: 'darwin',
        harnessCaps: {},
      },
    ];
    chatStore.conversations = [
      { id: CONV_ID, projId: 1, title: '总监·mac', isGroup: false, dissolved: false, memberBotIds: [BOT_ID], unreadCount: 0, pinned: false },
    ];
    let resumeCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') return { ok: true, result: { items: [] } };
      if (req.method === 'chat.stream.resume') {
        resumeCalls += 1;
        return { ok: true, result: { active: false } };
      }
      return { ok: true, result: {} };
    });
    const pane = render(ChatPane, { convId: CONV_ID, projId: 1 });
    await tick();
    await Promise.resolve();
    expect(resumeCalls).toBeGreaterThanOrEqual(1);
    pane.unmount();
  });
});

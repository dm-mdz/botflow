import { cleanup, render } from '@testing-library/svelte';
import { flushSync, tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { createAppCoreCoordinator } from '../app/app_lifecycle';
import { rpcClient } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { secondClock } from '../bindings/second_clock.svelte';
import { HEARTBEAT_RESUME_COOLDOWN_MS, streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';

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
    execDeviceId: 'dev_local',
    bindEpoch: 1,
    extraDirs: [],
    dmConvId,
  };
}

describe('BF-652 (Cross-Device Decision/Todo Sync) + BF-670 (Shared 1s Clock & Zero ChatPane setInterval)', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    vi.useRealTimers();
    todosStore.items = [];
    tasksStore.tasks = [];
    tasksStore.decisions = [];
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    streamStore.resetForHostSwitch();
    presenceStore.clearLocalClearedOnReconnect();
    presenceStore.byBot = {};
    routerStore.activePane = 'home';
    routerStore.projId = 0;
    routerStore.convId = 0;
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
  });

  it('DT-652-1: decision_todo_answered evicts pending todos (by todo_id or decision_id/uid), and bootstrapCoreData + sync_applied reconcile unarchived project decisions', async () => {
    todosStore.items = [
      {
        id: 'td_101',
        projId: 11,
        convId: 101,
        botId: 201,
        kind: 'decision',
        title: '决策 A',
        detail: '',
        status: 'pending',
        decisionId: 71,
        decisionUid: 'dec_71',
        createdAtMs: Date.now(),
      },
      {
        id: 'td_102',
        projId: 11,
        convId: 101,
        botId: 201,
        kind: 'decision',
        title: '决策 B',
        detail: '',
        status: 'pending',
        decisionId: 72,
        decisionUid: 'dec_72',
        createdAtMs: Date.now(),
      },
    ];

    // 1. Evict by todo_id via decision_todo_answered
    todosStore.ingestTodoPush({ event: 'decision_todo_answered', todo_id: 'td_101' });
    expect(todosStore.items.map((t) => t.id)).toEqual(['td_102']);

    // 2. Evict by decision_id/decision_uid without todo_id via decision_todo_answered (S3 R2 tip)
    todosStore.ingestTodoPush({
      event: 'decision_todo_answered',
      decision_id: 72,
      decision_uid: 'dec_72',
    });
    expect(todosStore.items).toHaveLength(0);

    // 3. bootstrapCoreData() & scheduleSyncAppliedRefresh() reconcile todos + unarchived project decisions
    vi.useFakeTimers();
    vi.spyOn(rpcClient, 'call').mockResolvedValue({ items: [], projects: [], bots: [], nodes: [], convs: [] });
    vi.spyOn(workspaceStore, 'loadSnapshot').mockImplementation(async () => {
      workspaceStore.projects = [
        { id: 11, projUid: 'p11', name: 'Active1', description: '', workspacePath: '/a', archived: false, managerBotId: null, stages: [], homeModulesOrder: [] },
        { id: 12, projUid: 'p12', name: 'Archived', description: '', workspacePath: '/b', archived: true, managerBotId: null, stages: [], homeModulesOrder: [] },
        { id: 13, projUid: 'p13', name: 'Active2', description: '', workspacePath: '/c', archived: false, managerBotId: null, stages: [], homeModulesOrder: [] },
      ];
    });
    const todoRefSpy = vi.spyOn(todosStore, 'refresh').mockResolvedValue();
    const decRefSpy = vi.spyOn(tasksStore, 'refreshDecisions').mockResolvedValue();

    const coord = createAppCoreCoordinator({ onSyncedProject: () => {} });
    await coord.bootstrapCoreData();
    expect(todoRefSpy).toHaveBeenCalledTimes(1);
    expect(decRefSpy).toHaveBeenCalledTimes(1);
    expect(decRefSpy).toHaveBeenCalledWith([11, 13]);

    // RC4 §3.4: scheduleSyncAppliedRefresh (500ms debounce) refreshes todos + active project (via tasksStore.refresh),
    // without fanning out task.decision.list to inactive background projects on every sync_applied
    todoRefSpy.mockClear();
    decRefSpy.mockClear();
    coord.scheduleSyncAppliedRefresh();
    await vi.advanceTimersByTimeAsync(520);
    expect(todoRefSpy).toHaveBeenCalledTimes(1);
    expect(decRefSpy).not.toHaveBeenCalled();
    coord.dispose();
  });

  it('DT-670-1: SecondClockStore shares 1 setInterval across TurnProcessPanels, pauses when hidden, stops at 0 subscribers, and ChatPane uses bounded setTimeout self-heal', async () => {
    vi.useFakeTimers();
    const baseMs = 1_760_100_000_000;
    vi.setSystemTime(baseMs);
    expect(secondClock.subscriberCount).toBe(0);
    expect(secondClock.isRunning).toBe(false);

    // 2. Idempotent subscribe/unsub & immediate nowMs sync
    vi.setSystemTime(baseMs + 5_000);
    const unsubA = secondClock.subscribe();
    expect(secondClock.nowMs).toBe(baseMs + 5_000);
    expect(secondClock.subscriberCount).toBe(1);
    expect(secondClock.isRunning).toBe(true);
    unsubA();
    unsubA(); // idempotent, count never drops below 0
    expect(secondClock.subscriberCount).toBe(0);
    expect(secondClock.isRunning).toBe(false);

    // 3. Mounting 2 streaming TurnProcessPanels shares exactly 1 setInterval
    const intervalSpy = vi.spyOn(globalThis, 'setInterval');
    const p1 = render(TurnProcessPanel, { status: 'streaming', phase: 'thinking', startedAt: baseMs + 5_000 });
    const p2 = render(TurnProcessPanel, { status: 'streaming', phase: 'thinking', startedAt: baseMs + 5_000 });
    flushSync();
    await tick();
    expect(secondClock.subscriberCount).toBe(2);
    expect(secondClock.isRunning).toBe(true);
    expect(intervalSpy).toHaveBeenCalledTimes(1);

    // Hidden document pauses timer; foreground resumes & syncs nowMs immediately
    const hiddenDesc = Object.getOwnPropertyDescriptor(Document.prototype, 'hidden');
    Object.defineProperty(document, 'hidden', { configurable: true, get: () => true });
    document.dispatchEvent(new Event('visibilitychange'));
    expect(secondClock.isRunning).toBe(false);

    vi.setSystemTime(baseMs + 12_000);
    Object.defineProperty(document, 'hidden', { configurable: true, get: () => false });
    document.dispatchEvent(new Event('visibilitychange'));
    expect(secondClock.isRunning).toBe(true);
    expect(secondClock.nowMs).toBe(baseMs + 12_000);

    // Unmount both panels -> 0 subscribers & 0 active interval
    p1.unmount();
    expect(secondClock.subscriberCount).toBe(1);
    expect(secondClock.isRunning).toBe(true);
    p2.unmount();
    expect(secondClock.subscriberCount).toBe(0);
    expect(secondClock.isRunning).toBe(false);
    if (hiddenDesc) Object.defineProperty(Document.prototype, 'hidden', hiddenDesc);
    else delete (document as unknown as Record<string, unknown>).hidden;

    // 4. ChatPane busy-without-hot-stream self-heal fires initial + bounded [3s, 8s, 15s] retries (BF-684 FE-2; 0 infinite ticks / 0 setInterval)
    const bot = makeBot(401, 20, '助手', 4001);
    workspaceStore.projects = [
      { id: 20, projUid: 'p20', name: 'P20', description: '', workspacePath: '/p20', archived: false, managerBotId: 401, stages: [], homeModulesOrder: [] },
    ];
    workspaceStore.bots = [bot];
    chatStore.conversations = [
      { id: 4001, projId: 20, title: '助手', kind: 'dm_human', isGroup: false, dissolved: false, memberBotIds: [401] },
    ];
    routerStore.activePane = 'chat';
    routerStore.projId = 20;
    routerStore.convId = 4001;
    vi.spyOn(rpcClient, 'call').mockResolvedValue({ items: [], active_streams: [] });
    const healSpy = vi.spyOn(streamStore, 'requestVisibleBusySelfHealResume').mockReturnValue(true);

    presenceStore.ingestTopicBot({ bot_id: 401, presence_seq: 1, state: 'THINKING', active_conv_id: 4001 });
    const pane = render(ChatPane, { projId: 20, convId: 4001, paneVisible: true });
    flushSync();
    await tick();
    expect(healSpy).toHaveBeenCalledTimes(1);

    // Bounded chained setTimeout backoff: +3s -> 2, +8s -> 3, +15s -> 4
    await vi.advanceTimersByTimeAsync(HEARTBEAT_RESUME_COOLDOWN_MS + 50);
    expect(healSpy).toHaveBeenCalledTimes(2);
    await vi.advanceTimersByTimeAsync(8_000);
    expect(healSpy).toHaveBeenCalledTimes(3);
    await vi.advanceTimersByTimeAsync(15_000);
    expect(healSpy).toHaveBeenCalledTimes(4);

    // Advancing another 60s -> MUST NOT fire any more calls (capped at 3 retries, 0 setInterval!)
    await vi.advanceTimersByTimeAsync(60_000);
    expect(healSpy).toHaveBeenCalledTimes(4);
    pane.unmount();
  });
});

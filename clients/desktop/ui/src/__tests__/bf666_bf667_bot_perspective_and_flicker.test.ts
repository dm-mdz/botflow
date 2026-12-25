import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { flushSync, tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { clientDiagRing } from '../lib/client-diag-ring';
import { rpcClient } from '../rpc/client';
import { chatStore, type ChatMessage, type ConversationItem } from '../stores/chat.svelte';
import { fetchProjectConversationsRpc } from '../stores/chat_conv_ops';
import { normalizeConv } from '../stores/chat_normalizers';
import { clusterStore } from '../stores/cluster.svelte';
import { controlPrimaryRedirector } from '../stores/control_primary_redirector.svelte';
import { streamStore, type TurnStreamState } from '../stores/stream.svelte';
import {
  buildInactiveResumeFallbackState,
  createStreamVisibilityTracker,
  isInConnectingGraceWindow,
  updateVisibleConvIds,
} from '../stores/stream_visibility';
import { workspaceStore, type BotItem } from '../stores/workspace.svelte';
import {
  buildBotPerspectiveMessages,
  formatConvDisplayName,
  listBotConvs,
  shouldAlignMessageRight,
} from '../view/chat/bot-perspective';
import {
  hydrateBotPerspectiveHistory,
  loadOlderBotPerspectiveHistory,
  selectBotPerspectiveResumeTargets,
} from '../view/chat/bot-perspective-hydrator';
import {
  buildUnifiedBotTimeline,
  compareUnifiedTimelineEntry,
  pickOldestLoadMoreConvIds,
  resolveBotPerspectiveBadge,
  resolveCrossProjectSenderName,
  type UnifiedTimelineEntry,
} from '../view/chat/bot-perspective-timeline';
import { buildConvTimeline, type ChatTimelineMsg } from '../view/chat/chat-timeline-merge';
import ChatPane from '../view/chat/ChatPane.svelte';
import MessageBubble from '../view/chat/MessageBubble.svelte';
import MessageTimelineBlocks from '../view/chat/MessageTimelineBlocks.svelte';
import TitleBar from '../view/common/TitleBar.svelte';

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
    execDeviceId: 'dev-1',
    bindEpoch: 1,
    extraDirs: [],
    dmConvId,
  };
}

function makeMsg(overrides: Partial<ChatMessage> & { id: number; convId: number; convSeq: number }): ChatMessage {
  return {
    id: overrides.id,
    convId: overrides.convId,
    convSeq: overrides.convSeq,
    senderRole: overrides.senderRole ?? 'assistant',
    senderBotId: overrides.senderBotId,
    senderName: overrides.senderName ?? (overrides.senderRole === 'user' ? 'Owner' : 'Bot'),
    content: overrides.content ?? `msg-${overrides.id}`,
    status: overrides.status ?? 'DISPATCHED',
    queueState: overrides.queueState ?? overrides.status ?? 'DISPATCHED',
    msgStatus: overrides.msgStatus ?? 'done',
    steered: overrides.steered,
    turnId: overrides.turnId,
    turnUid: overrides.turnUid,
    thinking: overrides.thinking,
    blocks: overrides.blocks,
    createdAtMs: overrides.createdAtMs ?? 1_700_000_000_000 + overrides.convSeq * 1000,
  };
}

function makeStream(overrides: Partial<TurnStreamState> & { convId: number }): TurnStreamState {
  return {
    turnId: 1,
    turnUid: 'turn_1',
    botId: 86883,
    activeMsgId: 0,
    activeConvSeq: 0,
    active: true,
    optimistic: false,
    phase: 'connecting',
    phaseLabel: '',
    startedAtMs: 1_700_000_010_000,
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

describe('BF-666 (Unified Bot Timeline) + BF-667 (Connecting Flicker) + TitleBar:48 P2', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    clientDiagRing.reset();
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.hasMoreByConv = {};
    chatStore.loadingOlderByConv = {};
    workspaceStore.bots = [];
    workspaceStore.projects = [];
    streamStore.byConv = {};
    streamStore.telemetryByConv = {};
    clusterStore.status = {
      ...clusterStore.status,
      primaryDeviceName: '',
      localDeviceId: 'ipad-1',
    };
    clusterStore.nodes = [];
    controlPrimaryRedirector.reset();
  });

  afterEach(() => {
    cleanup();
    delete window.bfHost;
  });

  it('T1: parses cross-project dm_bot metadata, deduplicates by conv.id, retains cross-project conv in listBotConvs & resolves peer name', async () => {
    const rawCross = {
      id: 100781,
      conv_uid: 'cv_cross_100781',
      proj_id: 43430,
      kind: 'dm_bot',
      title: 'Bot-86883 <-> 道·主控',
      is_group: false,
      dissolved: false,
      cross_project: true,
      last_seq: 42,
      last_msg_ms: 1_700_000_999_000,
      unread_count: 3,
      member_bot_ids: [86883, 86889],
      members: [
        { bot_id: 86883, name: '研发总监', role_name: 'director', proj_id: 43431, proj_name: 'BotFlow_C' },
        { bot_id: 86889, name: '道·主控', role_name: 'master', proj_id: 43430, proj_name: 'Dao', cross_project: true },
      ],
    };
    const parsed = normalizeConv(rawCross, 43431);
    expect(parsed.crossProject).toBe(true);
    expect(parsed.lastSeq).toBe(42);
    expect(parsed.lastMsgMs).toBe(1_700_000_999_000);
    expect(parsed.unreadCount).toBe(3);
    expect(parsed.members).toHaveLength(2);
    expect(parsed.members?.[1]?.name).toBe('道·主控');
    expect(parsed.members?.[1]?.projName).toBe('Dao');

    // Deduplication across project switches keeps richer members/lastSeq/lastMsgMs
    const rpcSpy = vi.spyOn(rpcClient, 'call').mockResolvedValueOnce({
      items: [
        rawCross,
        { id: 100781, proj_id: 43430, kind: 'dm_bot', title: 'dup', member_bot_ids: [86883, 86889], last_seq: 10 },
        { id: 100500, proj_id: 43431, kind: 'dm_human', title: '研发总监', member_bot_ids: [86883], last_seq: 5, last_msg_ms: 1_700_000_500_000 },
      ],
    });
    const { all } = await fetchProjectConversationsRpc(43431, true, []);
    expect(rpcSpy).toHaveBeenCalledTimes(1);
    expect(all.filter((c) => c.id === 100781)).toHaveLength(1);
    const mergedCross = all.find((c) => c.id === 100781)!;
    expect(mergedCross.lastSeq).toBe(42);
    expect(mergedCross.members).toHaveLength(2);

    // Anchor bot in proj 43431; peer bot 86889 is NOT in workspaceStore.bots (cross-project)
    const director = makeBot(86883, 43431, '研发总监', 100500);
    workspaceStore.bots = [director];
    chatStore.conversations = all;

    const owned = listBotConvs(43431, 86883);
    expect(owned.map((c) => c.id)).toEqual([100781, 100500]);
    expect(formatConvDisplayName(mergedCross, director)).toBe('道·主控 · Dao');
    expect(resolveCrossProjectSenderName(86889, mergedCross, 'Bot')).toBe('道·主控');
  });

  it('T2: strict weak ordering transitivity + BF-653 steered re-anchor + same-ms id>0 before id<=0 + never sorts by cross-conv convSeq', () => {
    const convA: ConversationItem = { id: 98343, projId: 1, title: 'DM', kind: 'dm_human', isGroup: false, dissolved: false, memberBotIds: [42] };
    const convB: ConversationItem = { id: 98344, projId: 2, title: 'Cross', kind: 'dm_bot', isGroup: false, dissolved: false, crossProject: true, memberBotIds: [42, 99] };

    // convA has high convSeq (1228..1230) with BF-653 steered re-anchor (1282128 streaming re-anchored below 1282132)
    const msgsA: ChatMessage[] = [
      makeMsg({ id: 1282127, convId: 98343, convSeq: 1228, senderRole: 'user', createdAtMs: 1_700_000_010_000 }),
      makeMsg({ id: 1282128, convId: 98343, convSeq: 1229, senderRole: 'assistant', senderBotId: 42, msgStatus: 'streaming', turnId: 1379, turnUid: 't1379', createdAtMs: 1_700_000_011_000 }),
      makeMsg({ id: 1282132, convId: 98343, convSeq: 1230, senderRole: 'user', steered: true, createdAtMs: 1_700_000_012_000 }),
    ];
    // convB has low convSeq (1..2) but later/interleaved timestamps, plus same-ms persisted id=100 vs synthetic id=0
    const msgsB: ChatMessage[] = [
      makeMsg({ id: 100, convId: 98344, convSeq: 1, senderRole: 'assistant', senderBotId: 99, createdAtMs: 1_700_000_015_000 }),
    ];
    const streamA = makeStream({ convId: 98343, botId: 42, turnId: 1379, turnUid: 't1379', activeMsgId: 1282128, activeConvSeq: 1229, startedAtMs: 1_700_000_011_000 });
    const streamB = makeStream({ convId: 98344, botId: 42, turnId: 5, activeMsgId: 0, active: true, optimistic: true, startedAtMs: 1_700_000_015_000 });

    chatStore.messagesByConv = { 98343: msgsA, 98344: msgsB };
    streamStore.byConv = { 98343: streamA, 98344: streamB };

    const merged = buildBotPerspectiveMessages([convA, convB], 42);
    // Intra-convA BF-653 order strictly preserved: 1282127 -> 1282132 -> 1282128
    expect(merged.filter((m) => m.convId === 98343).map((m) => m.id)).toEqual([1282127, 1282132, 1282128]);
    // Cross-conv order follows timestamps (convA ~10..12s BEFORE convB 15s), NEVER convSeq (1 < 1228)
    expect(merged.map((m) => `${m.convId}:${m.id}`)).toEqual([
      '98343:1282127',
      '98343:1282132',
      '98343:1282128',
      '98344:100',
      '98344:0',
    ]);

    // Exhaustive transitivity & antisymmetry check on scalar 5-tuple comparator across diverse entries
    const sampleEntries: UnifiedTimelineEntry[] = [
      { msg: merged[0]!, anchorMs: 1000, hasIdRank: 0, idOrMax: 100, convId: 1, intraIdx: 0 },
      { msg: merged[0]!, anchorMs: 1000, hasIdRank: 1, idOrMax: Number.MAX_SAFE_INTEGER, convId: 1, intraIdx: 1 },
      { msg: merged[0]!, anchorMs: 1000, hasIdRank: 0, idOrMax: 100, convId: 2, intraIdx: 0 },
      { msg: merged[0]!, anchorMs: 1000, hasIdRank: 0, idOrMax: 50, convId: 3, intraIdx: 0 },
      { msg: merged[0]!, anchorMs: 1001, hasIdRank: 0, idOrMax: 10, convId: 1, intraIdx: 2 },
      { msg: merged[0]!, anchorMs: 1001, hasIdRank: 1, idOrMax: Number.MAX_SAFE_INTEGER, convId: 2, intraIdx: 1 },
    ];
    for (const a of sampleEntries) {
      expect(compareUnifiedTimelineEntry(a, a)).toBe(0);
      for (const b of sampleEntries) {
        const ab = compareUnifiedTimelineEntry(a, b);
        const ba = compareUnifiedTimelineEntry(b, a);
        expect(Math.sign(ab) + Math.sign(ba)).toBe(0);
        for (const c of sampleEntries) {
          const bc = compareUnifiedTimelineEntry(b, c);
          const ac = compareUnifiedTimelineEntry(a, c);
          if (ab < 0 && bc < 0) expect(ac).toBeLessThan(0);
          if (ab <= 0 && bc <= 0) expect(ac).toBeLessThanOrEqual(0);
        }
      }
    }
    // Cross-conv same-ms id=100 MUST sort ahead of synthetic id=0 even if synthetic is in lower convId
    const direct = buildUnifiedBotTimeline([
      [{ ...merged[4]!, convId: 1, id: 0, createdAtMs: 5000 }],
      [{ ...merged[3]!, convId: 2, id: 100, createdAtMs: 5000 }],
    ]);
    expect(direct.map((m) => m.id)).toEqual([100, 0]);
  });

  it('T3: bounded concurrency<=4 history hydration skips empty convs, caps 5929 resume targets<=3, and drives multi-conv hasMoreTop', async () => {
    const convs: ConversationItem[] = Array.from({ length: 16 }, (_, idx) => {
      const id = 2000 + idx;
      const isEmpty = idx >= 12; // 4 empty convs with lastSeq=0
      return {
        id,
        projId: idx % 2 === 0 ? 1 : 2,
        title: `Conv-${id}`,
        kind: idx === 0 ? 'dm_human' : 'dm_bot',
        isGroup: false,
        dissolved: false,
        lastSeq: isEmpty ? 0 : 10 + idx,
        lastMsgMs: isEmpty ? 0 : 1_700_000_000_000 + idx * 1000,
        memberBotIds: idx === 0 ? [86883] : [86883, 9000 + idx],
      };
    });

    let inFlight = 0;
    let peakConcurrency = 0;
    const callOrder: Array<{ cid: number; limit: number }> = [];

    const res = await hydrateBotPerspectiveHistory(convs, {
      botId: 86883,
      getCachedCount: () => 0,
      hasActiveStream: () => false,
      loadHistory: async (cid, limit) => {
        inFlight += 1;
        peakConcurrency = Math.max(peakConcurrency, inFlight);
        callOrder.push({ cid, limit });
        await new Promise((r) => setTimeout(r, 5));
        inFlight -= 1;
      },
    });

    // 4 empty convs skipped (0 RPC calls), 12 non-empty loaded, peak concurrency <= 4
    expect(res.skippedEmptyConvIds).toEqual([2012, 2013, 2014, 2015]);
    expect(res.loadedConvIds).toHaveLength(12);
    expect(peakConcurrency).toBeGreaterThan(1);
    expect(peakConcurrency).toBeLessThanOrEqual(4);
    // Most recent active conv (2011, highest lastMsgMs) dispatched first
    expect(callOrder[0]?.cid).toBe(2011);
    // dm_human (2000) uses limit=100, dm_bot uses limit=40
    expect(callOrder.find((c) => c.cid === 2000)?.limit).toBe(100);
    expect(callOrder.find((c) => c.cid === 2011)?.limit).toBe(40);

    // 5929 resume targets strictly bounded <= 3 even with 16 convs & multiple active/needsHydrate
    const hotMap = new Map<number, TurnStreamState>([
      [2001, makeStream({ convId: 2001, active: true })],
      [2003, makeStream({ convId: 2003, active: false, needsHydrate: true })],
      [2005, makeStream({ convId: 2005, active: true, backgroundDeferred: true })],
      [2007, makeStream({ convId: 2007, active: true })],
    ]);
    const resumeTargets = selectBotPerspectiveResumeTargets(convs, {
      effectiveConvId: 2000,
      presenceActiveConvId: 2009,
      getHotStream: (cid) => hotMap.get(cid) ?? null,
    });
    expect(resumeTargets.length).toBeLessThanOrEqual(3);
    expect(resumeTargets).toEqual([2001, 2003, 2005]);

    // Multi-conv oldest boundary pagination picks at most 2 convs with hasMoreHistory
    const combined: Array<Pick<ChatTimelineMsg, 'convId'>> = [
      { convId: 2004 },
      { convId: 2002 },
      { convId: 2008 },
      { convId: 2000 },
    ];
    const hasMoreSet = new Set([2002, 2008, 2000]);
    const picked = pickOldestLoadMoreConvIds(convs, combined, (cid) => hasMoreSet.has(cid), 2);
    expect(picked).toEqual([2002, 2008]);
    const loadedCount = await loadOlderBotPerspectiveHistory(picked, async () => 15);
    expect(loadedCount).toBe(30);
  });

  it('T4: first-person right/left alignment, P2-1 strict missing-senderBotId boundary, and clickable Reply/From cross-project badges', async () => {
    const anchorBot = makeBot(86883, 43431, '研发总监', 100500);
    workspaceStore.bots = [anchorBot];
    const dmHuman: ConversationItem = { id: 100500, projId: 43431, title: '研发总监', kind: 'dm_human', isGroup: false, dissolved: false, memberBotIds: [86883] };
    const dmBotCross: ConversationItem = {
      id: 100781,
      projId: 43430,
      title: 'Cross',
      kind: 'dm_bot',
      isGroup: false,
      dissolved: false,
      crossProject: true,
      memberBotIds: [86883, 86889],
      members: [
        { botId: 86883, name: '研发总监', projId: 43431, projName: 'BotFlow_C' },
        { botId: 86889, name: '道·主控', projId: 43430, projName: 'Dao', crossProject: true },
      ],
    };
    const groupConv: ConversationItem = { id: 100900, projId: 43431, title: '核心群', kind: 'named_group', isGroup: true, dissolved: false, memberBotIds: [86883, 86888] };
    chatStore.conversations = [dmHuman, dmBotCross, groupConv];

    // Anchor bot explicit reply -> right
    expect(shouldAlignMessageRight({ senderRole: 'assistant', senderBotId: 86883 }, { perspective: 'bot', perspectiveBotId: 86883, conv: dmBotCross })).toBe(true);
    // P2-1: missing senderBotId aligns right ONLY in dm_human, NEVER in dm_bot or named_group
    expect(shouldAlignMessageRight({ senderRole: 'assistant' }, { perspective: 'bot', perspectiveBotId: 86883, conv: dmHuman })).toBe(true);
    expect(shouldAlignMessageRight({ senderRole: 'assistant' }, { perspective: 'bot', perspectiveBotId: 86883, conv: dmBotCross })).toBe(false);
    expect(shouldAlignMessageRight({ senderRole: 'assistant' }, { perspective: 'bot', perspectiveBotId: 86883, conv: groupConv })).toBe(false);
    // Peer bot & human user -> left
    expect(shouldAlignMessageRight({ senderRole: 'assistant', senderBotId: 86889 }, { perspective: 'bot', perspectiveBotId: 86883, conv: dmBotCross })).toBe(false);
    expect(shouldAlignMessageRight({ senderRole: 'user' }, { perspective: 'bot', perspectiveBotId: 86883, conv: dmHuman })).toBe(false);

    // Directional badges & rendered MessageBubble click -> onSelectSourceConv
    const rightBadge = resolveBotPerspectiveBadge({ srcConv: dmBotCross, anchorBot, alignRight: true });
    const leftBadge = resolveBotPerspectiveBadge({ srcConv: dmBotCross, anchorBot, alignRight: false });
    expect(rightBadge).toEqual({ label: '回复 给 道·主控', crossProjectName: 'Dao' });
    expect(leftBadge).toEqual({ label: '来自 道·主控', crossProjectName: 'Dao' });

    const onSelect = vi.fn();
    const leftMsg: ChatTimelineMsg = {
      key: 'm:701',
      ...makeMsg({ id: 701, convId: 100781, convSeq: 5, senderRole: 'assistant', senderBotId: 86889, senderName: 'Bot', content: '跨项目协同请求' }),
    };
    const { getByTestId } = render(MessageBubble, {
      msg: leftMsg,
      alignRight: false,
      sourceConvTitle: leftBadge!.label,
      sourceConvCrossProj: leftBadge!.crossProjectName,
      onSelectSourceConv: onSelect,
    });
    const bubble = getByTestId('msg-bubble-701');
    expect(bubble.getAttribute('data-align')).toBe('left');
    expect(bubble.getAttribute('data-sender-name')).toBe('道·主控');
    const srcBtn = getByTestId('msg-source-conv-701');
    expect(srcBtn.textContent).toContain('来自 道·主控');
    expect(srcBtn.textContent).toContain('Dao');
    expect(srcBtn.hasAttribute('title')).toBe(false);
    await fireEvent.click(srcBtn);
    expect(onSelect).toHaveBeenCalledWith(100781);
  });

  it('T5: BF-667 blocks 60Hz storm, prevents 0px collapse on empty thinking blocks, enforces 5s grace with immediate release, and eliminates Date.now drift', async () => {
    // (1) Real ChatPane in Bot perspective: 30 streaming chunks trigger 0 extra Effect A/B or setVisibleConvIds calls
    const bot = makeBot(86883, 43431, '总监', 501);
    workspaceStore.bots = [bot];
    workspaceStore.projects = [
      {
        id: 43431,
        projUid: 'p_43431',
        name: 'BotFlow_C',
        description: '',
        workspacePath: '/tmp/ws',
        archived: false,
        managerBotId: 86883,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    chatStore.conversations = [
      { id: 501, projId: 43431, title: '总监', kind: 'dm_human', isGroup: false, dissolved: false, memberBotIds: [86883], lastSeq: 1, lastMsgMs: 1_700_000_000_000 },
      { id: 502, projId: 43431, title: '旧会话', kind: 'dm_bot', isGroup: false, dissolved: true, memberBotIds: [86883, 86888], lastSeq: 0 },
    ];
    chatStore.setPerspective(501, 'bot');
    const rpcSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({ items: [], streams: [] });
    const visSpy = vi.spyOn(streamStore, 'setVisibleConvIds');
    const pane = render(ChatPane, { projId: 43431, convId: 501, paneVisible: true });
    flushSync();
    await tick();
    const initialVisCalls = visSpy.mock.calls.length;
    const initialRpcCalls = rpcSpy.mock.calls.length;
    for (let i = 0; i < 30; i += 1) {
      chatStore.messagesByConv = {
        ...chatStore.messagesByConv,
        501: [makeMsg({ id: 900, convId: 501, convSeq: 1, content: `chunk-${i}`, msgStatus: 'streaming' })],
      };
      flushSync();
    }
    await tick();
    expect(visSpy.mock.calls.length).toBe(initialVisCalls);
    expect(rpcSpy.mock.calls.length).toBe(initialRpcCalls);
    pane.unmount();

    const tracker = createStreamVisibilityTracker();
    const firstDeparted = updateVisibleConvIds(tracker, new Set([501, 502]), true);
    expect(firstDeparted).toEqual([]);
    const prevRef = tracker.visibleConvIds;
    const secondDeparted = updateVisibleConvIds(tracker, new Set([501, 502]), true);
    expect(secondDeparted).toEqual([]);
    expect(tracker.visibleConvIds).toBe(prevRef); // Short-circuited without reallocating

    // (2) MessageBubble does NOT switch to empty MessageTimelineBlocks on whitespace-only thinking block
    const emptyThinkingMsg: ChatTimelineMsg = {
      key: 'opt:501',
      ...makeMsg({
        id: 0,
        convId: 501,
        convSeq: 1,
        senderRole: 'assistant',
        senderBotId: 86883,
        msgStatus: 'streaming',
        content: '',
        blocks: [{ seq: 0, kind: 'thinking', text: '   ' }],
      }),
      streaming: true,
      phase: 'connecting',
    };
    const bubbleView = render(MessageBubble, { msg: emptyThinkingMsg, fallbackBotId: 86883 });
    expect(bubbleView.queryByTestId('msg-timeline-blocks')).toBeNull();
    expect(bubbleView.container.querySelector('.bf-proc')).not.toBeNull();
    cleanup();

    // Direct MessageTimelineBlocks fallback when streaming & segments=[]
    const tlView = render(MessageTimelineBlocks, {
      blocks: [{ seq: 0, kind: 'thinking', text: '   ' }],
      status: 'streaming',
      streaming: true,
      phase: 'thinking',
    });
    expect(tlView.container.querySelector('.bf-proc')).not.toBeNull();
    cleanup();

    // (3) 5s connecting grace window protects active placeholder from empty 5929, releases immediately on !botBusy / terminal / expiry
    const t0 = 1_700_000_100_000;
    const connectingStream = makeStream({
      convId: 501,
      botId: 86883,
      active: true,
      optimistic: false,
      lightweightOnly: true,
      startedAtMs: t0,
    });
    expect(isInConnectingGraceWindow(connectingStream, true, t0 + 2_000)).toBe(true);
    expect(buildInactiveResumeFallbackState(connectingStream, { now: t0 + 2_000, botBusy: true })).toBeNull();
    expect(clientDiagRing.snapshot().some((e) => e.ev === 'GRACE_HOLD')).toBe(true);

    // Immediate release when botBusy becomes false (e.g., presenceStore -> IDLE)
    expect(isInConnectingGraceWindow(connectingStream, false, t0 + 2_000)).toBe(false);
    const releasedOnIdle = buildInactiveResumeFallbackState(connectingStream, { now: t0 + 2_000, botBusy: false });
    expect(releasedOnIdle?.active).toBe(false);

    // Expiry after 5000ms
    expect(isInConnectingGraceWindow(connectingStream, true, t0 + 5_000)).toBe(false);
    const releasedAfterGrace = buildInactiveResumeFallbackState(connectingStream, { now: t0 + 5_000, botBusy: true });
    expect(releasedAfterGrace?.active).toBe(false);

    // Terminal event immediately releases active stream
    streamStore.byConv = { 501: makeStream({ convId: 501, botId: 86883, turnId: 7, active: true, optimistic: true, startedAtMs: t0 }) };
    streamStore.finishConv(501, { turnId: 7, finalMsgId: 999 });
    expect(streamStore.getHot(501)?.active).toBe(false);

    // Presence transition BUSY -> IDLE immediately releases connecting stream; OFFLINE releases even optimistic placeholder
    streamStore.byConv = { 501: makeStream({ convId: 501, botId: 86883, turnId: 8, active: true, optimistic: false, startedAtMs: t0 }) };
    streamStore.reconcileBotNotBusy(86883, 501, 'IDLE', true);
    expect(streamStore.getHot(501)?.active).toBe(false);

    streamStore.byConv = { 501: makeStream({ convId: 501, botId: 86883, turnId: 9, active: true, optimistic: true, startedAtMs: t0 }) };
    streamStore.reconcileBotNotBusy(86883, 501, 'OFFLINE', true);
    expect(streamStore.getHot(501)?.active).toBe(false);

    // (4) Synthetic placeholder createdAtMs is 100% deterministic (zero Date.now() drift)
    const nowSpy = vi.spyOn(Date, 'now');
    nowSpy.mockReturnValue(1_700_000_500_000);
    const baseMsgs = [makeMsg({ id: 10, convId: 501, convSeq: 1, senderRole: 'user', createdAtMs: 1_700_000_200_000 })];
    const zeroStartStream = makeStream({ convId: 501, active: true, startedAtMs: 0, lastHeartbeatMs: 0 });
    const snap1 = buildConvTimeline(baseMsgs, zeroStartStream);
    nowSpy.mockReturnValue(1_700_000_560_000);
    const snap2 = buildConvTimeline(baseMsgs, zeroStartStream);
    expect(snap1[1]?.createdAtMs).toBe(1_700_000_200_001);
    expect(snap2[1]?.createdAtMs).toBe(snap1[1]?.createdAtMs);
  });

  it('T6: TitleBar:48 prefers reactive clusterStore.status.primaryDeviceName when cluster synced, while falling back to getPrimaryDeviceName() pre-handshake', async () => {
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      primaryDeviceName: 'StaleHost',
    };
    clusterStore.status = {
      ...clusterStore.status,
      primaryDeviceId: '',
      primaryDeviceName: '本机',
      localDeviceId: 'ipad-1',
    };
    const tb = render(TitleBar, { connState: 'connected' });
    // Before cluster handshake (primaryDeviceId empty), keeps paired host name instead of '本机'
    expect(tb.container.textContent).toContain('StaleHost');

    // Once cluster status reports authoritative primaryDeviceId + primaryDeviceName, reactive store wins
    clusterStore.status = {
      ...clusterStore.status,
      primaryDeviceId: 'dev_primary_1',
      primaryDeviceName: 'OldPrimary',
      localDeviceId: 'ipad-1',
    };
    flushSync();
    await tick();
    expect(tb.container.textContent).toContain('OldPrimary');
    expect(tb.container.textContent).not.toContain('StaleHost');

    clusterStore.status = {
      ...clusterStore.status,
      primaryDeviceId: 'dev_primary_2',
      primaryDeviceName: 'NewPrimaryMac',
      localDeviceId: 'ipad-1',
    };
    flushSync();
    await tick();
    expect(tb.container.textContent).toContain('NewPrimaryMac');
  });
});

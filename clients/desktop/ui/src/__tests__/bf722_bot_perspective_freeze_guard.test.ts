import { cleanup, fireEvent, render, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore, type ChatMessage, type ConversationItem } from '../stores/chat.svelte';
import {
  ensureProjectDissolvedConvsLoaded,
  resetDissolvedMetaCache,
} from '../stores/chat_conv_ops';
import { CHAT_CONV_HISTORY_LRU_LIMIT } from '../stores/chat_lru';
import { draftsStore } from '../stores/drafts.svelte';
import { presenceStore } from '../stores/presence.svelte';
import { routerStore } from '../stores/router.svelte';
import { streamStore } from '../stores/stream.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import { normalizeBot, normalizeProject } from '../stores/workspace_normalizers';
import * as bp from '../view/chat/bot-perspective';
import {
  BOT_PERSPECTIVE_INITIAL_HYDRATE_CAP,
  BOT_PERSPECTIVE_LOAD_MORE_HYDRATE_BATCH,
  drainPendingBotHydrateBatch,
  hydrateBotPerspectiveHistory,
} from '../view/chat/bot-perspective-hydrator';
import ChatPane from '../view/chat/ChatPane.svelte';
import MessageBubble from '../view/chat/MessageBubble.svelte';
import VirtualMessageList from '../view/chat/VirtualMessageList.svelte';
import type { ChatTimelineMsg } from '../view/chat/chat-timeline-merge';
import { resolvePrevSemanticMsgId } from '../view/chat/message-quote-helpers';
import { isSidebarCollabConv } from '../view/sidebar/sidebar-tree-expand';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function parseParams(req: { bodyBytes: Uint8Array }): Record<string, unknown> {
  const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
    params?: Record<string, unknown>;
  };
  return parsed.params ?? {};
}

function makeRawMsg(convId: number, id: number, seq: number, ts: number, role: 'user' | 'assistant' = 'assistant') {
  return {
    id,
    conv_id: convId,
    conv_seq: seq,
    sender_type: role === 'user' ? 'human' : 'bot',
    sender_bot_id: role === 'assistant' ? 101 : 0,
    sender_name: role === 'user' ? '我' : 'Director',
    body_text: `msg-${convId}-${id}`,
    msg_status: 'done',
    queue_state: 'SENT',
    created_at_ms: ts,
    finished_at_ms: ts + 50,
  };
}

function makeTimelineMsg(id: number, convId: number, role: 'user' | 'assistant' = 'assistant'): ChatTimelineMsg {
  return {
    key: `msg:${id}`,
    id,
    convId,
    convSeq: id,
    senderRole: role,
    senderBotId: role === 'assistant' ? 101 : undefined,
    senderName: role === 'user' ? '我' : 'Director',
    content: `Body #${id}`,
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'done',
    createdAtMs: 1_700_000_000_000 + id * 1000,
    finishedAtMs: 1_700_000_000_050 + id * 1000,
  };
}

function seedDirectorWorkspace(projId = 1, botId = 101, dmConvId = 1001): void {
  const proj = normalizeProject({ id: projId, name: 'BF722Proj', work_dir: '/tmp/p', manager_bot_id: botId });
  const bot = normalizeBot({
    id: botId,
    proj_id: projId,
    name: 'Director',
    role: '一级项目管理',
    vendor: 'claude',
    model: 'claude-sonnet-4-6',
    perm_mode: 'default',
    is_manager: true,
    dm_conv_id: dmConvId,
  });
  workspaceStore.projects = [proj];
  workspaceStore.bots = [bot];
  routerStore.projId = projId;
  routerStore.selectedBotId = botId;
  routerStore.convId = dmConvId;
  routerStore.activePane = 'chat';
}

describe('BF-722 P0 Subtraction: Bot视角 Freeze Guard, Cold-Start Dissolved & S1223-154213 Option A', () => {
  beforeEach(() => {
    resetTestHarness();
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
    presenceStore.byBot = {};
    draftsStore.clearAll();
    resetDissolvedMetaCache();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('B1-A: 35 convs x 50 msgs = 1,750 unique IDs all reachable via cap-16 initial + batch-8 drain with 0 dupes & batched store swaps', async () => {
    const convs: ConversationItem[] = Array.from({ length: 35 }, (_, idx) => {
      const id = 3000 + idx;
      return {
        id,
        projId: 1,
        title: `Conv-${id}`,
        kind: idx === 0 ? 'dm_human' : 'dm_bot',
        isGroup: false,
        dissolved: false,
        lastSeq: 50,
        lastMsgMs: 1_700_000_000_000 + (35 - idx) * 60_000,
        memberBotIds: idx === 0 ? [101] : [101, 200 + idx],
      };
    });
    const convById = new Map(convs.map((c) => [c.id, c]));
    const historyByConv = new Map<number, ChatMessage[]>();
    const allExpectedIds = new Set<number>();

    for (let c = 0; c < 35; c += 1) {
      const cid = 3000 + c;
      const list: ChatMessage[] = [];
      for (let m = 1; m <= 50; m += 1) {
        const msgId = (c + 1) * 1000 + m;
        allExpectedIds.add(msgId);
        list.push({
          id: msgId,
          convId: cid,
          convSeq: m,
          senderRole: m % 2 === 1 ? 'user' : 'assistant',
          senderBotId: m % 2 === 0 ? 101 : undefined,
          senderName: m % 2 === 1 ? '我' : 'Director',
          content: `c${cid}-m${m}`,
          status: 'SENT',
          queueState: 'SENT',
          msgStatus: 'done',
          createdAtMs: 1_700_000_000_000 + c * 100_000 + m * 100,
        });
      }
      historyByConv.set(cid, list);
    }

    let batchCommits = 0;
    const initRes = await hydrateBotPerspectiveHistory(convs, {
      botId: 101,
      getCachedCount: (cid) => chatStore.getMessages(cid).length,
      hasActiveStream: () => false,
      loadHistory: async () => undefined,
      fetchBatchPage: async (cid) => ({ convId: cid, list: historyByConv.get(cid) ?? [], hasMore: false }),
      commitBatch: (entries) => {
        batchCommits += 1;
        chatStore.setConvMessagesBatch(entries);
        chatStore.markRecentBotConvs(entries.map((e) => e.convId));
      },
    });

    expect(initRes.loadedConvIds).toHaveLength(BOT_PERSPECTIVE_INITIAL_HYDRATE_CAP);
    expect(initRes.pendingInitialConvIds).toHaveLength(19);
    // 16 convs committed in 4 waves of 4 (<= 4 swaps instead of 16)
    expect(batchCommits).toBe(4);
    expect(bp.buildBotPerspectiveMessages(convs, 101)).toHaveLength(800);

    // Drain 19 pending cold convs in batches of 8 (8 + 8 + 3)
    let pending = initRes.pendingInitialConvIds;
    const drainedBatchSizes: number[] = [];
    while (pending.length > 0) {
      const drained = await drainPendingBotHydrateBatch(pending, convById, {
        batchSize: BOT_PERSPECTIVE_LOAD_MORE_HYDRATE_BATCH,
        getCachedCount: (cid) => chatStore.getMessages(cid).length,
        loadHistory: async () => undefined,
        fetchBatchPage: async (cid) => ({ convId: cid, list: historyByConv.get(cid) ?? [], hasMore: false }),
        commitBatch: (entries) => {
          chatStore.setConvMessagesBatch(entries);
          chatStore.markRecentBotConvs(entries.map((e) => e.convId));
        },
      });
      drainedBatchSizes.push(drained.loadedConvIds.length);
      pending = drained.remainingConvIds;
    }

    expect(drainedBatchSizes).toEqual([8, 8, 3]);
    const finalTimeline = bp.buildBotPerspectiveMessages(convs, 101);
    const seenIds = new Set(finalTimeline.map((m) => m.id));
    expect(finalTimeline).toHaveLength(1750);
    expect(seenIds.size).toBe(1750);
    for (const id of allExpectedIds) expect(seenIds.has(id)).toBe(true);
  });

  it('S1223-154213 Option A (Race 1): overlapping 5906(true) A-start -> 5906(false) B-start -> A-commit -> B-commit preserves dissolved row w/ 0 switcher/sidebar leak', async () => {
    seedDirectorWorkspace(1, 101, 1001);
    const activeRaw = {
      id: 1001, proj_id: 1, title: 'Director', kind: 'dm_human', is_group: false, dissolved: false,
      last_seq: 10, last_msg_ms: 1_700_000_050_000, member_bot_ids: [101],
    };
    const dissolvedRaw = {
      id: 1099, proj_id: 1, title: 'Old War Room', kind: 'named_group', is_group: true, dissolved: true,
      last_seq: 120, last_msg_ms: 1_700_000_001_000, member_bot_ids: [101, 102],
    };
    chatStore.conversations = [{
      id: 1001, projId: 1, title: 'Director', kind: 'dm_human', isGroup: false, dissolved: false,
      lastSeq: 10, lastMsgMs: 1_700_000_050_000, memberBotIds: [101],
    }];

    let resolveA!: () => void;
    let resolveB!: () => void;
    const gateA = new Promise<void>((r) => { resolveA = r; });
    const gateB = new Promise<void>((r) => { resolveB = r; });

    mockRpcTransport(async (req) => {
      if (req.method === 'chat.conv.list') {
        const p = parseParams(req);
        if (p.include_dissolved === true) {
          await gateA;
          return { ok: true, result: { items: [activeRaw, dissolvedRaw] } };
        }
        await gateB;
        return { ok: true, result: { items: [activeRaw] } };
      }
      return { ok: true, result: { items: [] } };
    });

    // A-start -> B-start (overlapping in-flight before either commits!)
    const pA = chatStore.loadConversations(1, true);
    const pB = chatStore.loadConversations(1, false);
    // A-commit first
    resolveA();
    const listA = await pA;
    expect(listA.some((c) => c.id === 1099 && c.dissolved)).toBe(true);
    // B-commit second: MUST re-read LIVE chatStore.conversations after await and preserve dissolved 1099!
    resolveB();
    const listB = await pB;
    expect(listB.map((c) => c.id)).toEqual([1001]);
    expect(chatStore.getConversation(1099)?.dissolved).toBe(true);
    // Zero leak into ChatConvSwitcher or Sidebar!
    expect(chatStore.conversationsByProject(1, false).some((c) => c.id === 1099)).toBe(false);
    expect(bp.listSwitcherConvs(1, 101).some((c) => c.id === 1099)).toBe(false);
    expect(isSidebarCollabConv(chatStore.getConversation(1099)!, new Set([1001]))).toBe(false);
  });

  it('S1223-154213 Option A (Race 3): host switch via resetForHostSwitch drops stale in-flight 5906 responses & resets dissolved cache', async () => {
    seedDirectorWorkspace(1, 101, 1001);
    let releaseOldHost!: () => void;
    const oldHostGate = new Promise<void>((r) => { releaseOldHost = r; });
    let listCalls = 0;

    mockRpcTransport(async (req) => {
      if (req.method === 'chat.conv.list') {
        listCalls += 1;
        if (listCalls === 1) {
          await oldHostGate;
          return {
            ok: true,
            result: {
              items: [{
                id: 9999, proj_id: 1, title: 'Stale Host1 Dissolved', kind: 'named_group',
                is_group: true, dissolved: true, last_seq: 5, last_msg_ms: 1000, member_bot_ids: [101],
              }],
            },
          };
        }
        return {
          ok: true,
          result: {
            items: [{
              id: 2001, proj_id: 1, title: 'Fresh Host2 Dissolved', kind: 'named_group',
              is_group: true, dissolved: true, last_seq: 8, last_msg_ms: 2000, member_bot_ids: [101],
            }],
          },
        };
      }
      return { ok: true, result: { items: [] } };
    });

    const staleDiscovery = ensureProjectDissolvedConvsLoaded(1, () => chatStore.loadConversations(1, true));
    // Host switch fires chatStore.resetForHostSwitch() (called by controlPrimaryRedirector.clearLocalHostCaches)
    chatStore.resetForHostSwitch();
    releaseOldHost();
    const staleOk = await staleDiscovery;
    expect(staleOk).toBe(false);
    expect(chatStore.getConversation(9999)).toBeUndefined();
    expect(chatStore.conversations).toHaveLength(0);

    // New host can cleanly discover its own dissolved metadata
    const freshOk = await ensureProjectDissolvedConvsLoaded(1, () => chatStore.loadConversations(1, true));
    expect(freshOk).toBe(true);
    expect(chatStore.getConversation(2001)?.dissolved).toBe(true);
    expect(listCalls).toBe(2);
  });

  it('B1-B + S1223-154213 Option A: cold restart -> Bot视角 post-commit dissolved queue (0 mount dissolved fetch) -> drain -> badge click -> older 5911 before_seq + dissolved banner read-only', async () => {
    seedDirectorWorkspace(1, 101, 1001);
    // Cold restart starts with active-only conv 1001 (NO dissolved convs in chatStore yet!)
    chatStore.conversations = [{
      id: 1001, projId: 1, title: 'Director', kind: 'dm_human', isGroup: false, dissolved: false,
      lastSeq: 2, lastMsgMs: 1_700_000_050_000, memberBotIds: [101],
    }];
    chatStore.setPerspective(1001, 'bot');

    let releaseDissolvedList!: () => void;
    const dissolvedListGate = new Promise<void>((r) => { releaseDissolvedList = r; });
    const historyCalls: Array<{ conv_id: number; before_seq?: number; limit?: number }> = [];

    mockRpcTransport(async (req) => {
      const p = parseParams(req);
      if (req.method === 'chat.conv.list') {
        if (p.include_dissolved === true) {
          await dissolvedListGate;
          return {
            ok: true,
            result: {
              items: [
                { id: 1001, proj_id: 1, title: 'Director', kind: 'dm_human', is_group: false, dissolved: false, last_seq: 2, last_msg_ms: 1_700_000_050_000, member_bot_ids: [101] },
                { id: 1088, proj_id: 1, title: 'Archived Sprint', kind: 'named_group', is_group: true, dissolved: true, last_seq: 120, last_msg_ms: 1_700_000_001_000, member_bot_ids: [101, 102] },
              ],
            },
          };
        }
        return {
          ok: true,
          result: {
            items: [{ id: 1001, proj_id: 1, title: 'Director', kind: 'dm_human', is_group: false, dissolved: false, last_seq: 2, last_msg_ms: 1_700_000_050_000, member_bot_ids: [101] }],
          },
        };
      }
      if (req.method === 'chat.msg.history') {
        const cid = Number(p.conv_id);
        const beforeSeq = p.before_seq ? Number(p.before_seq) : undefined;
        const limit = p.limit ? Number(p.limit) : 100;
        historyCalls.push({ conv_id: cid, ...(beforeSeq ? { before_seq: beforeSeq } : {}), limit });
        if (cid === 1001) {
          return {
            ok: true,
            result: {
              items: [
                makeRawMsg(1001, 5001, 1, 1_700_000_040_000, 'user'),
                makeRawMsg(1001, 5002, 2, 1_700_000_050_000, 'assistant'),
              ],
            },
          };
        }
        if (cid === 1088) {
          if (beforeSeq && beforeSeq > 0) {
            return {
              ok: true,
              result: { items: [makeRawMsg(1088, 8800, 1, 1_700_000_000_100, 'assistant')] },
            };
          }
          // Return full page of `limit` items so hasMoreByConv[1088] is true for older-page 5911 before_seq test
          const count = Math.max(1, limit);
          const items = Array.from({ length: count }, (_, i) =>
            makeRawMsg(1088, 8801 + i, 21 + i, 1_700_000_001_000 + i * 10, 'assistant'),
          );
          return { ok: true, result: { items } };
        }
      }
      return { ok: true, result: { items: [] } };
    });

    const view = render(ChatPane, { projId: 1, convId: 1001 });
    // Wait for active conv 1001 to hydrate while 5906(true) is STILL pending
    await waitFor(() => expect(view.queryByTestId('msg-bubble-5002')).not.toBeNull());
    // Before 5906(true) commits: NO dissolved conv queued -> load-older-btn absent, 0 history calls for 1088!
    expect(view.queryByTestId('load-older-btn')).toBeNull();
    expect(historyCalls.some((c) => c.conv_id === 1088)).toBe(false);

    // Commit 5906(true): post-commit dissolved queue publishes 1088 -> load-older-btn appears, STILL 0 mount fetch for 1088!
    releaseDissolvedList();
    await waitFor(() => expect(view.queryByTestId('load-older-btn')).not.toBeNull());
    expect(historyCalls.some((c) => c.conv_id === 1088)).toBe(false);

    // Subsequent active-only 5906(false) refresh preserves 1088 in store with 0 leak into switcher
    await chatStore.loadConversations(1, false);
    expect(chatStore.getConversation(1088)?.dissolved).toBe(true);
    expect(bp.listSwitcherConvs(1, 101).some((c) => c.id === 1088)).toBe(false);

    // Click "加载更早消息" -> Tier-2 drains dissolved conv 1088 -> renders clickable source badge
    await fireEvent.click(view.getByTestId('load-older-btn'));
    await waitFor(() => expect(view.queryByTestId('msg-source-conv-8840')).not.toBeNull());

    // Real click on dissolved source-conv badge opens read-only dissolved session view
    await fireEvent.click(view.getByTestId('msg-source-conv-8840'));
    await waitFor(() => expect(view.queryByTestId('chat-dissolved-banner')).not.toBeNull());
    expect(view.queryByTestId('composer-textarea')).toBeNull();

    // Load older page inside dissolved session -> verifies real 5911 before_seq RPC & older msg renders
    await waitFor(() => expect(view.queryByTestId('load-older-btn')).not.toBeNull());
    await fireEvent.click(view.getByTestId('load-older-btn'));
    await waitFor(() =>
      expect(historyCalls.some((c) => c.conv_id === 1088 && typeof c.before_seq === 'number' && c.before_seq > 0)).toBe(true),
    );
    await waitFor(() => expect(view.queryByTestId('msg-bubble-8800')).not.toBeNull());
    view.unmount();
  });

  it('B2: tail-160 render window preserves pendingReviewKey, 160/161 boundary prevMsgId, and scrollToCombinedIndex above window', async () => {
    seedDirectorWorkspace(1, 101, 1001);
    chatStore.conversations = [{
      id: 1001, projId: 1, title: 'Director', kind: 'dm_human', isGroup: false, dissolved: false,
      lastSeq: 200, lastMsgMs: 1_700_000_200_000, memberBotIds: [101],
    }];
    // 200 messages: tail-160 windowOffset = 40 (visible ids 41..200; boundary 160/161 is assistant msg 41 -> prevMsgId 40;
    // msg 200 quotes msg 10 above the tail-160 window so clicking msg-reply-ref-200 exercises scrollToCombinedIndex!)
    const msgs: ChatMessage[] = Array.from({ length: 200 }, (_, i) => {
      const id = i + 1;
      const isAssistant = id === 200 || id === 41 || (id !== 40 && id % 2 === 0);
      return {
        id,
        convId: 1001,
        convSeq: id,
        senderRole: isAssistant ? 'assistant' : 'user',
        senderBotId: isAssistant ? 101 : undefined,
        senderName: isAssistant ? 'Director' : '我',
        content: `Message #${id}`,
        ...(id === 41 ? { replyToMsgId: 40 } : {}),
        ...(id === 200 ? { replyToMsgId: 10 } : {}),
        status: 'SENT',
        queueState: 'SENT',
        msgStatus: 'done',
        createdAtMs: 1_700_000_000_000 + id * 1000,
        finishedAtMs: 1_700_000_000_050 + id * 1000,
      };
    });
    const rawMsgs = msgs.map((m) => ({
      id: m.id,
      conv_id: m.convId,
      conv_seq: m.convSeq,
      sender_type: m.senderRole === 'user' ? 'human' : 'bot',
      sender_bot_id: m.senderBotId ?? 0,
      sender_name: m.senderName,
      body_text: m.content,
      ...(m.replyToMsgId ? { reply_to_msg_id: m.replyToMsgId } : {}),
      msg_status: 'done',
      queue_state: 'SENT',
      created_at_ms: m.createdAtMs,
      finished_at_ms: m.finishedAtMs,
    }));
    chatStore.setConvMessagesBatch([{ convId: 1001, list: msgs, hasMore: false }]);
    chatStore.setPerspective(1001, 'bot');
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') return { ok: true, result: { items: rawMsgs } };
      return { ok: true, result: { items: [] } };
    });

    const win = bp.sliceBotPerspectiveRenderWindow(
      msgs.map((m) => ({ ...m, key: `msg:${m.id}` })),
      bp.BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW,
    );
    expect(win.windowOffset).toBe(40);
    expect(win.hiddenCount).toBe(40);
    expect(win.visible).toHaveLength(160);
    expect(resolvePrevSemanticMsgId(msgs, 0 + win.windowOffset)).toBe(40);

    const view = render(ChatPane, { projId: 1, convId: 1001 });
    await tick();

    // Only tail 160 messages rendered initially (id=10 hidden above window, id=41 & id=200 rendered)
    expect(view.queryByTestId('msg-bubble-10')).toBeNull();
    expect(view.queryByTestId('msg-bubble-41')).not.toBeNull();
    expect(view.queryByTestId('msg-bubble-200')).not.toBeNull();
    // pendingReviewKey highlights exact latest assistant msg #200 (never shifted by windowOffset=40!)
    expect(view.getByTestId('msg-completed-rel-200').classList.contains('is-pending')).toBe(true);
    // Msg #41 at index 0 of tail-160 window suppresses redundant quote to immediate semantic predecessor #40
    expect(view.queryByTestId('msg-reply-ref-41')).toBeNull();

    // Clicking quote card on msg #200 targeting msg #10 (fullIdx=9 < windowOffset=40) auto-expands botRenderLimit via scrollToCombinedIndex!
    await fireEvent.click(view.getByTestId('msg-reply-ref-200'));
    await waitFor(() => expect(view.queryByTestId('msg-bubble-10')).not.toBeNull());
    expect(view.getByTestId('msg-completed-rel-200').classList.contains('is-pending')).toBe(true);
    expect(view.queryByTestId('msg-reply-ref-41')).toBeNull();
    view.unmount();

    // Also verify Tier-1 "加载更早消息" reveals hidden 40 messages with 0 RPC & preserves #200 pendingReview + #41 prevMsgId
    const view2 = render(ChatPane, { projId: 1, convId: 1001 });
    await tick();
    expect(view2.queryByTestId('msg-bubble-10')).toBeNull();
    await fireEvent.click(view2.getByTestId('load-older-btn'));
    await waitFor(() => expect(view2.queryByTestId('msg-bubble-10')).not.toBeNull());
    expect(view2.getByTestId('msg-completed-rel-200').classList.contains('is-pending')).toBe(true);
    expect(view2.queryByTestId('msg-reply-ref-41')).toBeNull();
    view2.unmount();
  }, 15000);

  it('B4 Perf Guards: LRU-60 + recentBotConvIds grace, draftsStore 0 repeat Storage.getItem reads, VirtualMessageList DOM reuse, non-quoted bubble 0 getMessages reads', async () => {
    // 1) LRU-60 + recentBotConvIds grace prevents eviction across perspective toggles
    expect(CHAT_CONV_HISTORY_LRU_LIMIT).toBe(60);
    chatStore.markRecentBotConvs([1, 2, 3]);
    for (let cid = 1; cid <= CHAT_CONV_HISTORY_LRU_LIMIT + 15; cid += 1) {
      chatStore.setConvMessagesBatch([{
        convId: cid,
        list: [{
          id: cid * 10, convId: cid, convSeq: 1, senderRole: 'user', senderName: '我',
          content: `c-${cid}`, status: 'SENT', queueState: 'SENT', msgStatus: 'done', createdAtMs: 1000 + cid,
        }],
      }]);
    }
    expect(chatStore.hasCachedHistory(1)).toBe(true);
    expect(chatStore.hasCachedHistory(2)).toBe(true);
    expect(chatStore.hasCachedHistory(3)).toBe(true);

    // 2) draftsStore.get(cid) hits Storage.prototype.getItem AT MOST ONCE per empty conv across 50 reads
    const getItemSpy = vi.spyOn(Storage.prototype, 'getItem');
    for (let round = 0; round < 50; round += 1) {
      expect(draftsStore.get(777).text).toBe('');
    }
    expect(getItemSpy).toHaveBeenCalledTimes(1);
    draftsStore.setText(777, 'hello');
    expect(draftsStore.get(777).text).toBe('hello');
    draftsStore.clear(777);
    expect(draftsStore.get(777).text).toBe('');
    expect(getItemSpy).toHaveBeenCalledTimes(1);

    // 3) VirtualMessageList reuses exact DOM nodes across listKey perspective toggle
    const sharedItems = [makeTimelineMsg(901, 1001, 'user'), makeTimelineMsg(902, 1001, 'assistant')];
    const vlist = render(VirtualMessageList, { items: sharedItems, listKey: 'dialog:101:1001' });
    await tick();
    const rowBefore = vlist.container.querySelector('[data-msg-key="msg:902"]');
    expect(rowBefore).not.toBeNull();
    await vlist.rerender({ items: sharedItems, listKey: 'bot:101:1001' });
    await tick();
    const rowAfter = vlist.container.querySelector('[data-msg-key="msg:902"]');
    expect(rowAfter).toBe(rowBefore);
    vlist.unmount();

    // 4) Non-quoted MessageBubble with isLatestAssistantInConv does 0 chatStore.getMessages reads
    const getMsgsSpy = vi.spyOn(chatStore, 'getMessages');
    const plainBubble = render(MessageBubble, {
      msg: makeTimelineMsg(950, 1001, 'assistant'),
      isLatestAssistantInConv: true,
    });
    await tick();
    expect(getMsgsSpy).not.toHaveBeenCalled();
    plainBubble.unmount();

    // Quoted MessageBubble still resolves quote cleanly
    chatStore.setConvMessagesBatch([{
      convId: 1001,
      list: [
        { id: 951, convId: 1001, convSeq: 1, senderRole: 'user', senderName: '我', content: 'Original Q', status: 'SENT', queueState: 'SENT', msgStatus: 'done', createdAtMs: 1000 },
      ],
    }]);
    const quotedBubble = render(MessageBubble, {
      msg: { ...makeTimelineMsg(952, 1001, 'assistant'), replyToMsgId: 951 },
      prevMsgId: 999,
      isLatestAssistantInConv: true,
    });
    await tick();
    expect(quotedBubble.queryByTestId('msg-reply-ref-952')).not.toBeNull();
    quotedBubble.unmount();
  });
});

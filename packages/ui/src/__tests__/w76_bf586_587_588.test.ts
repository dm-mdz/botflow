import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { BF_ERRORS } from '@botflow/core/protocol';
import { aggregateBaseModels, findBaseModelForId, resolveModelIdForTier } from '../lib/model_tiers';
import { resolveVendorConnectionState } from '../lib/vendor_connection';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore, type HarnessDiagItem } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { normalizeChatMessage, type ChatMessage } from '../bindings/chat_normalizers';
import { prefsStore } from '../bindings/prefs.svelte';
import { streamStore, type StreamTimelineBlock } from '../bindings/stream.svelte';
import { isStaleDeltaForState } from '../bindings/stream_event_apply';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import type { RpcTransportRequest } from '../rpc/client';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import { buildConvTimeline, type ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import { buildLiveVendorCatalog } from '../components/chat/composer_selection';
import BotModelSubTab from '../components/settings/settings/BotModelSubTab.svelte';
import HarnessInstallCard from '../components/settings/settings/HarnessInstallCard.svelte';
import {
  HARNESS_LOGIN_COMMANDS,
  resolveHarnessRowAction,
} from '../components/settings/settings/network_helpers';
import { checkVendorEnvironment } from '../components/settings/settings/provider_helpers';
import { mockRpcTransport } from './test_harness';

const EMOJI_RE = /\p{Extended_Pictographic}/u;
const CJK_RE = /[\u4e00-\u9fff]/;

function parseReqParams(req: RpcTransportRequest): Record<string, unknown> {
  if (!req.bodyBytes || req.bodyBytes.byteLength === 0) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
      params?: Record<string, unknown>;
    };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

function build1691CharText(): string {
  const head = 'HEAD_1691: ';
  const tail = ' :TAIL_1691';
  const fillerUnit = '这是轮中插队后最终回复的正文验证片段。';
  let mid = '';
  while (head.length + mid.length + tail.length < 1691) {
    mid += fillerUnit;
  }
  const exactMid = mid.slice(0, 1691 - head.length - tail.length);
  return `${head}${exactMid}${tail}`;
}

function build15ProcessBlocks(lastToolStatus: 'done' | 'running' = 'done'): StreamTimelineBlock[] {
  const blocks: StreamTimelineBlock[] = [];
  for (let i = 1; i <= 15; i += 1) {
    if (i % 2 === 1) {
      blocks.push({
        seq: i,
        kind: 'thinking',
        text: `第 ${i} 步思考：梳理插队补充上下文并检查依赖`,
        ms: 120,
      });
    } else {
      blocks.push({
        seq: i,
        kind: 'tool',
        tool_id: `tool_${i}`,
        name: 'read_file',
        status: i === 14 ? lastToolStatus : 'done',
        summary: `src/module_${i}.ts`,
      });
    }
  }
  return blocks;
}

function makeDiag(
  vendor: 'agy' | 'claude' | 'codex' | 'gemini' | 'deepseek' | 'opencode',
  status: 'ok' | 'unauthenticated' | 'missing',
  version = '1.0.0',
): HarnessDiagItem {
  return {
    vendor,
    installed: status !== 'missing',
    ready: status === 'ok',
    unauthenticated: status === 'unauthenticated',
    status,
    loggedIn: status === 'ok',
    enabled: status === 'ok',
    version: status === 'missing' ? '' : version,
    binPath: status === 'missing' ? '' : `/usr/local/bin/${vendor}`,
  };
}

describe('W7.6 L1 regressions: BF-586 + BF-587 (Plan A) + BF-588 frontend', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    streamStore.clearConv(7601);
    streamStore.clearConv(7602);
    streamStore.clearConv(7603);
    streamStore.clearConv(7604);
    chatStore.messagesByConv = {};
    prefsStore.setLang('zh-CN');
    prefsStore.setProcessFoldMode('auto');
    catalogStore.harnessDiag = {};
    catalogStore.liveModelsByVendor = {};
    catalogStore.liveDefaultModelByVendor = {};
    catalogStore.liveThoughtLevelsByVendor = {};
    catalogStore.liveCurrentThoughtByVendor = {};
    catalogStore.modelsLiveByVendor = {};
    catalogStore.hiddenModelKeys = [];
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    acctUsageStore.providers = [];
  });

  it('TC-W76-586-L1-01: steered turn_trace + turn.segment + 15 process blocks + 1691-char final text renders completely with 0 dup keys', async () => {
    const convId = 7601;
    const turnId = 8801;
    const text1691 = build1691CharText();
    expect(text1691.length).toBe(1691);
    const proc15 = build15ProcessBlocks('done');
    const blocks16: StreamTimelineBlock[] = [...proc15, { seq: 16, kind: 'text', text: text1691 }];

    const u1: ChatMessage = {
      id: 100,
      convId,
      convSeq: 1,
      senderRole: 'user',
      senderName: '我',
      content: '第一句任务 U1',
      status: 'DISPATCHED',
      fedTurnId: turnId,
      createdAtMs: 1000,
    };

    chatStore.upsertMessage(u1);
    const trace1 = normalizeChatMessage(
      {
        id: 101, conv_id: convId, conv_seq: 2, msg_kind: 'turn_trace', sender_type: 'bot',
        body_text: '', turn_id: turnId, card_json: '{"segment":true,"trace":true,"step_count":2,"thinking_ms":800}',
        blocks_json: JSON.stringify([
          { seq: 1, kind: 'thinking', text: '先读取需求' },
          { seq: 2, kind: 'tool', tool_id: 't0', name: 'read_file', status: 'done', summary: 'a.ts' },
        ]),
      },
      convId,
    );
    chatStore.upsertMessage(trace1);

    const u2: ChatMessage = {
      id: 202, convId, convSeq: 3, senderRole: 'user', senderName: '我',
      content: '插队补充 U2', status: 'DISPATCHED', fedTurnId: turnId, steered: true, createdAtMs: 2000,
    };
    const seg102 = normalizeChatMessage(
      { id: 102, conv_id: convId, conv_seq: 4, sender_type: 'bot', body_text: '收到插队，先汇报中间进展', turn_id: turnId, card_json: '{"segment":true}' },
      convId,
    );
    chatStore.upsertMessage(u2);
    chatStore.upsertMessage(seg102);

    // Precreated final msg id=103 streams 15 process blocks (content === '')
    for (const blk of proc15) {
      if (blk.kind === 'thinking') {
        streamStore.ingestStreamDelta({ conv_id: convId, msg_id: 103, conv_seq: 5, turn_id: turnId, bot_id: 9, kind: 'thinking', delta: blk.text, block_seq: blk.seq });
      } else if (blk.kind === 'tool') {
        streamStore.ingestStreamDelta({ conv_id: convId, msg_id: 103, conv_seq: 5, turn_id: turnId, bot_id: 9, kind: 'tool', id: blk.tool_id, name: blk.name, status: blk.status, summary: blk.summary, block_seq: blk.seq });
      }
    }

    const midTimeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    expect(new Set(midTimeline.map((m) => m.key)).size).toBe(midTimeline.length);
    const liveItem = midTimeline.find((m) => m.id === 103)!;
    expect(liveItem.key).toBe('msg:103');
    expect(liveItem.streaming).toBe(true);
    expect(liveItem.content).toBe('');

    const view = render(MessageBubble, { msg: liveItem, fallbackBotId: 9 });
    await tick();

    // Push 16th 1691-char text + done under same msg_id=103
    streamStore.ingestStreamDelta({ conv_id: convId, msg_id: 103, conv_seq: 5, turn_id: turnId, bot_id: 9, kind: 'text', delta: text1691, block_seq: 16 });
    streamStore.ingestStreamDelta({ conv_id: convId, msg_id: 103, conv_seq: 5, turn_id: turnId, bot_id: 9, kind: 'done' });

    const finalTimeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    expect(new Set(finalTimeline.map((m) => m.key)).size).toBe(finalTimeline.length);
    expect(finalTimeline.map((m) => m.id)).toEqual([100, 101, 202, 102, 103]);
    expect(streamStore.get(convId)?.active).toBe(false);

    const finalItem = finalTimeline.find((m) => m.id === 103)!;
    expect(finalItem.key).toBe('msg:103');
    await view.rerender({ msg: finalItem, fallbackBotId: 9 });
    await tick();

    const bubble = screen.getByTestId('msg-bubble-103');
    const blocksEl = bubble.querySelector('[data-testid="msg-timeline-blocks"]');
    expect(blocksEl).toBeTruthy();
    expect(bubble.querySelector('[data-testid="turn-process-panel"]')).toBeTruthy();
    expect(blocksEl?.textContent ?? '').toContain('HEAD_1691:');
    expect(blocksEl?.textContent ?? '').toContain(':TAIL_1691');
    expect((blocksEl?.textContent ?? '').length).toBeGreaterThanOrEqual(1691);
    view.unmount();
  });

  it('TC-W76-586-L1-02: out-of-order WS windows A/B/C never drop 1691-char final text or resurrect settled turn', () => {
    const text1691 = build1691CharText();
    const blocks16: StreamTimelineBlock[] = [
      ...build15ProcessBlocks('done'),
      { seq: 16, kind: 'text', text: text1691 },
    ];

    // Order A: streaming msg_id=204 completes cleanly alongside turn_trace(201) & segment(203)
    {
      const convId = 7602;
      const turnId = 8802;
      chatStore.upsertMessage({ id: 200, convId, convSeq: 1, senderRole: 'user', senderName: '我', content: 'U1', status: 'DISPATCHED', fedTurnId: turnId, createdAtMs: 1000 });
      chatStore.upsertMessage(normalizeChatMessage({ id: 201, conv_id: convId, conv_seq: 2, msg_kind: 'turn_trace', sender_type: 'bot', body_text: '', turn_id: turnId }, convId));
      chatStore.upsertMessage({ id: 202, convId, convSeq: 3, senderRole: 'user', senderName: '我', content: 'U2', status: 'DISPATCHED', steered: true, createdAtMs: 2000 });
      chatStore.upsertMessage(normalizeChatMessage({ id: 203, conv_id: convId, conv_seq: 4, sender_type: 'bot', body_text: '段1', turn_id: turnId, card_json: '{"segment":true}' }, convId));

      streamStore.ingestStreamDelta({ conv_id: convId, msg_id: 204, conv_seq: 5, turn_id: turnId, bot_id: 9, kind: 'text', delta: text1691, block_seq: 16 });
      streamStore.ingestStreamDelta({ conv_id: convId, msg_id: 204, conv_seq: 5, turn_id: turnId, bot_id: 9, kind: 'done' });
      expect(streamStore.get(convId)?.active).toBe(false);

      chatStore.upsertMessage(normalizeChatMessage({ id: 204, conv_id: convId, conv_seq: 5, sender_type: 'bot', body_text: text1691, turn_id: turnId, blocks_json: JSON.stringify(blocks16) }, convId));
      const timeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
      expect(timeline.map((m) => m.id)).toEqual([200, 201, 202, 203, 204]);
      const matched = timeline.find((m) => m.id === 204)!;
      expect(matched.content).toBe(text1691);
      expect(matched.blocks?.length).toBe(16);
      expect(timeline.find((m) => m.id === 201)?.key).toBe('msg:201');
    }

    // Order B: terminal done arrives BEFORE late stale text delta -> never resurrects streaming
    {
      const convId = 7603;
      const turnId = 8803;
      chatStore.upsertMessage({ id: 300, convId, convSeq: 1, senderRole: 'user', senderName: '我', content: 'U1', status: 'DISPATCHED', fedTurnId: turnId, createdAtMs: 1000 });
      chatStore.upsertMessage({ id: 302, convId, convSeq: 2, senderRole: 'user', senderName: '我', content: 'U2', status: 'DISPATCHED', steered: true, createdAtMs: 2000 });
      streamStore.ingestStreamDelta({ conv_id: convId, msg_id: 304, conv_seq: 3, turn_id: turnId, bot_id: 9, kind: 'thinking', delta: '思考' });
      chatStore.upsertMessage(normalizeChatMessage({ id: 304, conv_id: convId, conv_seq: 3, sender_type: 'bot', body_text: text1691, status: 'done', turn_id: turnId, blocks_json: JSON.stringify(blocks16) }, convId));
      streamStore.finishConv(convId, { finalMsgId: 304, turnId });

      expect(isStaleDeltaForState(streamStore.get(convId) ?? undefined, { turn_id: turnId })).toBe(true);
      expect(isStaleDeltaForState(streamStore.get(convId) ?? undefined, { turn_id: turnId + 1 })).toBe(false);

      streamStore.enqueueStreamDelta({ conv_id: convId, msg_id: 304, turn_id: turnId, bot_id: 9, kind: 'text', delta: '迟到碎片' });
      streamStore.flushPending(convId);
      expect(streamStore.get(convId)?.active).toBe(false);
      const settledTimeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
      expect(settledTimeline.map((m) => m.id)).toEqual([300, 302, 304]);
      expect(settledTimeline.find((m) => m.id === 304)?.content).toBe(text1691);
      expect(settledTimeline.find((m) => m.id === 304)?.streaming).toBe(false);
    }

    // Order C: stripped msg_created(id=404, body_text='') preserves streamed content until loadHistory hydrates 16 blocks
    {
      const convId = 7604;
      const turnId = 8804;
      chatStore.upsertMessage({ id: 400, convId, convSeq: 1, senderRole: 'user', senderName: '我', content: 'U1', status: 'DISPATCHED', fedTurnId: turnId, createdAtMs: 1000 });
      streamStore.ingestStreamDelta({ conv_id: convId, msg_id: 404, conv_seq: 2, turn_id: turnId, bot_id: 9, kind: 'text', delta: text1691, block_seq: 16 });
      chatStore.upsertMessage(normalizeChatMessage({ id: 404, conv_id: convId, conv_seq: 2, sender_type: 'bot', body_text: '', turn_id: turnId }, convId));
      streamStore.ingestStreamDelta({ conv_id: convId, msg_id: 404, conv_seq: 2, turn_id: turnId, bot_id: 9, kind: 'done' });

      const interimTimeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
      expect(interimTimeline.map((m) => m.id)).toEqual([400, 404]);
      expect(interimTimeline.find((m) => m.id === 404)?.content).toBe(text1691);

      chatStore.upsertMessage(normalizeChatMessage({ id: 404, conv_id: convId, conv_seq: 2, sender_type: 'bot', body_text: text1691, turn_id: turnId, blocks_json: JSON.stringify(blocks16) }, convId));
      const finalTimeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
      expect(finalTimeline.find((m) => m.id === 404)?.blocks?.length).toBe(16);
      expect(finalTimeline.find((m) => m.id === 404)?.content).toBe(text1691);
    }
  });

  it('TC-W76-586-L1-03: direct single-source MessageBubble renders full 1691-char text with 0 post-idle rAFs', async () => {
    vi.useFakeTimers();
    let rafCount = 0;
    vi.spyOn(globalThis, 'requestAnimationFrame').mockImplementation((cb) => {
      rafCount += 1;
      return setTimeout(() => cb(performance.now()), 16) as unknown as number;
    });
    vi.spyOn(globalThis, 'cancelAnimationFrame').mockImplementation((id) => {
      clearTimeout(id as unknown as ReturnType<typeof setTimeout>);
    });

    const convId = 7601;
    const text1691 = build1691CharText();
    const proc15 = build15ProcessBlocks('done');
    const blocks16: StreamTimelineBlock[] = [...proc15, { seq: 16, kind: 'text', text: text1691 }];

    const initialMsg: ChatTimelineMsg = {
      id: 103,
      key: 'msg:103',
      convId,
      convSeq: 99,
      senderRole: 'assistant',
      senderName: 'Bot',
      content: '',
      blocks: proc15,
      status: 'SENT',
      msgStatus: 'streaming',
      createdAtMs: Date.now(),
      streaming: true,
      turnId: 8801,
    };
    const bubbleA = render(MessageBubble, { msg: initialMsg });
    await tick();

    const settledMsg: ChatTimelineMsg = {
      ...initialMsg,
      content: text1691,
      blocks: blocks16,
      msgStatus: 'done',
      streaming: false,
    };
    await bubbleA.rerender({ msg: settledMsg });
    await tick();

    expect(bubbleA.container.textContent).toContain('HEAD_1691:');
    expect(bubbleA.container.textContent).toContain(':TAIL_1691');

    const rafAtSettle = rafCount;
    vi.advanceTimersByTime(10_000);
    await tick();
    expect(rafCount - rafAtSettle).toBe(0);
    bubbleA.unmount();
  });

  it('TC-W76-586-L1-04: non-streaming terminal bubble has 0 spinners/shimmers/pulse animations and 0 active timers', async () => {
    vi.useFakeTimers();
    const setIntervalSpy = vi.spyOn(globalThis, 'setInterval');
    const clearIntervalSpy = vi.spyOn(globalThis, 'clearInterval');

    const text1691 = build1691CharText();
    // Deliberately include a stale status='running' tool block in persisted blocks
    const blocksWithStaleRunning: StreamTimelineBlock[] = [
      ...build15ProcessBlocks('running'),
      { seq: 16, kind: 'text', text: text1691 },
    ];

    const liveMsg: ChatTimelineMsg = {
      id: -8809,
      key: 'turn-ui:7601:9',
      convId: 7601,
      convSeq: 10,
      senderRole: 'assistant',
      senderName: 'Bot',
      content: '',
      blocks: build15ProcessBlocks('running'),
      status: 'SENT',
      createdAtMs: Date.now(),
      startedAt: Date.now(),
      streaming: true,
      turnId: 8809,
    };

    const view = render(MessageBubble, { msg: liveMsg });
    await tick();
    expect(view.container.querySelectorAll('.bf-proc-shimmer').length).toBeGreaterThan(0);

    // Transition to non-streaming terminal state (even with stale running tool status)
    await view.rerender({
      msg: {
        ...liveMsg,
        id: 109,
        content: text1691,
        blocks: blocksWithStaleRunning,
        streaming: false,
        elapsedMs: 3200,
      },
    });
    await tick();

    expect(view.container.querySelectorAll('.bf-proc-shimmer').length).toBe(0);
    expect(view.container.querySelectorAll('.bf-proc-ico.is-pulse').length).toBe(0);
    expect(view.container.querySelectorAll('.bf-proc-spin').length).toBe(0);

    // Manually expand process panel and group detail: still 0 .bf-proc-spin in non-streaming state!
    const toggleBtn = view.container.querySelector<HTMLButtonElement>('[data-testid="turn-process-toggle"]');
    expect(toggleBtn).toBeTruthy();
    await fireEvent.click(toggleBtn!);
    await tick();
    expect(view.container.querySelectorAll('.bf-proc-spin').length).toBe(0);

    // Every interval created during streaming was cleared; advancing 10s triggers 0 errors/timers
    expect(clearIntervalSpy.mock.calls.length).toBeGreaterThanOrEqual(setIntervalSpy.mock.calls.length);
    vi.advanceTimersByTime(10_000);
    await tick();
    expect(view.container.textContent).toContain('HEAD_1691:');
    expect(view.container.textContent).toContain(':TAIL_1691');
    view.unmount();
  });

  it('TC-W76-586-L1-05: VirtualMessageList single continuous flow produces zero idle rAF spam when idle', async () => {
    let rafCount = 0;
    vi.spyOn(globalThis, 'requestAnimationFrame').mockImplementation((cb) => {
      rafCount += 1;
      cb(performance.now());
      return rafCount;
    });
    const items: ChatTimelineMsg[] = Array.from({ length: 65 }, (_, i) => ({
      id: i + 1,
      key: `msg:${i + 1}`,
      convId: 7601,
      convSeq: i + 1,
      senderRole: i % 2 === 0 ? 'user' : 'assistant',
      senderName: i % 2 === 0 ? '我' : 'Bot',
      content: `msg-${i + 1}`,
      status: 'SENT',
      createdAtMs: 1000 + i,
    }));
    const view = render(VirtualMessageList, { items, listKey: 'conv-7601' });
    await tick();
    const baseRaf = rafCount;
    // Re-rendering with identical item reference produces 0 extra rAF churn
    await view.rerender({ items, listKey: 'conv-7601' });
    await tick();
    expect(rafCount).toBe(baseRaf);
    expect(view.container.querySelector('.bf-virtual-list')?.getAttribute('data-layout')).toBe('flow');
    view.unmount();
  });

  it('TC-W76-587-L1-01: HarnessInstallCard 6-status matrix enforces Plan A (Align-1 unknown=none, Align-2 outdated=upgrade)', async () => {
    // Pure helper contract checks (including vendors without install commands)
    expect(resolveHarnessRowAction({ vendor: 'agy', status: 'ok' })).toBeNull();
    expect(resolveHarnessRowAction({ vendor: 'agy', status: 'missing' })).toBeNull();
    expect(resolveHarnessRowAction({ vendor: 'agy', status: 'unauthenticated' })).toEqual({
      kind: 'login',
      command: HARNESS_LOGIN_COMMANDS.agy,
    });
    expect(resolveHarnessRowAction({ vendor: 'claude', status: 'unauthenticated' })).toEqual({
      kind: 'login',
      command: 'claude auth login',
    });
    expect(resolveHarnessRowAction({ vendor: 'deepseek', status: 'unauthenticated' })).toEqual({
      kind: 'login',
      command: 'dsh --profile web',
    });
    expect(resolveHarnessRowAction({ vendor: 'claude', status: 'unknown' })).toBeNull();
    expect(resolveHarnessRowAction({ vendor: 'opencode', status: 'outdated' })).toEqual({
      kind: 'install',
      command: 'npm install -g opencode-ai',
    });

    mockRpcTransport(async (req) => {
      if (req.method === 'tool.diag.harness') {
        return {
          ok: true,
          result: {
            harnesses: [
              { vendor: 'agy', exe_name: 'agy', status: 'ok', version: '1.6.0', path: '/usr/local/bin/agy' },
              { vendor: 'claude', exe_name: 'claude', status: 'unauthenticated', logged_in: false, version: '2.1.351', path: '/usr/local/bin/claude' },
              { vendor: 'deepseek', exe_name: 'dsh', status: 'missing', version: '-' },
              { vendor: 'codex', exe_name: 'codex', status: 'missing_cli', version: '-' },
              { vendor: 'opencode', exe_name: 'opencode', status: 'outdated', version: '0.1.0', path: '/usr/local/bin/opencode' },
              { vendor: 'gemini', exe_name: 'gemini', status: 'unknown', version: '?' },
            ],
          },
        };
      }
      if (req.method === 'acct.env.check') {
        return { ok: true, result: { conflicts: [] } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(HarnessInstallCard);
    await waitFor(() => expect(screen.getByTestId('harness-row-claude')).toBeTruthy());

    // 1) ok -> no install / login button
    const agyRow = screen.getByTestId('harness-row-agy');
    expect(agyRow.textContent).toContain('已就绪');
    expect(screen.queryByTestId('harness-install-agy')).toBeNull();
    expect(screen.queryByTestId('harness-login-agy')).toBeNull();

    // 2) unauthenticated -> NEVER One-click Install, MUST show Terminal Sign In
    const claudeRow = screen.getByTestId('harness-row-claude');
    expect(claudeRow.textContent).toContain('已安装未登录');
    expect(claudeRow.textContent).not.toContain('一键安装');
    expect(screen.queryByTestId('harness-install-claude')).toBeNull();
    const claudeLoginBtn = screen.getByTestId('harness-login-claude');
    expect(claudeLoginBtn.textContent?.trim()).toBe('终端登录');

    // 3) missing -> One-click Install
    const dsInstallBtn = screen.getByTestId('harness-install-deepseek');
    expect(dsInstallBtn.textContent?.trim()).toBe('一键安装');
    expect(screen.queryByTestId('harness-login-deepseek')).toBeNull();

    // 4) missing_cli -> One-click Install
    const codexInstallBtn = screen.getByTestId('harness-install-codex');
    expect(codexInstallBtn.textContent?.trim()).toBe('一键安装');
    expect(screen.queryByTestId('harness-login-codex')).toBeNull();

    // 5) outdated -> One-click Upgrade (Align-2: retains harness-install-{vendor})
    const ocUpgradeBtn = screen.getByTestId('harness-install-opencode');
    expect(ocUpgradeBtn.textContent?.trim()).toBe('一键升级');
    expect(screen.queryByTestId('harness-login-opencode')).toBeNull();

    // 6) unknown -> no install & no login button (Align-1)
    const geminiRow = screen.getByTestId('harness-row-gemini');
    expect(geminiRow.textContent).toContain('版本未知');
    expect(screen.queryByTestId('harness-install-gemini')).toBeNull();
    expect(screen.queryByTestId('harness-login-gemini')).toBeNull();

    view.unmount();
  });

  it('TC-W76-587-L1-02 & L1-03: clicking Terminal Sign In opens login PTY with login command, handles BF_PROC_E_BAD_CWD, and passes en-US 0-CJK / 0-emoji gate', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    let failTermOpen = false;
    mockRpcTransport(async (req) => {
      rpcCalls.push({ method: req.method, params: parseReqParams(req) });
      if (req.method === 'tool.diag.harness') {
        return {
          ok: true,
          result: {
            harnesses: [
              { vendor: 'claude', exe_name: 'claude', status: 'unauthenticated', logged_in: false, version: '2.1.351', path: '/usr/local/bin/claude' },
              { vendor: 'opencode', exe_name: 'opencode', status: 'outdated', version: '0.1.0', path: '/usr/local/bin/opencode' },
            ],
          },
        };
      }
      if (req.method === 'acct.env.check') return { ok: true, result: { conflicts: [] } };
      if (req.method === 'tool.term.open') {
        if (failTermOpen) {
          return {
            ok: false,
            error: {
              code: BF_ERRORS.BF_PROC_E_BAD_CWD,
              name: 'BF_PROC_E_BAD_CWD',
              message: 'Workspace dir missing',
              missing_cwd: '/tmp/no-such-dir',
            },
          };
        }
        return { ok: true, result: { term_id: 901 } };
      }
      if (req.method === 'tool.term.write' || req.method === 'tool.term.close') {
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(HarnessInstallCard);
    await waitFor(() => expect(screen.getByTestId('harness-login-claude')).toBeTruthy());

    const claudeDetails = screen.getByTestId('harness-row-claude') as HTMLDetailsElement;
    expect(claudeDetails.open).toBe(false);

    await fireEvent.click(screen.getByTestId('harness-login-claude'));
    await waitFor(() => expect(screen.getByTestId('harness-term-panel')).toBeTruthy());

    // Details row stays closed (ev.preventDefault + ev.stopPropagation)
    expect(claudeDetails.open).toBe(false);

    const writeCall = rpcCalls.find((c) => c.method === 'tool.term.write');
    expect(writeCall?.params).toEqual({ term_id: 901, data: 'claude auth login\n' });
    expect(String(writeCall?.params.data)).not.toContain('npm install');

    const termPanel = screen.getByTestId('harness-term-panel');
    expect(termPanel.textContent).toContain('内置登录终端');
    expect(termPanel.textContent).toContain('已发送登录命令');
    expect(EMOJI_RE.test(view.container.textContent ?? '')).toBe(false);

    // Push live PTY output & verify en-US 0-CJK / 0-emoji
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TERM_STREAM,
      payload: { term_id: 901, data: 'Open URL to sign in\n' },
    });
    await tick();
    expect(screen.getByTestId('harness-term-output').textContent).toContain('Open URL to sign in');

    prefsStore.setLang('en-US');
    await tick();
    expect(screen.getByTestId('harness-login-claude').textContent?.trim()).toBe('Terminal Sign In');
    expect(screen.getByTestId('harness-install-opencode').textContent?.trim()).toBe('One-click Upgrade');
    expect(termPanel.textContent).toContain('Built-in Sign-In Terminal');
    expect(CJK_RE.test(view.container.textContent ?? '')).toBe(false);
    expect(EMOJI_RE.test(view.container.textContent ?? '')).toBe(false);

    // Close terminal
    await fireEvent.click(screen.getByTestId('harness-term-close-btn'));
    await waitFor(() => expect(screen.queryByTestId('harness-term-panel')).toBeNull());
    expect(rpcCalls.some((c) => c.method === 'tool.term.close' && c.params.term_id === 901)).toBe(true);

    // Error fallback on BF_PROC_E_BAD_CWD
    prefsStore.setLang('zh-CN');
    failTermOpen = true;
    await fireEvent.click(screen.getByTestId('harness-login-claude'));
    await waitFor(() => expect(screen.getByTestId('harness-term-error')).toBeTruthy());
    expect(screen.getByTestId('harness-term-error').textContent).toContain('/tmp/no-such-dir');
    expect(view.container.textContent).not.toContain('BF_PROC_E_BAD_CWD');
    view.unmount();
  });

  it('TC-W76-588-L1-05 & L1-06: catalogStore push/force refresh + BotModelSubTab quoted JSON model IDs + DeepSeek thought_levels & legacy compat', async () => {
    const DS_OFF = '["deepseek-official","deepseek-v4-flash"]';
    const DS_FLASH = '["deepseek-account","deepseek-flash"]';
    const DS_PRO = '["deepseek-account","deepseek-v4-pro"]';

    let catalogListCalls = 0;
    const rpcLog: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      rpcLog.push({ method: req.method, params: parseReqParams(req) });
      if (req.method === 'catalog.list') {
        catalogListCalls += 1;
        return {
          ok: true,
          result: {
            vendors: [
              {
                id: 'deepseek',
                default_model: DS_OFF,
                models_live: true,
                thought_levels: ['off', 'low', 'high', 'max'],
                current_thought_level: 'high',
              },
            ],
            models: [
              { vendor: 'deepseek', id: DS_OFF, display_name: 'deepseek-v4-flash', context_window: 131072 },
              { vendor: 'deepseek', id: DS_FLASH, display_name: 'DeepSeek-V4.1-Flash', context_window: 131072 },
              { vendor: 'deepseek', id: DS_PRO, display_name: 'DeepSeek-V4-Pro', context_window: 131072 },
            ],
            hidden_model_keys: [],
          },
        };
      }
      if (req.method === 'tool.diag.harness') {
        return {
          ok: true,
          result: {
            harnesses: [
              { vendor: 'deepseek', exe_name: 'dsh', status: 'ok', version: '0.2.2-rc.5', path: '/usr/local/bin/dsh' },
            ],
          },
        };
      }
      if (req.method === 'agent.vendor.list') {
        return { ok: true, result: { vendors: [] } };
      }
      if (req.method === 'acct.env.check') {
        return { ok: true, result: { conflicts: [], detected: ['dsh'] } };
      }
      if (req.method === 'catalog.hidden_models.set' || req.method === 'chat.bot.update') {
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    // 1) catalogStore.init() + checkVendorEnvironment triggers force:true & parses thought_levels
    catalogStore.init();
    await checkVendorEnvironment('deepseek');
    expect(
      rpcLog.some((c) => c.method === 'tool.diag.harness' && c.params.force === true),
    ).toBe(true);
    expect(catalogStore.getLiveThoughtLevels('deepseek')).toEqual(['off', 'low', 'high', 'max']);
    expect(catalogStore.getLiveCurrentThought('deepseek')).toBe('high');

    // Push TOPIC_ACCT catalog_models_updated triggers automatic refreshCatalog
    const callsBeforePush = catalogListCalls;
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_ACCT,
      payload: { event: 'catalog_models_updated', vendor: 'deepseek' },
    });
    await waitFor(() => expect(catalogListCalls).toBeGreaterThan(callsBeforePush));

    // 2) Live vendor catalog + aggregateBaseModels preserve dsh models & legacy deepseek-chat/reasoner compat
    const liveCatalog = buildLiveVendorCatalog();
    const dsMeta = liveCatalog.find((v) => v.id === 'deepseek')!;
    expect(dsMeta.reasoningTiers).toEqual(['off', 'low', 'high', 'max']);
    expect(dsMeta.defaultTier).toBe('high');

    const dshBases = aggregateBaseModels({
      vendorId: 'deepseek',
      models: [DS_OFF, DS_FLASH, DS_PRO],
      modelLabels: dsMeta.modelLabels,
      vendorTiers: dsMeta.reasoningTiers,
      defaultTier: dsMeta.defaultTier,
    });
    expect(dshBases).toHaveLength(3);
    expect(dshBases.map((b) => b.baseId)).toEqual([DS_OFF, DS_FLASH, DS_PRO]);
    expect(dshBases.map((b) => b.label)).toEqual([
      'deepseek-v4-flash',
      'DeepSeek-V4.1-Flash',
      'DeepSeek-V4-Pro',
    ]);
    expect(dshBases[2]!.tiers).toEqual(['off', 'low', 'high', 'max']);

    const legacyBases = aggregateBaseModels({
      vendorId: 'deepseek',
      models: ['deepseek-chat', 'deepseek-reasoner'],
    });
    expect(legacyBases).toHaveLength(1);
    const legacyDs = findBaseModelForId(legacyBases, 'deepseek-chat');
    expect(legacyDs?.tiers).toEqual(['off', 'reasoner']);
    expect(resolveModelIdForTier(legacyDs, 'reasoner', 'deepseek-chat').modelId).toBe('deepseek-reasoner');

    // 3) BotModelSubTab renders all 3 DeepSeek models, toggles visibility preserving exact baseId, and saves bot.update verbatim
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p1',
        name: 'W76',
        description: '',
        workspacePath: '/tmp/w76',
        archived: false,
        managerBotId: 11,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      normalizeBot({
        id: 11,
        proj_id: 1,
        name: 'DeepSeek Bot',
        role: 'dev',
        vendor: 'deepseek',
        model: DS_OFF,
        reasoning_tier: 'high',
        perm_mode: 'default',
      }),
    ];

    const subView = render(BotModelSubTab, { projId: 1 });
    await tick();
    const visSection = screen.getByTestId('model-visibility-section') as HTMLDetailsElement;
    visSection.open = true;
    await fireEvent.click(screen.getByTestId('model-vis-vendor-deepseek'));
    await tick();

    const visList = screen.getByTestId('model-visibility-list');
    expect(visList.textContent).toContain('DeepSeek-V4.1-Flash');
    expect(visList.textContent).toContain('DeepSeek-V4-Pro');
    expect(visList.textContent).not.toContain('连接后自动同步模型列表');

    const proToggle = screen.getByTestId(`model-vis-toggle-deepseek-${DS_PRO}`);
    await fireEvent.click(proToggle);
    await waitFor(() =>
      expect(
        rpcLog.some(
          (c) =>
            c.method === 'catalog.hidden_models.set' &&
            Array.isArray(c.params.keys) &&
            c.params.keys.includes(`deepseek:${DS_PRO}`),
        ),
      ).toBe(true),
    );

    const modelSelect = screen.getByTestId('bot-model-name-11') as HTMLSelectElement;
    await fireEvent.change(modelSelect, { target: { value: DS_PRO } });
    await waitFor(() =>
      expect(
        rpcLog.some((c) => c.method === 'chat.bot.update' && c.params.model === DS_PRO),
      ).toBe(true),
    );
    subView.unmount();

    // 4) vendor-connection accurately reflects dsh local sign-in + API key
    const dsCliReady = resolveVendorConnectionState('deepseek', {
      harnessDiag: { deepseek: makeDiag('deepseek', 'ok', '0.2.2-rc.5') },
      providers: [],
    });
    expect(dsCliReady.status).toBe('connected');
    expect(dsCliReady.source).toBe('cli');
    expect(dsCliReady.shortBadge).toBe('就绪');

    const dsUnauth = resolveVendorConnectionState('deepseek', {
      harnessDiag: { deepseek: makeDiag('deepseek', 'unauthenticated', '0.2.2-rc.5') },
      providers: [],
    });
    expect(dsUnauth.status).toBe('unauthenticated');
    expect(dsUnauth.shortBadge).toBe('未登录');

    const dsUnconfigured = resolveVendorConnectionState('deepseek', {
      harnessDiag: { deepseek: makeDiag('deepseek', 'missing') },
      providers: [],
    });
    expect(dsUnconfigured.status).toBe('unconfigured');
    expect(dsUnconfigured.shortBadge).toBe('未配置');
  });
});

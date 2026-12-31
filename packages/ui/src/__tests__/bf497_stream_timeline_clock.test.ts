import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { RPC_LINK_IDS } from '@botflow/core/protocol';
import { resolveBotStatusDisplay } from '../lib/bot_status';
import { catalogStore, normalizeHarnessDiagItem } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { normalizeChatMessage } from '../bindings/chat_normalizers';
import {
  formatCompletedRelative,
  formatExactTimestamp,
  minuteClock,
} from '../bindings/minute_clock.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { StreamDeltaBatcher } from '../bindings/stream_batcher';
import { appendBlockEvent, normalizeTimelineBlocks } from '../bindings/stream_blocks';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import HandoffDivider from '../components/chat/HandoffDivider.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import MessageTimelineBlocks from '../components/chat/MessageTimelineBlocks.svelte';
import { toTimelineMsg } from '../components/chat/chat_timeline_merge';
import BotAvatar from '../components/common/BotAvatar.svelte';
import { mockRpcTransport } from './test_harness';

function makeBot(overrides: Partial<BotItem> = {}): BotItem {
  return {
    id: 901,
    projId: 1,
    groupId: null,
    name: 'SyncBot',
    role: '研发',
    vendor: 'claude',
    model: 'claude-sonnet-4-5',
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
    ...overrides,
  };
}

describe('BF-497, BF-490 & BF-496: Stream batching, 5929 resume, interleaved blocks, relative clock, handoff divider & avatar sync', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    streamStore.clearConv(9101);
    streamStore.clearConv(9102);
    streamStore.clearConv(9103);
    streamStore.clearConv(9104);
    chatStore.messagesByConv = {};
    presenceStore.byBot = {};
  });

  it('BF-497: StreamDeltaBatcher coalesces high-frequency text/thinking chunks and flushes synchronously on turn or terminal boundary', () => {
    vi.useFakeTimers();
    const flushes: Array<{ convId: number; turnId: number; text: string; thinking: string; count: number }> = [];
    const batcher = new StreamDeltaBatcher(
      (convId, batch) => {
        flushes.push({
          convId,
          turnId: batch.turnId,
          text: batch.textAppend,
          thinking: batch.thinkingAppend,
          count: batch.events.length,
        });
      },
      { hiddenIntervalMs: 33 },
    );

    // 1. Multiple chunks within one frame coalesce into a single flush with zero dropped characters
    batcher.enqueue(9101, 'thinking', '先查', { turn_id: 10, bot_id: 1 }, 1000, 1);
    batcher.enqueue(9101, 'thinking', '源码', { turn_id: 10, bot_id: 1 }, 1002, 1);
    batcher.enqueue(9101, 'text', '你好', { turn_id: 10, bot_id: 1 }, 1005, 2);
    batcher.enqueue(9101, 'text', '世界', { turn_id: 10, bot_id: 1 }, 1008, 2);
    expect(flushes).toHaveLength(0);
    expect(batcher.hasPending(9101)).toBe(true);

    // Turn boundary immediately flushes turn 10 before buffering turn 11
    batcher.enqueue(9101, 'text', '新轮次', { turn_id: 11, bot_id: 1 }, 1010, 1);
    expect(flushes).toHaveLength(1);
    expect(flushes[0]).toEqual({
      convId: 9101,
      turnId: 10,
      text: '你好世界',
      thinking: '先查源码',
      count: 4,
    });

    // Synchronous terminal flush delivers turn 11 immediately and leaves 0 pending work
    expect(batcher.flushConvNow(9101)).toBe(true);
    expect(flushes).toHaveLength(2);
    expect(flushes[1]?.text).toBe('新轮次');
    expect(batcher.hasPending()).toBe(false);
    batcher.dispose();

    // 2. streamStore.enqueueStreamDelta flushes pending text before applying terminal 'done' event
    streamStore.enqueueStreamDelta({ conv_id: 9102, turn_id: 20, bot_id: 901, kind: 'text', delta: '前半段', block_seq: 1 });
    streamStore.enqueueStreamDelta({ conv_id: 9102, turn_id: 20, bot_id: 901, kind: 'text', delta: '后半段', block_seq: 1 });
    streamStore.enqueueStreamDelta({ conv_id: 9102, turn_id: 20, bot_id: 901, kind: 'done', elapsed_ms: 1200, finished_at_ms: 1_765_780_005_000 });
    const doneState = streamStore.get(9102);
    expect(doneState?.active).toBe(false);
    expect(chatStore.getStreamingMessage(9102, undefined, 20)?.content).toBe('前半段后半段');
    expect(doneState?.finishedAtMs).toBe(1_765_780_005_000);
  });

  it('BF-497: streamStore.resumeActiveStreams calls 5929 chat.stream.resume, restores partial text/blocks idempotently, and degrades gracefully on error', async () => {
    const calledLinks: number[] = [];
    mockRpcTransport(async (req) => {
      calledLinks.push(req.linkId);
      if (req.linkId === RPC_LINK_IDS['chat.stream.resume']) {
        return {
          ok: true,
          result: {
            ok: true,
            active_streams: [
              {
                conv_id: 9103,
                turn_id: 408,
                bot_id: 901,
                active: true,
                phase: 'streaming',
                started_at_ms: 1_765_780_000_000,
                block_seq: 3,
                text: '当前已输出的半截正文',
                thinking: '先查代码',
                blocks: [
                  { seq: 1, kind: 'thinking', text: '先查代码' },
                  { seq: 2, kind: 'tool', tool_id: 'call_1', name: 'read_file', status: 'done', summary: 'a.c' },
                  { seq: 3, kind: 'text', text: '当前已输出的半截正文' },
                ],
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const count1 = await streamStore.resumeActiveStreams();
    expect(count1).toBe(1);
    expect(calledLinks).toContain(RPC_LINK_IDS['chat.stream.resume']);

    const st1 = streamStore.get(9103)!;
    const msg1 = chatStore.getStreamingMessage(9103, st1.activeMsgId, 408)!;
    expect(st1.active).toBe(true);
    expect(st1.turnId).toBe(408);
    expect(msg1.content).toBe('当前已输出的半截正文');
    expect(msg1.thinking).toBe('先查代码');
    expect(msg1.blocks).toHaveLength(3);

    // Calling resume a second time with same snapshot must be idempotent (never double-concatenates text)
    const count2 = await streamStore.resumeActiveStreams(9103);
    expect(count2).toBe(1);
    expect(chatStore.getStreamingMessage(9103, undefined, 408)?.content).toBe('当前已输出的半截正文');

    // Older turn_id snapshot must be ignored
    const staleCount = streamStore.hydrateResumeSnapshot([
      { conv_id: 9103, turn_id: 400, bot_id: 901, active: true, text: '旧轮次覆盖尝试' },
    ]);
    expect(staleCount).toBe(0);
    expect(streamStore.get(9103)?.turnId).toBe(408);

    // Graceful degradation when core lacks 5929
    mockRpcTransport(async () => ({
      ok: false,
      error: { code: -32601, name: 'RPC_NOT_FOUND', message: 'method not found' },
    }));
    await expect(streamStore.resumeActiveStreams()).resolves.toBe(0);
  });

  it('BF-497: MessageTimelineBlocks renders interleaved thinking/tool/text blocks in chronological order while preserving legacy flat MessageBubble path', () => {
    let blocks = appendBlockEvent([], { kind: 'thinking', chunk: '先读配置文件', blockSeq: 1 }).blocks;
    blocks = appendBlockEvent(blocks, {
      kind: 'tool',
      blockSeq: 2,
      tool: { id: 't1', name: 'read_file', status: 'done', summary: 'config.json' },
    }).blocks;
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: '第一段中间说明文字', blockSeq: 3 }).blocks;
    blocks = appendBlockEvent(blocks, {
      kind: 'tool',
      blockSeq: 4,
      tool: { id: 't2', name: 'run_command', status: 'done', summary: 'vitest' },
    }).blocks;
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: '第二段最终结论', blockSeq: 5 }).blocks;

    expect(blocks.map((b) => b.kind)).toEqual(['thinking', 'tool', 'text', 'tool', 'text']);

    const view = render(MessageTimelineBlocks, {
      blocks,
      status: 'done',
      streaming: false,
    });
    const root = screen.getByTestId('msg-timeline-blocks');
    const html = root.innerHTML;
    expect(html.indexOf('第一段中间说明文字')).toBeGreaterThan(-1);
    expect(html.indexOf('第二段最终结论')).toBeGreaterThan(html.indexOf('第一段中间说明文字'));
    // Two distinct TurnProcessPanels sandwiching the intermediate text
    expect(root.querySelectorAll('[data-testid="turn-process-toggle"]').length).toBe(2);
    view.unmount();

    // Persisted blocks_json string parses identically
    const parsed = normalizeTimelineBlocks(JSON.stringify(blocks));
    expect(parsed).toHaveLength(5);

    // Legacy flat message without blocks renders without msg-timeline-blocks
    const flatMsg = toTimelineMsg({
      id: 701,
      convId: 9101,
      convSeq: 1,
      senderRole: 'assistant',
      senderName: 'SyncBot',
      content: '纯老消息正文',
      status: 'SENT',
      createdAtMs: 1_765_780_000_000,
    });
    const flatView = render(MessageBubble, { msg: flatMsg });
    expect(screen.queryByTestId('msg-timeline-blocks')).toBeNull();
    expect(flatView.container.textContent).toContain('纯老消息正文');
    flatView.unmount();
  });

  it('BF-497: minuteClock formats relative completed time & exact timestamp tooltip on MessageBubble', () => {
    const baseMs = 1_765_780_000_000;
    expect(formatCompletedRelative(baseMs, baseMs + 25_000)).toBe('刚刚完成');
    expect(formatCompletedRelative(baseMs, baseMs + 25_000, { pendingReview: true })).toBe('已完成 · 刚刚 · 待审阅');
    expect(formatCompletedRelative(baseMs, baseMs + 5 * 60_000)).toBe('已完成 · 5 分钟前');
    expect(formatCompletedRelative(baseMs, baseMs + 5 * 60_000, { pendingReview: true })).toBe(
      '已完成 · 5 分钟前 · 待审阅',
    );
    expect(formatCompletedRelative(baseMs, baseMs + 2 * 3600_000)).toBe('已完成 · 2 小时前');
    expect(formatCompletedRelative(baseMs, baseMs + 3 * 86_400_000)).toBe('已完成 · 3 天前');
    expect(formatCompletedRelative(baseMs, baseMs + 7 * 60_000, { compact: true })).toBe('已完成 · 7分前');
    expect(formatExactTimestamp(baseMs)).toMatch(/^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}$/);

    minuteClock.tickNow(baseMs + 4 * 60_000);
    const completedMsg = toTimelineMsg(
      normalizeChatMessage({
        id: 702,
        conv_id: 9101,
        conv_seq: 2,
        sender_type: 'bot',
        sender_name: 'SyncBot',
        body_text: '任务已收口',
        status: 'SENT',
        created_ms: baseMs - 3000,
        finished_at_ms: baseMs,
      }),
    );
    const view = render(MessageBubble, { msg: completedMsg, pendingReview: true });
    const rel = screen.getByTestId('msg-completed-rel-702');
    expect(rel.textContent?.trim()).toBe('已完成 · 4 分钟前 · 待审阅');
    expect(rel.getAttribute('title')).toBe(formatExactTimestamp(baseMs));
    view.unmount();
  });

  it('BF-490: HandoffDivider renders session_handoff card_json collapsed by default and toggles summary + session IDs on click', async () => {
    const normalized = normalizeChatMessage({
      id: 801,
      conv_id: 9101,
      conv_seq: 9,
      sender_type: 'system',
      msg_kind: 'session_handoff',
      body_text: 'fallback text',
      card_json: JSON.stringify({
        kind: 'handoff',
        reason: 'context_watermark',
        old_sess: 'sess_old_1234567890abcd',
        new_sess: 'sess_new_9876543210wxyz',
        summary: '已完成核心 RPC 对齐，下一班继续跑全量回归。',
      }),
      created_ms: 1_765_780_000_000,
    });
    expect(normalized.msgKind).toBe('session_handoff');
    expect(normalized.cardMeta?.kind).toBe('handoff');

    const view = render(HandoffDivider, { msg: toTimelineMsg(normalized) });
    expect(screen.getByTestId('msg-handoff-divider-801')).toBeTruthy();
    const toggle = screen.getByTestId('msg-handoff-toggle-801');
    expect(toggle.getAttribute('aria-expanded')).toBe('false');
    expect(toggle.textContent).toContain('上下文水位达限');
    expect(screen.queryByTestId('msg-handoff-summary-801')).toBeNull();

    await fireEvent.click(toggle);
    expect(toggle.getAttribute('aria-expanded')).toBe('true');
    const summaryEl = screen.getByTestId('msg-handoff-summary-801');
    expect(summaryEl.textContent).toContain('已完成核心 RPC 对齐，下一班继续跑全量回归。');
    expect(summaryEl.textContent).toContain('sess_o…abcd');
    expect(summaryEl.textContent).toContain('sess_n…wxyz');

    await fireEvent.click(toggle);
    expect(screen.queryByTestId('msg-handoff-summary-801')).toBeNull();
    view.unmount();
  });

  // BF-520 (04_w1_test_cases.md §0.2 approved expectation update):
  // bot-status.ts is now a pure projection of backend presenceStore (single source of truth).
  it('BF-496 / BF-520: resolveBotStatusDisplay & BotAvatar synchronize strictly with presenceStore and never downgrade busy to thinking', () => {
    const bot = makeBot({ id: 901, vendor: 'claude' });
    workspaceStore.bots = [bot];
    catalogStore.harnessDiag = {
      claude: normalizeHarnessDiagItem({
        vendor: 'claude',
        status: 'ok',
        path: '/usr/local/bin/claude',
        logged_in: true,
      }),
    };
    catalogStore.lastRefreshedAt = Date.now();
    presenceStore.ingestTopicBot({ bot_id: 901, presence_seq: 1, state: 'THINKING', can_stop: true });

    // 1. Presence THINKING -> 'thinking' synchronized to BotAvatar
    expect(resolveBotStatusDisplay(bot).status).toBe('thinking');
    const av1 = render(BotAvatar, { botId: 901 });
    expect(screen.getByTestId('bot-status-dot').getAttribute('data-status')).toBe('thinking');
    av1.unmount();

    // 2. Presence STREAMING (busy) + stale thinking stream -> MUST NOT downgrade busy to thinking!
    presenceStore.ingestTopicBot({ bot_id: 901, presence_seq: 2, state: 'STREAMING', can_stop: true });
    streamStore.ingestStreamDelta({ conv_id: 9104, turn_id: 31, bot_id: 901, kind: 'phase', phase: 'thinking' });
    expect(resolveBotStatusDisplay(bot).status).toBe('busy');

    // 3. Presence STREAMING -> 'busy' synchronized across multiple BotAvatars
    const avA = render(BotAvatar, { botId: 901 });
    const avB = render(BotAvatar, { botId: 901 });
    const dots = screen.getAllByTestId('bot-status-dot');
    expect(dots).toHaveLength(2);
    expect(dots.every((d) => d.getAttribute('data-status') === 'busy')).toBe(true);
    avA.unmount();
    avB.unmount();
  });
});

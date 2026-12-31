import fs from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { chatStore } from '../bindings/chat.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { HEARTBEAT_RESUME_COOLDOWN_MS, streamStore } from '../bindings/stream.svelte';
import { DEPRECATED_LEGACY_STREAM_EVENTS } from '../bindings/stream_event_apply';
import {
  getStreamMessageSink,
  isInConnectingGraceWindow,
  isPresenceBusyForSelfHeal,
  registerStreamMessageSink,
  setCrossNodeUidLookup,
  tryAcquireThrottledConvWindow,
} from '../bindings/stream_turn_helpers';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const BINDINGS_DIR = path.resolve(import.meta.dirname, '../bindings');

describe('BF-869 Streaming FSM Offload (-3,350L, 12f->3f) -> 5929 + turn_delta/turn_snapshot', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
    streamStore.resetForHostSwitch();
    streamStore.clearVisibleConvOverride();
    routerStore.convId = 86901;
    streamStore.setVisibleConv(86901, true);
  });

  afterEach(() => {
    vi.useRealTimers();
    mockRpcTransport(null);
    streamStore.resetForHostSwitch();
    streamStore.clearVisibleConvOverride();
  });

  it('T1: verifies 9 legacy FSM files deleted, stream_blocks drops thinking_dedupe, LOC caps hold, and locked W2-2 exports exist', () => {
    const deleted = [
      'stream_cancel_hb_ops.ts',
      'stream_lifecycle_ops.ts',
      'stream_metrics.ts',
      'stream_sink.ts',
      'stream_store_ops.ts',
      'stream_store_reset.ts',
      'stream_telemetry_builders.ts',
      'stream_transitions.ts',
      'stream_visibility.ts',
    ];
    for (const f of deleted) {
      expect(fs.existsSync(path.join(BINDINGS_DIR, f)), `${f} should be deleted`).toBe(false);
    }

    const blocksSrc = fs.readFileSync(path.join(BINDINGS_DIR, 'stream_blocks.ts'), 'utf8');
    expect(blocksSrc).not.toContain('thinking_dedupe');

    expect(fs.readFileSync(path.join(BINDINGS_DIR, 'stream.svelte.ts'), 'utf8').split('\n').length).toBeLessThanOrEqual(301);
    expect(fs.readFileSync(path.join(BINDINGS_DIR, 'stream_event_apply.ts'), 'utf8').split('\n').length).toBeLessThanOrEqual(221);
    expect(fs.readFileSync(path.join(BINDINGS_DIR, 'stream_turn_helpers.ts'), 'utf8').split('\n').length).toBeLessThanOrEqual(181);

    // Locked cross-track W2-2 exports
    expect(typeof registerStreamMessageSink).toBe('function');
    expect(typeof getStreamMessageSink).toBe('function');
    expect(typeof setCrossNodeUidLookup).toBe('function');
    expect(typeof isPresenceBusyForSelfHeal).toBe('function');
    expect(typeof isInConnectingGraceWindow).toBe('function');
    expect(typeof tryAcquireThrottledConvWindow).toBe('function');
    expect(HEARTBEAT_RESUME_COOLDOWN_MS).toBe(3_000);
  });

  it('T2: consumes canonical TOPIC_TURN_STREAM(5) turn_delta (text/thinking/tool_start/tool_update/tool_end) & hard-drops all 7 legacy events', () => {
    const cid = 86901;
    streamStore.init();

    // All 7 deprecated legacy events MUST be hard-dropped
    for (const legacyEv of [
      'acp.chunk',
      'acp.thought',
      'acp.heartbeat',
      'acp.tool',
      'acp.phase',
      'acp.terminal',
      'turn.segment_reset',
    ]) {
      expect(DEPRECATED_LEGACY_STREAM_EVENTS.has(legacyEv)).toBe(true);
      streamStore.ingestStreamDelta({
        event: legacyEv,
        conv_id: cid,
        turn_id: 1,
        turn_uid: 'tu_legacy',
        bot_id: 9,
        text: 'SHOULD_DROP',
        delta: 'SHOULD_DROP',
      });
    }
    expect(streamStore.getHot(cid)).toBeNull();
    expect(chatStore.getMessages(cid)).toHaveLength(0);

    // Canonical turn_delta sequence: thinking -> tool_start -> tool_update -> tool_end -> text
    pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TURN_STREAM,
      payload: {
        event: 'turn_delta',
        conv_id: cid,
        turn_id: 10,
        turn_uid: 'tu_10',
        bot_id: 9,
        msg_id: 1001,
        delta_kind: 'thinking',
        block_idx: 0,
        step_kind: 'thought',
        seq: 1,
        text: 'Analyzing contract...',
      },
    });
    streamStore.flushPending(cid);
    expect(streamStore.getHot(cid)?.phase).toBe('thinking');

    streamStore.ingestStreamDelta({
      event: 'turn_delta',
      conv_id: cid,
      turn_id: 10,
      turn_uid: 'tu_10',
      bot_id: 9,
      msg_id: 1001,
      delta_kind: 'tool_start',
      block_idx: 1,
      step_kind: 'tool',
      seq: 2,
      tool_id: 't_read',
      tool_name: 'read_file',
      status: 'running',
      summary: 'FROZEN_RPC_PUSH_CONTRACT.json',
    });
    expect(streamStore.getHot(cid)?.phase).toBe('tool_calling');

    streamStore.ingestStreamDelta({
      event: 'turn_delta',
      conv_id: cid,
      turn_id: 10,
      turn_uid: 'tu_10',
      bot_id: 9,
      msg_id: 1001,
      delta_kind: 'tool_update',
      block_idx: 1,
      seq: 3,
      tool_id: 't_read',
      tool_name: 'read_file',
      status: 'running',
      summary: 'reading lines 1-200',
    });

    streamStore.ingestStreamDelta({
      event: 'turn_delta',
      conv_id: cid,
      turn_id: 10,
      turn_uid: 'tu_10',
      bot_id: 9,
      msg_id: 1001,
      delta_kind: 'tool_end',
      block_idx: 1,
      seq: 4,
      tool_id: 't_read',
      tool_name: 'read_file',
      status: 'done',
      summary: 'read 200 lines',
      ms: 42,
    });

    // Duplicate/older seq=4 MUST be ignored
    streamStore.ingestStreamDelta({
      event: 'turn_delta',
      conv_id: cid,
      turn_id: 10,
      turn_uid: 'tu_10',
      bot_id: 9,
      msg_id: 1001,
      delta_kind: 'text',
      block_idx: 2,
      seq: 4,
      text: 'DUPLICATE_SEQ',
    });
    expect(chatStore.getMessages(cid)[0]?.content ?? '').not.toContain('DUPLICATE_SEQ');

    streamStore.ingestStreamDelta({
      event: 'turn_delta',
      conv_id: cid,
      turn_id: 10,
      turn_uid: 'tu_10',
      bot_id: 9,
      msg_id: 1001,
      delta_kind: 'text',
      block_idx: 2,
      seq: 5,
      text: 'Canonical reply body.',
    });
    expect(streamStore.getHot(cid)?.phase).toBe('streaming');
    const msg = chatStore.getMessages(cid).find((m) => m.id === 1001);
    expect(msg?.content).toBe('Canonical reply body.');
    expect(msg?.thinking).toBe('Analyzing contract...');
    expect(msg?.toolSteps?.[0]).toMatchObject({ id: 't_read', name: 'read_file', status: 'done' });
  });

  it('T3: handles all 5 turn_snapshot reasons (phase/heartbeat+working_silent/segment_reset/resume/terminal), telemetry, plan, session_epoch, and ignores post-terminal stale deltas', async () => {
    const cid = 86901;

    // 1) phase + heartbeat + working_silent + telemetry + plan
    streamStore.ingestStreamDelta({
      event: 'turn_snapshot',
      reason: 'heartbeat',
      conv_id: cid,
      turn_id: 20,
      turn_uid: 'tu_20',
      bot_id: 9,
      msg_id: 2001,
      session_epoch: 1,
      working_silent: true,
      plan: [
        { id: 'p1', title: 'Audit', status: 'done' },
        { id: 'p2', title: 'Cut FSM', status: 'in_progress' },
      ],
      telemetry: {
        ttft_ms: 180,
        output_tps: 45.5,
        input_tokens: 1200,
        output_tokens: 300,
        cached_tokens: 900,
        elapsed_ms: 2100,
        context_used_tokens: 1500,
        context_window_tokens: 100_000,
        context_source: 'authoritative',
        model: 'gemini-4-neon-high',
        cost_usd: 0.012,
      },
    });
    const hb = streamStore.getHot(cid)!;
    expect(hb.active).toBe(true);
    expect(hb.phase).toBe('working_silent');
    expect(hb.plan).toHaveLength(2);
    expect(hb.ttftMs).toBe(180);
    expect(hb.tps).toBe(45.5);
    expect(hb.contextUsed).toBe(1500);
    expect(hb.contextSize).toBe(100_000);
    expect(hb.contextRatio).toBeCloseTo(0.015, 4);
    expect(hb.costUsd).toBeCloseTo(0.012, 4);

    // 2) segment_reset switches to next_msg_id cleanly
    streamStore.ingestStreamDelta({
      event: 'turn_snapshot',
      reason: 'segment_reset',
      conv_id: cid,
      turn_id: 20,
      turn_uid: 'tu_20',
      bot_id: 9,
      flushed_msg_id: 2001,
      next_msg_id: 2002,
      next_conv_seq: 8,
    });
    expect(streamStore.getHot(cid)?.activeMsgId).toBe(2002);
    expect(streamStore.getHot(cid)?.activeConvSeq).toBe(8);
    expect(streamStore.getHot(cid)?.plan).toEqual([]);

    // 3) 5929 chat.stream.resume directly overwrites ActiveTurnView via turn_snapshot(reason='resume')
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.stream.resume') {
        return {
          ok: true,
          result: {
            active: true,
            active_stream: {
              conv_id: cid,
              turn_id: 20,
              turn_uid: 'tu_20',
              bot_id: 9,
              msg_id: 2002,
              phase: 'streaming',
              blocks: [
                { block_idx: 0, kind: 'thinking', text: 'Resumed thought' },
                { block_idx: 1, kind: 'text', text: 'Resumed authoritative text' },
              ],
            },
          },
        };
      }
      return { ok: true, result: {} };
    });
    const resumedCount = await streamStore.resumeActiveStreams(cid);
    expect(resumedCount).toBe(1);
    expect(chatStore.getMessages(cid).find((m) => m.id === 2002)?.content).toBe('Resumed authoritative text');

    // 4) terminal snapshot (error with err_code/err_msg/abort_reason) + stale delta rejection
    streamStore.ingestStreamDelta({
      event: 'turn_snapshot',
      reason: 'terminal',
      conv_id: cid,
      turn_id: 20,
      turn_uid: 'tu_20',
      bot_id: 9,
      terminal_msg_id: 2002,
      phase: 'error',
      abort_reason: 'upstream_timeout',
      can_continue: true,
      err_code: 'E_UPSTREAM',
      err_msg: 'Upstream timed out',
      elapsed_ms: 4200,
    });
    const term = streamStore.getHot(cid)!;
    expect(term.active).toBe(false);
    expect(term.authoritativeTerminal).toBe(true);
    expect(term.finalMsgId).toBe(2002);
    expect(term.abortReason).toBe('upstream_timeout');
    expect(term.errorCode).toBe('E_UPSTREAM');
    expect(term.errorMessage).toBe('Upstream timed out');
    expect(presenceStore.get(9).state).toBe('IDLE');

    // Stale turn_delta for same turn after terminal MUST be ignored
    streamStore.ingestStreamDelta({
      event: 'turn_delta',
      conv_id: cid,
      turn_id: 20,
      turn_uid: 'tu_20',
      bot_id: 9,
      msg_id: 2002,
      delta_kind: 'text',
      seq: 99,
      text: 'STALE_AFTER_TERMINAL',
    });
    expect(streamStore.getHot(cid)?.active).toBe(false);
    expect(chatStore.getMessages(cid).find((m) => m.id === 2002)?.content).not.toContain('STALE_AFTER_TERMINAL');

    // 5) session_epoch bump resets seq watermark for new turn cleanly
    streamStore.ingestStreamDelta({
      event: 'turn_delta',
      conv_id: cid,
      turn_id: 21,
      turn_uid: 'tu_21',
      bot_id: 9,
      msg_id: 2005,
      session_epoch: 2,
      delta_kind: 'text',
      seq: 1,
      text: 'New epoch ok',
    });
    expect(streamStore.getHot(cid)?.active).toBe(true);
    expect(chatStore.getMessages(cid).find((m) => m.id === 2005)?.content).toBe('New epoch ok');
  });

  it('T4: AGENTS.md §8.4 virtual-clock composite regression (0 120s watchdog / 0 cancel-hb polling + 60Hz deltas + segment_reset + 5929 resume + terminal)', async () => {
    const realNow = performance.now.bind(performance);
    const tStart = realNow();
    vi.useFakeTimers();
    const cid = 86901;
    let resumeCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.stream.resume') {
        resumeCalls += 1;
        return {
          ok: true,
          result: {
            active: true,
            active_stream: {
              conv_id: cid,
              turn_id: 30,
              turn_uid: 'tu_30',
              bot_id: 9,
              msg_id: 3002,
              phase: 'streaming',
              blocks: [{ block_idx: 0, kind: 'text', text: 'Seg2 resumed ' }],
            },
          },
        };
      }
      return { ok: true, result: {} };
    });

    // 60Hz burst of 60 turn_delta chunks on segment 1
    for (let i = 1; i <= 60; i += 1) {
      streamStore.enqueueStreamDelta({
        event: 'turn_delta',
        conv_id: cid,
        turn_id: 30,
        turn_uid: 'tu_30',
        bot_id: 9,
        msg_id: 3001,
        delta_kind: 'text',
        block_idx: 0,
        seq: i,
        text: `c${i} `,
      });
      await vi.advanceTimersByTimeAsync(16);
    }
    streamStore.flushPending(cid);
    expect(chatStore.getMessages(cid).find((m) => m.id === 3001)?.content).toContain('c60 ');

    // Advance 300s with zero 120s watchdog firing (0 polling RPCs)
    await vi.advanceTimersByTimeAsync(300_000);
    expect(resumeCalls).toBe(0);
    expect(streamStore.getHot(cid)?.active).toBe(true);

    // Segment reset -> 5929 resume -> terminal done
    streamStore.ingestStreamDelta({
      event: 'turn_snapshot',
      reason: 'segment_reset',
      conv_id: cid,
      turn_id: 30,
      turn_uid: 'tu_30',
      bot_id: 9,
      flushed_msg_id: 3001,
      next_msg_id: 3002,
    });
    expect(await streamStore.resumeActiveStreams(cid)).toBe(1);
    expect(resumeCalls).toBe(1);

    // markCancelling has 0 polling RPCs and settles stuck cancelling after bounded 5s one-shot timer
    streamStore.markCancelling(cid);
    expect(streamStore.getHot(cid)?.phase).toBe('cancelling');
    await vi.advanceTimersByTimeAsync(5_050);
    expect(resumeCalls).toBe(1);
    expect(streamStore.getHot(cid)?.active).toBe(false);

    // Terminal snapshot cleanly closes turn
    streamStore.ingestStreamDelta({
      event: 'turn_snapshot',
      reason: 'terminal',
      conv_id: cid,
      turn_id: 30,
      turn_uid: 'tu_30',
      bot_id: 9,
      terminal_msg_id: 3002,
      phase: 'done',
      elapsed_ms: 950,
    });
    expect(streamStore.getHot(cid)?.active).toBe(false);
    expect(realNow() - tStart).toBeLessThan(3_000);
  });
});

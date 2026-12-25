import { cleanup, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { resolveBotStatusDisplay } from '../lib/bot-status';
import { chatStore } from '../stores/chat.svelte';
import { presenceStore } from '../stores/presence.svelte';
import { routerStore } from '../stores/router.svelte';
import { streamStore } from '../stores/stream.svelte';
import { StreamDeltaBatcher } from '../stores/stream_batcher';
import { isNonAuthoritativeSameTurnLiveEvent, isStaleStreamTurn } from '../stores/stream_metrics';
import { workspaceStore } from '../stores/workspace.svelte';
import { normalizeBot, normalizeProject } from '../stores/workspace_normalizers';
import ChatPane from '../view/chat/ChatPane.svelte';
import TurnProcessPanel from '../view/chat/TurnProcessPanel.svelte';
import { formatProcessHeaderLabel } from '../view/chat/turn-process-model';
import { mockRpcTransport } from './test_harness';

describe('#23308: I-2 leading-edge, I-3 first-second feedback, stream_metrics anti-swallow, and single-visible-conv iron law', () => {
  const FG_CONV = 233081;
  const BG_CONV = 233082;
  const FG_BOT = 88101;
  const BG_BOT = 88102;

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    mockRpcTransport(null);
    streamStore.clearVisibleConvOverride();
    streamStore.clearConv(FG_CONV);
    streamStore.clearConv(BG_CONV);
    routerStore.convId = 0;
    routerStore.activePane = 'home';
    presenceStore.byBot = {};
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    workspaceStore.projects = [];
    workspaceStore.bots = [];
  });

  it('I-2: StreamDeltaBatcher leadingEdge flushes first thinking & text chunk at 0ms, coalesces within 16ms, and re-arms after >=16ms idle', () => {
    vi.useFakeTimers();
    const flushes: Array<{ kind: string; payload: string }> = [];
    const batcher = new StreamDeltaBatcher(
      (_cid, batch) => {
        flushes.push({
          kind: batch.thinkingAppend ? 'thinking' : 'text',
          payload: batch.thinkingAppend || batch.textAppend,
        });
      },
      { leadingEdge: true, leadingCooldownMs: 16, hiddenIntervalMs: 80 },
    );

    // 1. First thinking chunk flushes at 0ms immediately
    batcher.enqueue(FG_CONV, 'thinking', '首思', { turn_id: 1, bot_id: FG_BOT }, 1000, 1);
    expect(flushes).toEqual([{ kind: 'thinking', payload: '首思' }]);

    // 2. Subsequent chunks inside 16ms window coalesce
    batcher.enqueue(FG_CONV, 'text', '甲', { turn_id: 1, bot_id: FG_BOT }, 1004, 2);
    batcher.enqueue(FG_CONV, 'text', '乙', { turn_id: 1, bot_id: FG_BOT }, 1008, 2);
    expect(flushes).toHaveLength(1);
    batcher.flushConvNow(FG_CONV);
    expect(flushes).toEqual([
      { kind: 'thinking', payload: '首思' },
      { kind: 'text', payload: '甲乙' },
    ]);

    // 3. After >=16ms idle gap, next text chunk flushes synchronously at 0ms again
    batcher.enqueue(FG_CONV, 'text', '丙', { turn_id: 1, bot_id: FG_BOT }, 1030, 2);
    expect(flushes).toEqual([
      { kind: 'thinking', payload: '首思' },
      { kind: 'text', payload: '甲乙' },
      { kind: 'text', payload: '丙' },
    ]);
    batcher.dispose();
  });

  it('I-3: formatProcessHeaderLabel keeps 0ms initial text (BF-518) and surfaces immediate sub-second progress at >=250ms with aligned first tick', async () => {
    vi.useFakeTimers();
    expect(
      formatProcessHeaderLabel({
        isStreaming: true,
        isPreOutputPhase: true,
        phase: 'sending',
        phaseLabel: '',
        toolCount: 0,
        displayMs: 0,
      }),
    ).toBe('发送至主电脑…');
    expect(
      formatProcessHeaderLabel({
        isStreaming: true,
        isPreOutputPhase: true,
        phase: 'sending',
        phaseLabel: '',
        toolCount: 0,
        displayMs: 260,
      }),
    ).toBe('发送至主电脑… · 0s');

    const startedAt = Date.now();
    const view = render(TurnProcessPanel, {
      status: 'streaming',
      phase: 'sending',
      startedAt,
      convId: FG_CONV,
    });
    expect(view.container.textContent).toContain('发送至主电脑…');
    vi.advanceTimersByTime(260);
    await tick();
    expect(view.container.textContent).toContain('0s');
    view.unmount();
  });

  it('88278 stream_metrics defense: non-authoritative same-turnUid live events recover instead of staying stuck on done and trigger throttled resync', async () => {
    const called: string[] = [];
    mockRpcTransport(async (req) => {
      called.push(req.method);
      if (req.method === 'chat.stream.resume') return { ok: true, result: { active: false } };
      if (req.method === 'chat.snapshot') {
        return {
          ok: true,
          result: {
            presences: [{ bot_id: FG_BOT, state_name: 'THINKING', boot_epoch: 10, presence_seq: 2, active_conv_id: FG_CONV }],
          },
        };
      }
      return { ok: true, result: {} };
    });

    // Soft non-authoritative finish (finishedAtMs > 0, finalMsgId = 0, authoritativeTerminal = false) while Follower presence lags IDLE
    streamStore.ingestStreamDelta({
      conv_id: FG_CONV,
      turn_id: 401,
      turn_uid: 'turn_steer_401',
      bot_id: FG_BOT,
      kind: 'thinking',
      delta: '第一段思考',
    });
    streamStore.finishConv(FG_CONV, { turnId: 401, turnUid: 'turn_steer_401' });
    const settled = streamStore.getHot(FG_CONV)!;
    expect(settled.active).toBe(false);
    expect(settled.authoritativeTerminal).toBe(false);
    expect(isNonAuthoritativeSameTurnLiveEvent(settled, 'turn_steer_401', 'thinking')).toBe(true);
    expect(isStaleStreamTurn(settled, 401, false, 'turn_steer_401', { kind: 'thinking', botBusyOnSameTurn: false })).toBe(false);

    // Live steered thinking arrives while presence is still lagged IDLE -> recovers active stream AND triggers throttled resync
    streamStore.enqueueStreamDelta({
      conv_id: FG_CONV,
      turn_id: 401,
      turn_uid: 'turn_steer_401',
      bot_id: FG_BOT,
      kind: 'thinking',
      delta: '插队续跑思考',
    });
    expect(streamStore.getHot(FG_CONV)?.active).toBe(true);
    await new Promise((r) => setTimeout(r, 10));
    expect(called).toContain('chat.stream.resume');
    expect(called).toContain('chat.snapshot');
    expect(presenceStore.get(FG_BOT).state).toBe('THINKING');

    // Authoritative terminal ('done') must STILL reject late chunks and trigger 0 extra resyncs
    const callsBeforeTerminal = called.length;
    streamStore.ingestStreamDelta({
      conv_id: FG_CONV,
      turn_id: 401,
      turn_uid: 'turn_steer_401',
      bot_id: FG_BOT,
      kind: 'done',
    });
    expect(streamStore.getHot(FG_CONV)?.authoritativeTerminal).toBe(true);
    streamStore.enqueueStreamDelta({
      conv_id: FG_CONV,
      turn_id: 401,
      turn_uid: 'turn_steer_401',
      bot_id: FG_BOT,
      kind: 'thinking',
      delta: '终态后迟到碎片',
    });
    expect(streamStore.getHot(FG_CONV)?.active).toBe(false);
    expect(called.length).toBe(callsBeforeTerminal);
  });

  it('Owner Iron Law: ONLY visible conv (routerStore.convId) accumulates high-frequency streaming text; background convs update lightweight status dot only and resume on switch', async () => {
    const fgBot = normalizeBot({ id: FG_BOT, proj_id: 1, name: 'FgBot', vendor: 'agy', model: 'gemini-4-neon-high', is_manager: true });
    const bgBot = normalizeBot({ id: BG_BOT, proj_id: 1, name: 'BgBot', vendor: 'agy', model: 'gemini-4-neon-high' });
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'BF', work_dir: '/repo', manager_bot_id: FG_BOT })];
    workspaceStore.bots = [fgBot, bgBot];
    chatStore.conversations = [
      { id: FG_CONV, projId: 1, title: 'FgBot', isGroup: false, dissolved: false, memberBotIds: [FG_BOT], unreadCount: 0, pinned: false },
      { id: BG_CONV, projId: 1, title: 'BgBot', isGroup: false, dissolved: false, memberBotIds: [BG_BOT], unreadCount: 0, pinned: false },
    ];

    routerStore.convId = FG_CONV;
    const sinkDeltaSpy = vi.spyOn(chatStore, 'applyStreamingDelta');

    // Foreground conv accumulates text immediately at 0ms leading-edge
    streamStore.enqueueStreamDelta({ conv_id: FG_CONV, turn_id: 1, turn_uid: 'fg_1', bot_id: FG_BOT, kind: 'text', delta: '前台正文' });
    expect(chatStore.getMessages(FG_CONV)[0]?.content).toBe('前台正文');
    const callsAfterFg = sinkDeltaSpy.mock.calls.length;

    // Background conv receives 40 high-frequency thinking + text chunks:
    // MUST NOT accumulate message body into chatStore or trigger redundant byConv re-allocations on steady-state chunks!
    streamStore.enqueueStreamDelta({ conv_id: BG_CONV, turn_id: 2, turn_uid: 'bg_2', bot_id: BG_BOT, kind: 'thinking', delta: '后台思考0' });
    const bgStateAfterFirstThinking = streamStore.byConv[BG_CONV];
    expect(bgStateAfterFirstThinking?.active).toBe(true);
    expect(bgStateAfterFirstThinking?.phase).toBe('thinking');
    expect(bgStateAfterFirstThinking?.backgroundDeferred).toBe(true);
    expect(resolveBotStatusDisplay(bgBot).status).toBe('thinking');

    for (let i = 1; i <= 20; i += 1) {
      streamStore.enqueueStreamDelta({ conv_id: BG_CONV, turn_id: 2, turn_uid: 'bg_2', bot_id: BG_BOT, kind: 'thinking', delta: `思考${i}` });
    }
    // Exact same object reference — 0 reactive byConv fanout during steady-state background thinking chunks
    expect(streamStore.byConv[BG_CONV]).toBe(bgStateAfterFirstThinking);

    streamStore.enqueueStreamDelta({ conv_id: BG_CONV, turn_id: 2, turn_uid: 'bg_2', bot_id: BG_BOT, kind: 'text', delta: '后台正文0' });
    const bgStateAfterFirstText = streamStore.byConv[BG_CONV];
    expect(bgStateAfterFirstText?.phase).toBe('streaming');
    expect(resolveBotStatusDisplay(bgBot).status).toBe('busy');

    for (let i = 1; i <= 20; i += 1) {
      streamStore.enqueueStreamDelta({ conv_id: BG_CONV, turn_id: 2, turn_uid: 'bg_2', bot_id: BG_BOT, kind: 'text', delta: `正文${i}` });
    }
    expect(streamStore.byConv[BG_CONV]).toBe(bgStateAfterFirstText);
    // 0 high-frequency message accumulation in chatStore for background conv
    expect(chatStore.getMessages(BG_CONV)).toHaveLength(0);
    expect(sinkDeltaSpy.mock.calls.length).toBe(callsAfterFg);
    sinkDeltaSpy.mockRestore();

    // Switching ChatPane into BG_CONV immediately triggers chat.stream.resume + history catch-up
    const resumedConvs: number[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') return { ok: true, result: { items: [] } };
      if (req.method === 'chat.stream.resume') {
        const parsedBody = JSON.parse(new TextDecoder().decode(req.bodyBytes) || '{}') as Record<string, unknown>;
        const payload = (parsedBody.params ?? parsedBody) as Record<string, unknown>;
        const cid = Number(payload.conv_id ?? 0);
        resumedConvs.push(cid);
        return {
          ok: true,
          result: {
            active: true,
            active_stream: {
              conv_id: BG_CONV,
              turn_id: 2,
              turn_uid: 'bg_2',
              bot_id: BG_BOT,
              active: true,
              phase: 'streaming',
              reply_text: '从服务端拉齐的完整正文',
            },
          },
        };
      }
      return { ok: true, result: {} };
    });

    routerStore.convId = BG_CONV;
    const pane = render(ChatPane, { convId: BG_CONV, projId: 1, paneVisible: true });
    await tick();
    await new Promise((r) => setTimeout(r, 15));
    expect(resumedConvs).toContain(BG_CONV);
    expect(streamStore.getHot(BG_CONV)?.backgroundDeferred).toBe(false);
    expect(chatStore.getMessages(BG_CONV).some((m) => m.content.includes('从服务端拉齐的完整正文'))).toBe(true);
    pane.unmount();
  });
});

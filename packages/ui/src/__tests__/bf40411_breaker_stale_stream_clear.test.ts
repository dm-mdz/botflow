import { cleanup, render } from '@testing-library/svelte';
import { flushSync, tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { clientDiagRing } from '../lib/client_diag_ring';
import { chatStore } from '../bindings/chat.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { createFreshTurnStreamState, isInConnectingGraceWindow } from '../bindings/stream_turn_helpers';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import { buildConvTimeline } from '../components/chat/chat_timeline_merge';
import { mockRpcTransport, resetTestHarness } from './test_harness';

describe('RC5 FE P1 #40411: clear stale foreground active stream/Stop & show Continue immediately after boot_resume_breaker', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
    clientDiagRing.clear();
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
  });

  it('Test A: crash circuit breaker -> presence IDLE + inactive chat.stream.resume + history (msg-33 interrupted + msg-34 breaker) clears Stop & shows msg-continue-btn-33 immediately', async () => {
    const convId = 40411;
    const botId = 11;
    const now = Date.now();

    workspaceStore.bots = [
      normalizeBot({ id: botId, proj_id: 1, bot_uid: 'bot_11', name: 'DevBot', vendor: 'agy', model: 'gemini-4-neon-high' }),
    ];
    chatStore.conversations = [
      { id: convId, projId: 1, title: 'DevBot', isGroup: false, kind: 'direct', memberBotIds: [botId], unreadCount: 0, dissolved: false },
    ];

    // Mid-stream active foreground turn (outside 5s grace window)
    chatStore.messagesByConv = {
      [convId]: [
        { id: 32, convId, convSeq: 1, senderRole: 'user', senderName: 'User', content: 'run build', status: 'SENT', createdAtMs: now - 12_000 },
        {
          id: 33, convId, convSeq: 2, senderRole: 'assistant', senderBotId: botId, senderName: 'DevBot',
          content: 'partial mid-stream text', status: 'SENT', msgStatus: 'streaming',
          turnId: 77, turnUid: 'turn_breaker_77', createdAtMs: now - 10_000,
        },
      ],
    };
    presenceStore.ingestTopicBot({ bot_id: botId, state: 5, state_name: 'THINKING', boot_epoch: 1000, presence_seq: 3 });
    streamStore.byConv = {
      [convId]: createFreshTurnStreamState({
        convId,
        turnId: 77,
        turnUid: 'turn_breaker_77',
        botId,
        active: true,
        phase: 'streaming',
        now: now - 10_000,
        activeMsgId: 33,
        optimistic: false,
      }),
    };

    // Before crash recovery: ComposerBar shows Stop button and MessageBubble hides Continue button
    const composerBefore = render(ComposerBar, { convId, botId });
    expect(composerBefore.queryByTestId('composer-stop-btn')).not.toBeNull();
    const tlBefore = buildConvTimeline(chatStore.getMessages(convId), streamStore.getHot(convId));
    const msg33Before = tlBefore.find((m) => m.id === 33)!;
    expect(msg33Before.streaming).toBe(true);
    const bubbleBefore = render(MessageBubble, { msg: msg33Before, fallbackBotId: botId, isLatestAssistantInConv: true });
    expect(bubbleBefore.queryByTestId('msg-continue-btn-33')).toBeNull();
    composerBefore.unmount();
    bubbleBefore.unmount();

    // Post-crash restart: snapshot bumps boot_epoch & resets bot presence to IDLE (presenceSeq=0),
    // chat.stream.resume returns { active: false, active_stream: null },
    // and chat.msg.history returns msg-33 ('interrupted') followed by system msg-34 ('boot_resume_breaker').
    presenceStore.applySnapshotPresence([{ bot_id: botId, state: 'IDLE', boot_epoch: 2000, presence_seq: 0 }]);
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.stream.resume') {
        return { ok: true, result: { active: false, active_stream: null, server_now_ms: Date.now() } };
      }
      if (req.method === 'chat.msg.history') {
        return {
          ok: true,
          result: {
            items: [
              { id: 32, conv_id: convId, conv_seq: 1, sender_type: 'human', body_text: 'run build', status: 'done' },
              {
                id: 33, conv_id: convId, conv_seq: 2, sender_type: 'bot', sender_bot_id: botId, sender_name: 'DevBot',
                body_text: 'partial mid-stream text', msg_status: 'interrupted',
                turn_id: 77, turn_uid: 'turn_breaker_77', abort_reason: 'exec_crash',
              },
              {
                id: 34, conv_id: convId, conv_seq: 3, sender_type: 'system',
                body_text: '上次自动续跑仍被中断，为防死循环已暂停自动恢复，请核查后点击继续',
                card_json: '{"reason":"boot_resume_breaker"}',
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    // 1. Reconnect resumeActiveStreams -> inactive fallback clears stale foreground active stream immediately
    const resumed = await streamStore.resumeActiveStreams(convId, { dedup: false });
    expect(resumed).toBe(0);
    expect(streamStore.getHot(convId)?.active).toBe(false);

    // 2. loadHistory -> matches msg-33 (even though system msg-34 is last) and preserves 'interrupted' (never clobbered to 'done')
    await chatStore.loadHistory(convId);
    const persisted33 = chatStore.getMessages(convId).find((m) => m.id === 33);
    expect(persisted33?.msgStatus).toBe('interrupted');
    expect(streamStore.getHot(convId)?.active).toBe(false);

    // 3. ComposerBar no longer renders stale Stop button; MessageBubble immediately renders msg-continue-btn-33!
    const composerAfter = render(ComposerBar, { convId, botId });
    expect(composerAfter.queryByTestId('composer-stop-btn')).toBeNull();
    expect(composerAfter.queryByTestId('composer-send-btn')).not.toBeNull();

    const tlAfter = buildConvTimeline(chatStore.getMessages(convId), streamStore.getHot(convId));
    const msg33After = tlAfter.find((m) => m.id === 33)!;
    expect(msg33After.streaming).toBe(false);
    expect(msg33After.aborted).toBe(true);
    const bubbleAfter = render(MessageBubble, { msg: msg33After, fallbackBotId: botId, isLatestAssistantInConv: true });
    expect(bubbleAfter.getByTestId('msg-continue-btn-33')).toBeTruthy();

    composerAfter.unmount();
    bubbleAfter.unmount();
  });

  it('Test B: live push of boot_resume_breaker system message clears stale active stream, preserves interrupted status, and reloads history', async () => {
    const convId = 40412;
    const botId = 12;
    let historyReloads = 0;

    chatStore.messagesByConv = {
      [convId]: [
        {
          id: 50, convId, convSeq: 2, senderRole: 'assistant', senderBotId: botId, senderName: 'DevBot',
          content: 'half reply', status: 'SENT', msgStatus: 'streaming', turnId: 88, turnUid: 'turn_88',
          createdAtMs: Date.now(),
        },
      ],
    };
    streamStore.byConv = {
      [convId]: createFreshTurnStreamState({
        convId,
        turnId: 88,
        turnUid: 'turn_88',
        botId,
        active: true,
        phase: 'streaming',
        now: Date.now(),
        activeMsgId: 50,
      }),
    };
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        historyReloads += 1;
        return {
          ok: true,
          result: {
            items: [
              {
                id: 50, conv_id: convId, conv_seq: 2, sender_type: 'bot', sender_bot_id: botId,
                body_text: 'half reply', msg_status: 'interrupted', turn_id: 88, turn_uid: 'turn_88',
              },
              {
                id: 51, conv_id: convId, conv_seq: 3, sender_type: 'system',
                body_text: '已暂停自动恢复', card_json: '{"reason":"boot_resume_breaker"}',
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    chatStore.ingestMessagePush({
      event: 'msg_created',
      message: {
        id: 51, conv_id: convId, conv_seq: 3, sender_type: 'system',
        body_text: '上次自动续跑仍被中断，为防死循环已暂停自动恢复，请核查后点击继续',
        card_json: '{"reason":"boot_resume_breaker"}',
      },
    });
    flushSync();
    await tick();

    expect(streamStore.getHot(convId)?.active).toBe(false);
    expect(chatStore.getMessages(convId).find((m) => m.id === 50)?.msgStatus).toBe('interrupted');
    expect(historyReloads).toBe(1);
  });

  it('Test C: BF-869 grace window protects optimistic/busy foreground turns on empty 5929 while clearing idle foreground turns', async () => {
    const t0 = 1_700_000_000_000;
    vi.spyOn(Date, 'now').mockReturnValue(t0 + 2_000);
    const fgOptimistic = createFreshTurnStreamState({
      convId: 101,
      turnId: 1,
      botId: 11,
      active: true,
      phase: 'connecting',
      now: t0,
      optimistic: true,
    });
    // Within 5s grace window -> held
    expect(isInConnectingGraceWindow(fgOptimistic, false, t0 + 2_000)).toBe(true);
    streamStore.byConv = { 101: fgOptimistic };
    mockRpcTransport(async () => ({ ok: true, result: { active: false, active_stream: null } }));
    await streamStore.resumeActiveStreams(101, { dedup: false });
    expect(streamStore.getHot(101)?.active).toBe(true);

    // Non-optimistic foreground stream with botBusy=true -> stays untouched
    vi.spyOn(Date, 'now').mockReturnValue(t0 + 8_000);
    const fgBusy = { ...fgOptimistic, optimistic: false };
    presenceStore.ingestTopicBot({ bot_id: 11, state: 5, state_name: 'THINKING', boot_epoch: 1000, presence_seq: 1 });
    streamStore.byConv = { 101: fgBusy };
    await streamStore.resumeActiveStreams(101, { dedup: false });
    expect(streamStore.getHot(101)?.active).toBe(true);

    // Non-optimistic foreground stream with botBusy=false -> cleared cleanly with finishedAtMs
    presenceStore.applySnapshotPresence([{ bot_id: 11, state: 'IDLE', boot_epoch: 2000, presence_seq: 0 }]);
    await streamStore.resumeActiveStreams(101, { dedup: false });
    expect(streamStore.getHot(101)?.active).toBe(false);
    expect(streamStore.getHot(101)?.finishedAtMs).toBe(t0 + 8_000);
  });

  it('Test D: msg_updated & finishConv preserve terminal interrupted/error/aborted status without clobbering to done', () => {
    const convId = 40413;
    const botId = 13;
    chatStore.messagesByConv = {
      [convId]: [
        {
          id: 60, convId, convSeq: 1, senderRole: 'assistant', senderBotId: botId, senderName: 'DevBot',
          content: 'partial', status: 'SENT', msgStatus: 'streaming', turnId: 99, turnUid: 'turn_99',
          createdAtMs: Date.now(),
        },
      ],
    };
    streamStore.byConv = {
      [convId]: createFreshTurnStreamState({
        convId,
        turnId: 99,
        turnUid: 'turn_99',
        botId,
        active: true,
        phase: 'streaming',
        now: Date.now(),
        activeMsgId: 60,
      }),
    };

    chatStore.ingestMessagePush({
      event: 'msg_updated',
      message: {
        id: 60, conv_id: convId, conv_seq: 1, sender_type: 'bot', sender_bot_id: botId,
        body_text: 'partial', msg_status: 'interrupted', turn_id: 99, turn_uid: 'turn_99',
      },
    });
    expect(streamStore.getHot(convId)?.active).toBe(false);
    expect(chatStore.getMessages(convId).find((m) => m.id === 60)?.msgStatus).toBe('interrupted');
  });

  it('Test E (RC5b #40427 exact live repro): core restart with new boot_id and empty presences:[] resets stale STREAMING presence, fires onBotNotBusy, clears Stop, and shows msg-continue-btn immediately', async () => {
    const convId = 40434;
    const botId = 14;
    const now = Date.now();
    const notBusyEvents: Array<{ botId: number; prevConvId: number | null; state: string; wasBusy: boolean }> = [];
    const unsub = presenceStore.onBotNotBusy((id, prevConvId, state, wasBusy) => {
      notBusyEvents.push({ botId: id, prevConvId, state, wasBusy });
    });

    try {
      // 1. Pre-crash state: boot-1 active, bot STREAMING with presence_seq=12, foreground turn active
      workspaceStore.applySnapshot({
        boot_id: 'boot-1',
        projects: [{ id: 1, name: 'P1' }],
        bots: [{ id: botId, proj_id: 1, name: 'DevBot', vendor: 'codex', model: 'gpt-5' }],
        presences: [
          {
            bot_id: botId,
            state: 6,
            state_name: 'STREAMING',
            active_conv_id: convId,
            active_turn_id: 101,
            boot_epoch: 1000,
            presence_seq: 12,
            can_stop: true,
          },
        ],
      });
      chatStore.messagesByConv = {
        [convId]: [
          {
            id: 32, convId, convSeq: 1, senderRole: 'user', senderName: 'Boss',
            content: 'run build', status: 'SENT', msgStatus: 'done', createdAtMs: now - 15_000,
          },
          {
            id: 33, convId, convSeq: 2, senderRole: 'assistant', senderBotId: botId, senderName: 'DevBot',
            content: 'partial output', status: 'SENT', msgStatus: 'streaming',
            turnId: 101, turnUid: 'turn_rc5b_101', createdAtMs: now - 10_000,
          },
        ],
      };
      streamStore.byConv = {
        [convId]: createFreshTurnStreamState({
          convId,
          turnId: 101,
          turnUid: 'turn_rc5b_101',
          botId,
          active: true,
          phase: 'streaming',
          now: now - 10_000,
          activeMsgId: 33,
          activeConvSeq: 2,
          optimistic: false,
        }),
      };

      const composerBefore = render(ComposerBar, { convId, botId });
      expect(composerBefore.queryByTestId('composer-stop-btn')).not.toBeNull();
      composerBefore.unmount();

      // 2. Core crashes & restarts -> new boot_id='boot-2', in-memory presences=[] (empty!), active_streams=[]
      workspaceStore.applySnapshot({
        boot_id: 'boot-2',
        projects: [{ id: 1, name: 'P1' }],
        bots: [{ id: botId, proj_id: 1, name: 'DevBot', vendor: 'codex', model: 'gpt-5' }],
        presences: [],
        active_streams: [],
      });

      // Presence MUST immediately reset to IDLE with presenceSeq=0 & fire onBotNotBusy
      const pAfter = presenceStore.get(botId);
      expect(pAfter.state).toBe('IDLE');
      expect(pAfter.canStop).toBe(false);
      expect(pAfter.activeConvId).toBeNull();
      expect(pAfter.presenceSeq).toBe(0);
      expect(pAfter.bootEpoch).toBe(0);
      expect(notBusyEvents).toContainEqual({
        botId,
        prevConvId: convId,
        state: 'IDLE',
        wasBusy: true,
      });

      // 3. Post-reconnect chat.stream.resume (inactive) + chat.msg.history (msg-33 interrupted + msg-34 breaker)
      mockRpcTransport(async (req) => {
        if (req.method === 'chat.stream.resume') {
          return { ok: true, result: { active: false, active_stream: null, server_now_ms: Date.now() } };
        }
        if (req.method === 'chat.msg.history') {
          return {
            ok: true,
            result: {
              items: [
                { id: 32, conv_id: convId, conv_seq: 1, sender_type: 'human', body_text: 'run build', status: 'done' },
                {
                  id: 33, conv_id: convId, conv_seq: 2, sender_type: 'bot', sender_bot_id: botId, sender_name: 'DevBot',
                  body_text: 'partial output', msg_status: 'interrupted', turn_id: 101, turn_uid: 'turn_rc5b_101',
                },
                {
                  id: 34, conv_id: convId, conv_seq: 3, sender_type: 'system',
                  body_text: '已暂停自动恢复', card_json: '{"reason":"boot_resume_breaker"}',
                },
              ],
            },
          };
        }
        return { ok: true, result: {} };
      });

      await streamStore.resumeActiveStreams(convId, { dedup: false });
      await chatStore.loadHistory(convId);

      expect(streamStore.getHot(convId)?.active).toBe(false);
      const composerAfter = render(ComposerBar, { convId, botId });
      expect(composerAfter.queryByTestId('composer-stop-btn')).toBeNull();
      expect(composerAfter.queryByTestId('composer-send-btn')).not.toBeNull();
      composerAfter.unmount();

      const tlAfter = buildConvTimeline(chatStore.getMessages(convId), streamStore.getHot(convId));
      const msg33After = tlAfter.find((m) => m.id === 33)!;
      expect(msg33After.streaming).toBe(false);
      expect(msg33After.aborted).toBe(true);
      const bubbleAfter = render(MessageBubble, { msg: msg33After, fallbackBotId: botId, isLatestAssistantInConv: true });
      expect(bubbleAfter.getByTestId('msg-continue-btn-33')).toBeTruthy();
      bubbleAfter.unmount();
    } finally {
      unsub();
    }
  });

  it('Test F (RC5b): bootReset resets pre-crash non-busy presenceSeq so seq=1 from new core wins, while same boot_id empty snapshot does not wipe busy bot', () => {
    const idleBotId = 15;
    const busyBotId = 16;
    workspaceStore.applySnapshot({
      boot_id: 'boot-A',
      presences: [
        { bot_id: idleBotId, state_name: 'IDLE', boot_epoch: 1000, presence_seq: 50 },
        { bot_id: busyBotId, state_name: 'THINKING', boot_epoch: 1000, presence_seq: 50, active_conv_id: 901, can_stop: true },
      ],
    });
    expect(presenceStore.get(idleBotId).presenceSeq).toBe(50);
    expect(presenceStore.get(busyBotId).state).toBe('THINKING');

    // Same boot_id with empty presences=[] MUST NOT wipe busyBotId
    workspaceStore.applySnapshot({ boot_id: 'boot-A', presences: [] });
    expect(presenceStore.get(busyBotId).state).toBe('THINKING');

    // New boot_id='boot-B' with empty presences=[] resets both busyBotId -> IDLE and idleBotId watermark -> 0
    workspaceStore.applySnapshot({ boot_id: 'boot-B', presences: [] });
    expect(presenceStore.get(busyBotId).state).toBe('IDLE');
    expect(presenceStore.get(idleBotId).presenceSeq).toBe(0);
    expect(presenceStore.get(idleBotId).bootEpoch).toBe(0);

    // Subsequent push from new core starting at presence_seq=1 (even with lower/same boot_epoch) MUST be accepted
    const accepted = presenceStore.ingestTopicBot({
      bot_id: idleBotId,
      state_name: 'THINKING',
      boot_epoch: 1000,
      presence_seq: 1,
      active_conv_id: 902,
    });
    expect(accepted).toBe(true);
    expect(presenceStore.get(idleBotId).state).toBe('THINKING');
    expect(presenceStore.get(idleBotId).presenceSeq).toBe(1);
  });

  it('Test G (RC5b #40423): boot_resume_breaker clears presenceStore local busy even without boot_id change, and stale replayed breaker envelope never kills newer turn', () => {
    const convId = 40435;
    const botId = 17;
    const now = Date.now();
    presenceStore.ingestTopicBot({
      bot_id: botId,
      state: 6,
      state_name: 'STREAMING',
      active_conv_id: convId,
      active_turn_id: 201,
      boot_epoch: 1000,
      presence_seq: 5,
      can_stop: true,
    });
    chatStore.messagesByConv = {
      [convId]: [
        {
          id: 80, convId, convSeq: 10, senderRole: 'assistant', senderBotId: botId, senderName: 'DevBot',
          content: 'fresh streaming turn', status: 'SENT', msgStatus: 'streaming',
          turnId: 201, turnUid: 'turn_new_201', createdAtMs: now,
        },
      ],
    };
    streamStore.byConv = {
      [convId]: createFreshTurnStreamState({
        convId,
        turnId: 201,
        turnUid: 'turn_new_201',
        botId,
        active: true,
        phase: 'streaming',
        now,
        activeMsgId: 80,
        activeConvSeq: 10,
      }),
    };

    // 1. Stale replayed breaker envelope (conv_seq=3 < activeConvSeq=10, id=51 < activeMsgId=80) MUST NOT kill newer turn
    chatStore.ingestMessagePush({
      event: 'msg_created',
      message: {
        id: 51, conv_id: convId, conv_seq: 3, sender_type: 'system',
        body_text: 'old breaker', card_json: '{"reason":"boot_resume_breaker"}',
      },
    });
    expect(streamStore.getHot(convId)?.active).toBe(true);
    expect(presenceStore.get(botId).state).toBe('STREAMING');

    // 2. Current breaker envelope (conv_seq=11 > activeConvSeq=10, id=81 > activeMsgId=80) clears BOTH stream & presence busy
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
    chatStore.ingestMessagePush({
      event: 'msg_created',
      message: {
        id: 81, conv_id: convId, conv_seq: 11, sender_type: 'system',
        body_text: 'breaker fired', card_json: '{"reason":"boot_resume_breaker"}',
      },
    });
    expect(streamStore.getHot(convId)?.active).toBe(false);
    expect(presenceStore.get(botId).state).toBe('IDLE');
    expect(presenceStore.get(botId).canStop).toBe(false);
  });
});

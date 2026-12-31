import { afterEach, describe, expect, it } from 'vitest';
import type { ChatMessage, ConversationItem } from '../bindings/chat_normalizers';
import {
  formatCompletedRelative,
  minuteClock,
  resolveBotLastCompleted,
  resolveMsgCompletedAtMs,
} from '../bindings/minute_clock.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore, type TurnStreamState } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { applyBotPushEvent, applyTurnStreamCompletedPush, type WorkspacePushContext } from '../bindings/workspace_push';
import { normalizeBot } from '../bindings/workspace_normalizers';

function makeMsg(partial: Partial<ChatMessage> & { id: number; convId: number; createdAtMs: number }): ChatMessage {
  return {
    convSeq: partial.id,
    senderRole: 'assistant',
    senderName: 'Bot',
    content: 'done',
    status: 'SENT',
    ...partial,
  };
}

function makeWorkspacePushCtx(): WorkspacePushContext {
  return {
    getProjects: () => workspaceStore.projects,
    setProjects: (next) => { workspaceStore.projects = next; },
    getBots: () => workspaceStore.bots,
    setBots: (next) => { workspaceStore.bots = next; },
    getRoles: () => workspaceStore.roles,
    setRoles: (next) => { workspaceStore.roles = next; },
    scheduleSyncReload: () => {},
  };
}

describe('W9.1 BF-598: Authoritative cross-conversation bot last completed time & clock alignment', () => {
  afterEach(() => {
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    workspaceStore.roles = [];
    presenceStore.byBot = {};
    streamStore.clearConv(100);
    streamStore.clearConv(200);
    streamStore.clearConv(300);
    minuteClock.tickNow();
  });

  it('TC-W91-598-U1: cold start with zero loaded messages uses authoritative snapshot bots/presences last_completed_at_ms', () => {
    const baseT = 1_765_800_000_000;
    workspaceStore.applySnapshot({
      projects: [{ id: 1, name: 'BotFlow', work_dir: '/repo', manager_bot_id: 10 }],
      bots: [
        {
          id: 10,
          proj_id: 1,
          name: 'ArchBot',
          role: '架构师',
          vendor: 'claude',
          model: 'claude-sonnet-4-5',
          exec_device_id: 'dev-mac-1',
          last_completed_at_ms: baseT,
        },
        {
          id: 11,
          proj_id: 1,
          name: 'FreshBot',
          role: '研发',
          vendor: 'claude',
          model: 'claude-sonnet-4-5',
          last_completed_at_ms: 0,
        },
      ],
      presences: [
        {
          bot_id: 10,
          state: 'IDLE',
          presence_seq: 1,
          last_completed_at_ms: baseT + 10_000,
        },
      ],
    });

    const bot10 = workspaceStore.getBot(10)!;
    const bot11 = workspaceStore.getBot(11)!;
    expect(bot10.lastCompletedAtMs).toBe(baseT + 10_000);
    expect(bot11.lastCompletedAtMs).toBeUndefined();
    expect(presenceStore.get(10).lastCompletedAtMs).toBe(baseT + 10_000);

    // Subsequent THINKING -> IDLE without last_completed_at_ms must NOT clear presence lastCompletedAtMs
    presenceStore.ingestTopicBot({ bot_id: 10, state: 'THINKING', presence_seq: 2, can_stop: true });
    expect(presenceStore.get(10).lastCompletedAtMs).toBe(baseT + 10_000);
    presenceStore.ingestTopicBot({ bot_id: 10, state: 'IDLE', presence_seq: 3, can_stop: false });
    expect(presenceStore.get(10).lastCompletedAtMs).toBe(baseT + 10_000);

    // Zero conversations / zero history loaded -> still resolves authoritative timestamp
    const done10 = resolveBotLastCompleted(bot10, [], () => [], () => null);
    expect(done10).toEqual({ finishedAtMs: baseT + 10_000, pendingReview: false });
    expect(formatCompletedRelative(done10!.finishedAtMs, baseT + 10_000 + 5 * 60_000, { compact: true })).toBe(
      '已完成 · 5分前',
    );
    expect(resolveBotLastCompleted(bot11, [], () => [], () => null)).toBeNull();
  });

  it('TC-W91-598-U2: takes max across dm_human, dm_bot & group while strictly isolating senderBotId in multi-bot conversations', () => {
    const T = 1_765_800_000_000;
    const botA = { id: 10, dmConvId: 100, projId: 1, lastCompletedAtMs: T };
    const convs: ConversationItem[] = [
      { id: 100, projId: 1, title: 'DM A', kind: 'dm_human', isGroup: false, dissolved: false, memberBotIds: [10], unreadCount: 0 },
      { id: 200, projId: 1, title: 'Bot-to-Bot', kind: 'dm_bot', isGroup: false, dissolved: false, memberBotIds: [10, 20], unreadCount: 0 },
      { id: 300, projId: 1, title: 'Team Group', kind: 'named_group', isGroup: true, dissolved: false, memberBotIds: [10, 20], unreadCount: 0 },
    ];
    const msgsByConv: Record<number, ChatMessage[]> = {
      100: [
        makeMsg({ id: 1, convId: 100, senderRole: 'assistant', senderBotId: 10, createdAtMs: T, finishedAtMs: T }),
        makeMsg({ id: 2, convId: 100, senderRole: 'user', createdAtMs: T + 5_000 }),
      ],
      200: [
        makeMsg({ id: 3, convId: 200, senderRole: 'assistant', senderBotId: 10, createdAtMs: T + 30_000, finishedAtMs: T + 30_000 }),
        makeMsg({ id: 4, convId: 200, senderRole: 'assistant', senderBotId: 20, createdAtMs: T + 60_000, finishedAtMs: T + 60_000 }),
      ],
      300: [
        makeMsg({ id: 5, convId: 300, senderRole: 'assistant', senderBotId: 20, createdAtMs: T + 90_000, finishedAtMs: T + 90_000 }),
      ],
    };

    // Bot A takes T+30s from dm_bot and completely ignores Bot B's T+60s / T+90s
    const resA = resolveBotLastCompleted(botA, convs, (cid) => msgsByConv[cid] ?? [], () => null);
    expect(resA).toEqual({ finishedAtMs: T + 30_000, pendingReview: false });

    // Bot B active in group(300) does NOT suppress Bot A's completed time
    const streams: Record<number, TurnStreamState | null> = {
      300: { active: true, botId: 20 } as TurnStreamState,
    };
    const resAWithOtherBusy = resolveBotLastCompleted(
      botA,
      convs,
      (cid) => msgsByConv[cid] ?? [],
      (cid) => streams[cid] ?? null,
    );
    expect(resAWithOtherBusy?.finishedAtMs).toBe(T + 30_000);

    // Bot A active in dm_bot(200) DOES suppress Bot A's completed label
    streams[200] = { active: true, botId: 10 } as TurnStreamState;
    const resAWhileBusy = resolveBotLastCompleted(
      botA,
      convs,
      (cid) => msgsByConv[cid] ?? [],
      (cid) => streams[cid] ?? null,
    );
    expect(resAWhileBusy).toBeNull();
  });

  it('TC-W91-598-U3: resolveMsgCompletedAtMs never adds elapsedMs or thinkingMs onto createdAtMs (eliminates future timestamp bug)', () => {
    expect(
      resolveMsgCompletedAtMs({
        createdAtMs: 100_000,
        elapsedMs: 120_000,
        thinkingMs: 90_000,
      }),
    ).toBe(100_000);
    expect(
      resolveMsgCompletedAtMs({
        createdAtMs: 100_000,
        finishedAtMs: 105_000,
        elapsedMs: 120_000,
      }),
    ).toBe(105_000);
    expect(resolveMsgCompletedAtMs({ createdAtMs: 0, elapsedMs: 50_000 })).toBe(0);
  });

  it('TC-W91-598-U4: live TOPIC_BOT(IDLE) & TOPIC_TURN_STREAM(done) monotonically advance lastCompletedAtMs, preserve execDeviceId & align minuteClock', () => {
    const nowWall = Date.now();
    const oldT = nowWall - 300_000;
    const newT = nowWall - 5_000;
    const newerT = nowWall - 1_000;

    workspaceStore.bots = [
      normalizeBot({
        id: 10,
        proj_id: 1,
        name: 'ArchBot',
        exec_device_id: 'dev-mac-1',
        last_completed_at_ms: oldT,
      }),
    ];
    const ctx = makeWorkspacePushCtx();

    // 1) TOPIC_BOT IDLE with empty exec_device_id + new last_completed_at_ms -> updates timestamp, preserves execDeviceId, aligns clock
    minuteClock.tickNow(oldT - 120_000);
    applyBotPushEvent(
      {
        bot_id: 10,
        state: 'IDLE',
        presence_seq: 5,
        exec_device_id: '',
        last_completed_at_ms: newT,
      },
      ctx,
    );
    expect(workspaceStore.getBot(10)?.lastCompletedAtMs).toBe(newT);
    expect(workspaceStore.getBot(10)?.execDeviceId).toBe('dev-mac-1');
    expect(minuteClock.nowMs).toBeGreaterThanOrEqual(newT);

    // 2) Stale smaller last_completed_at_ms does not regress
    applyBotPushEvent(
      {
        bot_id: 10,
        state: 'IDLE',
        presence_seq: 6,
        exec_device_id: '',
        last_completed_at_ms: oldT,
      },
      ctx,
    );
    expect(workspaceStore.getBot(10)?.lastCompletedAtMs).toBe(newT);

    // 3) TOPIC_TURN_STREAM normal done updates lastCompletedAtMs & aligns clock
    minuteClock.tickNow(oldT - 120_000);
    applyTurnStreamCompletedPush(
      {
        kind: 'done',
        bot_id: 10,
        conv_id: 200,
        finished_at_ms: newerT,
      },
      ctx,
    );
    expect(workspaceStore.getBot(10)?.lastCompletedAtMs).toBe(newerT);
    expect(minuteClock.nowMs).toBeGreaterThanOrEqual(newerT);

    // 4) Abnormal aborted/error turn_stream done MUST NOT overwrite lastCompletedAtMs
    applyTurnStreamCompletedPush(
      {
        kind: 'done',
        status: 'aborted',
        aborted: true,
        bot_id: 10,
        conv_id: 200,
        finished_at_ms: newerT + 99_000,
      },
      ctx,
    );
    expect(workspaceStore.getBot(10)?.lastCompletedAtMs).toBe(newerT);

    // 5) streamStore.finishConv non-cancelled & applyImmediateDelta(done) both align minuteClock
    streamStore.beginOptimisticSend(100, { botId: 10 });
    minuteClock.tickNow(oldT - 120_000);
    streamStore.finishConv(100);
    expect(minuteClock.nowMs).toBeGreaterThanOrEqual(newerT);

    streamStore.beginOptimisticSend(200, { botId: 10 });
    minuteClock.tickNow(oldT - 120_000);
    streamStore.ingestStreamDelta({ conv_id: 200, turn_id: 2, bot_id: 10, kind: 'done', finished_at_ms: newerT });
    expect(minuteClock.nowMs).toBeGreaterThanOrEqual(newerT);
  });

  it('TC-W91-598-U5: streamStore.resetForHostSwitch clears active streams without dropping authoritative bot lastCompletedAtMs', () => {
    const baseT = 1_765_800_000_000;
    streamStore.beginOptimisticSend(100, { botId: 10 });
    expect(streamStore.getHot(100)?.active).toBe(true);
    streamStore.resetForHostSwitch();
    expect(streamStore.getHot(100)).toBeNull();
    const done = resolveBotLastCompleted({ id: 10, dmConvId: 100, projId: 1, lastCompletedAtMs: baseT }, [], () => [], () => null);
    expect(done).toEqual({ finishedAtMs: baseT, pendingReview: false });
  });
});

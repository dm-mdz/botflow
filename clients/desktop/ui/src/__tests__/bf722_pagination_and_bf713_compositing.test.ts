import { cleanup, render, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore } from '../stores/chat.svelte';
import { streamStore } from '../stores/stream.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import { normalizeBot, normalizeProject } from '../stores/workspace_normalizers';
import { fetchBotHydratePage } from '../view/chat/bot-perspective-hydrator';
import * as ca from '../view/chat/chat-actions';
import ChatPane from '../view/chat/ChatPane.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function parseParams(req: { bodyBytes: Uint8Array }): Record<string, unknown> {
  const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
    params?: Record<string, unknown>;
  };
  return parsed.params ?? {};
}

function makeRawGroupMsg(convId: number, seq: number): Record<string, unknown> {
  return {
    id: convId * 10_000 + seq,
    conv_id: convId,
    conv_seq: seq,
    sender_type: 'human',
    sender_bot_id: 0,
    sender_name: '我',
    body_text: `QC40942 group ${convId} item ${String(seq).padStart(3, '0')}`,
    status: 'done',
    queue_state: 0,
    created_ms: 1_700_000_000_000 + seq * 1000,
  };
}

describe('BF-722 pagination/hasMore preservation & BF-713 Win D3D11 compositing guard', () => {
  beforeEach(() => {
    resetTestHarness();
    workspaceStore.projects = [
      normalizeProject({ id: 1, name: 'RC2 lab', work_dir: '/tmp/rc2', stage: 'dev' }),
    ];
    workspaceStore.bots = [
      normalizeBot({
        id: 101,
        proj_id: 1,
        name: 'Lab00',
        vendor: 'codex',
        model: 'gpt-5.4',
        reasoning_tier: 'medium',
        perm_mode: 'workspace_write',
        dm_conv_id: 10,
      }),
    ];
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    resetTestHarness();
  });

  it('BF-722: 5 groups (Group 5 = 205 msgs) x3 cycles + 12 perspective toggles + TTL expiry preserves 205->205->205 without truncating to 50', async () => {
    const groupConvs = [1, 2, 3, 4, 5].map((g) => ({
      id: g,
      projId: 1,
      title: `Test group ${g}`,
      kind: 'named_group',
      isGroup: true,
      dissolved: false,
      lastSeq: g === 5 ? 205 : 20,
      lastMsgMs: 1_700_000_300_000 + g,
      memberBotIds: [101],
    }));
    chatStore.conversations = [
      {
        id: 10,
        projId: 1,
        title: 'Lab00',
        kind: 'dm_human',
        isGroup: false,
        dissolved: false,
        lastSeq: 10,
        lastMsgMs: 1_700_000_350_000,
        memberBotIds: [101],
      },
      ...groupConvs,
    ];

    const historyByConv = new Map<number, Record<string, unknown>[]>([
      [10, Array.from({ length: 10 }, (_, i) => makeRawGroupMsg(10, i + 1))],
      ...groupConvs.map((g): [number, Record<string, unknown>[]] => [
        g.id,
        Array.from({ length: g.lastSeq ?? 0 }, (_, i) => makeRawGroupMsg(g.id, i + 1)),
      ]),
    ]);

    const seenLimits: Array<{ convId: number; limit: unknown; beforeSeq: unknown }> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        const p = parseParams(req);
        const cid = Number(p.conv_id);
        const beforeSeq = p.before_seq ? Number(p.before_seq) : 0;
        const rawLimit = p.limit;
        seenLimits.push({ convId: cid, limit: rawLimit, beforeSeq });
        // Mirrors C11 backend bf_rpc_dispatch_biz.c:1479 defaulting omitted limit to 50
        const lim = rawLimit && Number(rawLimit) > 0 ? Number(rawLimit) : 50;
        const all = historyByConv.get(cid) ?? [];
        const filtered = beforeSeq > 0 ? all.filter((m) => Number(m.conv_seq) < beforeSeq) : all;
        const slice = filtered.slice(-lim);
        const oldestReturned = slice.length > 0 ? Number(slice[0]!.conv_seq) : 0;
        const hasMore = oldestReturned > 1 && filtered.length > slice.length;
        return { ok: true, result: { has_more: hasMore, items: slice } };
      }
      return { ok: true, result: { items: [] } };
    });

    let fakeNow = 1_700_100_000_000;
    vi.spyOn(Date, 'now').mockImplementation(() => fakeNow);

    // Cycle 1: visit all 5 groups, paginate Group 5 from 100 -> 200 -> 205
    for (const g of [1, 2, 3, 4, 5]) {
      await ca.loadConvHistory(g, { ttlMs: ca.DEFAULT_HISTORY_REUSE_TTL_MS });
    }
    expect(chatStore.getMessages(5)).toHaveLength(100);
    expect(chatStore.hasMoreHistory(5)).toBe(true);

    const added1 = await chatStore.loadOlderHistory(5, 100);
    expect(added1).toBe(100);
    expect(chatStore.getMessages(5)).toHaveLength(200);
    expect(chatStore.hasMoreHistory(5)).toBe(true);

    const added2 = await chatStore.loadOlderHistory(5, 100);
    expect(added2).toBe(5);
    expect(chatStore.getMessages(5)).toHaveLength(205);
    expect(chatStore.hasMoreHistory(5)).toBe(false);

    // Cycles 2 & 3: 12 Bot<->Chat perspective toggles + TTL expiry (>15s) + sync reload w/o limit + Bot hydrate(40)
    for (let cycle = 2; cycle <= 3; cycle += 1) {
      for (let t = 0; t < 12; t += 1) {
        chatStore.setPerspective(10, t % 2 === 0 ? 'bot' : 'conv');
      }
      fakeNow += ca.DEFAULT_HISTORY_REUSE_TTL_MS + 5_000;

      // Bot perspective hydration requests limit=40 for group convs
      const hydrated = await fetchBotHydratePage(5, 40, ca.DEFAULT_HISTORY_REUSE_TTL_MS);
      expect(hydrated).not.toBeNull();
      chatStore.setConvMessagesBatch([hydrated!]);
      expect(chatStore.getMessages(5)).toHaveLength(205);
      expect(chatStore.hasMoreHistory(5)).toBe(false);

      // Sync/push reload calling chatStore.loadHistory(5) with omitted limit
      await chatStore.loadHistory(5);
      expect(chatStore.getMessages(5)).toHaveLength(205);
      expect(chatStore.getMessages(5)[0]?.convSeq).toBe(1);
      expect(chatStore.getMessages(5)[204]?.convSeq).toBe(205);
      expect(chatStore.hasMoreHistory(5)).toBe(false);

      // Visiting all 5 groups again after TTL expiry
      fakeNow += ca.DEFAULT_HISTORY_REUSE_TTL_MS + 5_000;
      for (const g of [1, 2, 3, 4, 5]) {
        await ca.loadConvHistory(g, { ttlMs: ca.DEFAULT_HISTORY_REUSE_TTL_MS });
      }
      expect(chatStore.getMessages(5)).toHaveLength(205);
    }

    // Every single chat.msg.history request explicitly sent a positive limit (never omitted -> silent 50 cap)
    expect(seenLimits.length).toBeGreaterThan(0);
    expect(seenLimits.every((c) => typeof c.limit === 'number' && c.limit > 0)).toBe(true);
  });

  it('BF-722: backend 50-row cap with has_more=true keeps load-older button visible in ChatPane & preserves partial pagination across reloads', async () => {
    chatStore.conversations = [
      {
        id: 5,
        projId: 1,
        title: 'Test group 5',
        kind: 'named_group',
        isGroup: true,
        dissolved: false,
        lastSeq: 205,
        lastMsgMs: 1_700_000_300_005,
        memberBotIds: [101],
      },
    ];
    const all205 = Array.from({ length: 205 }, (_, i) => makeRawGroupMsg(5, i + 1));

    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        const p = parseParams(req);
        const beforeSeq = p.before_seq ? Number(p.before_seq) : 0;
        // Backend caps page to 50 even when client requests 100, and returns authoritative has_more
        const filtered = beforeSeq > 0 ? all205.filter((m) => Number(m.conv_seq) < beforeSeq) : all205;
        const slice = filtered.slice(-50);
        const oldest = slice.length > 0 ? Number(slice[0]!.conv_seq) : 0;
        return { ok: true, result: { has_more: oldest > 1, items: slice } };
      }
      return { ok: true, result: { items: [] } };
    });

    const view = render(ChatPane, { projId: 1, convId: 5 });
    await waitFor(() => expect(chatStore.getMessages(5)).toHaveLength(50));
    expect(chatStore.hasMoreHistory(5)).toBe(true);
    await waitFor(() => expect(view.queryByTestId('load-older-btn')).not.toBeNull());

    // Paginate once to 100 rows (106..205), still hasMore=true
    const added = await chatStore.loadOlderHistory(5, 100);
    expect(added).toBe(50);
    expect(chatStore.getMessages(5)).toHaveLength(100);
    expect(chatStore.hasMoreHistory(5)).toBe(true);

    // Reload latest page (returns 156..205 with has_more=true): must NOT truncate 100->50 and must keep button!
    await chatStore.loadHistory(5);
    expect(chatStore.getMessages(5)).toHaveLength(100);
    expect(chatStore.getMessages(5)[0]?.convSeq).toBe(106);
    expect(chatStore.hasMoreHistory(5)).toBe(true);
    expect(view.queryByTestId('load-older-btn')).not.toBeNull();
    view.unmount();
  });

  it('BF-722: drops disjoint stale cache when server advanced with a gap so loadOlderHistory can fetch the gap cleanly', async () => {
    chatStore.conversations = [
      {
        id: 6,
        projId: 1,
        title: 'Gap group',
        kind: 'named_group',
        isGroup: true,
        dissolved: false,
        lastSeq: 250,
        lastMsgMs: 1_700_000_400_000,
        memberBotIds: [101],
      },
    ];
    // Seed cached seq 1..50
    chatStore.setConvMessagesBatch([
      {
        convId: 6,
        list: Array.from({ length: 50 }, (_, i) => ({
          id: 60_000 + i + 1,
          convId: 6,
          convSeq: i + 1,
          senderRole: 'user',
          senderName: '我',
          content: `old-${i + 1}`,
          status: 'SENT',
          queueState: 'SENT',
          msgStatus: 'done',
          createdAtMs: 1_700_000_000_000 + i * 1000,
        })),
        hasMore: false,
      },
    ]);
    // Server jumped ahead to seq 151..250 (gap 51..150)
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        const items = Array.from({ length: 100 }, (_, i) => makeRawGroupMsg(6, 151 + i));
        return { ok: true, result: { has_more: true, items } };
      }
      return { ok: true, result: { items: [] } };
    });

    await chatStore.loadHistory(6, 100);
    expect(chatStore.getMessages(6)).toHaveLength(100);
    expect(chatStore.getMessages(6)[0]?.convSeq).toBe(151);
    expect(chatStore.hasMoreHistory(6)).toBe(true);
    expect(streamStore.getHot(6)).toBeNull();
  });

  it('BF-713: pure non-UX Win D3D11 compositing guards preserve S1223-072211 timings & eliminate redundant will-change/isolation layers', async () => {
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    const stripCss = fsMod.readFileSync('src/view/home/home-bot-strip.css', 'utf8');
    const avatarCss = fsMod.readFileSync('src/view/common/bot-avatar.css', 'utf8');
    const taskBoardCss = fsMod.readFileSync('src/view/home/home-task-board.css', 'utf8');
    const homePaneCss = fsMod.readFileSync('src/view/home/home-pane.css', 'utf8');
    const observerTs = fsMod.readFileSync('src/view/common/avatar-visibility-observer.ts', 'utf8');

    // No redundant permanent will-change layer pinning on HomeBotStrip or BotAvatar
    expect(stripCss).not.toMatch(/will-change\s*:/);
    expect(avatarCss).not.toMatch(/will-change\s*:/);

    // Containment on Home card grids and avatars (preserving BF-617 stage stacking isolation)
    expect(taskBoardCss).toMatch(/\.bf-htb-card\s*\{[^}]*contain:\s*layout style;/s);
    expect(homePaneCss).toMatch(/\.bf-hc-card\s*\{[^}]*contain:\s*layout style;/s);
    expect(avatarCss).toMatch(/\.bf-avatar\s*\{[^}]*contain:\s*layout style;/s);
    expect(avatarCss).toMatch(/\.bf-avatar-stage\s*\{[^}]*isolation:\s*isolate;/s);
    expect(observerTs).toContain("rootMargin: '0px'");

    // S1223-072211: exact foreground active timings intact and 100% transform/opacity GPU-composited
    for (const kf of ['bf-plush-busy-soft', 'bf-plush-think', 'bf-prop-float', 'bf-code-pulse', 'bf-dot-wave']) {
      const m = avatarCss.match(new RegExp(`@keyframes\\s+${kf}\\s*\\{([\\s\\S]*?)\\n\\}`));
      expect(m, `missing @keyframes ${kf}`).toBeTruthy();
      expect(m![1]).not.toMatch(/box-shadow|filter|clip-path|background-position|width|height|stroke-dashoffset|border-color/);
    }
    expect(avatarCss).toContain('bf-plush-busy-soft 1.4s ease-in-out infinite');
    expect(avatarCss).toContain('bf-plush-think 1.8s ease-in-out infinite');
    expect(avatarCss).toContain('bf-prop-float 1.8s ease-in-out infinite');
    expect(avatarCss).toContain('bf-code-pulse 1.1s ease-in-out infinite');
    expect(avatarCss).toContain('bf-dot-wave 1.15s ease-in-out infinite');
  });
});

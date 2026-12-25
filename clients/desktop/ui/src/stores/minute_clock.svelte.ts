import { t } from '../lib/i18n/index.svelte';
import type { ChatMessage, ConversationItem } from './chat_types';
import type { TurnStreamState } from './stream_types';

const MINUTE_MS = 60_000;

class MinuteClockStore {
  nowMs = $state<number>(Date.now());
  private alignTimer: ReturnType<typeof setTimeout> | null = null;
  private intervalTimer: ReturnType<typeof setInterval> | null = null;
  private visibilityBound = false;
  private running = false;
  private bgSuspended = false;
  private tickListeners = new Set<(nowMs: number) => void>();

  onTick(cb: (nowMs: number) => void): () => void {
    this.tickListeners.add(cb);
    return () => {
      this.tickListeners.delete(cb);
    };
  }

  private emitTick(ts: number): void {
    for (const cb of this.tickListeners) {
      try {
        cb(ts);
      } catch {
        // Isolate listener error so one callback never breaks minuteClock ticks
      }
    }
  }

  private readonly handleVisibilityChange = (): void => {
    if (typeof document === 'undefined') return;
    if (document.hidden || document.visibilityState === 'hidden') {
      this.clearTimers();
    } else if (this.running && !this.bgSuspended) {
      this.nowMs = Date.now();
      this.scheduleAligned();
    }
  };

  private readonly handleTabletBackground = (): void => {
    this.bgSuspended = true;
    this.clearTimers();
  };

  private readonly handleTabletResume = (): void => {
    this.bgSuspended = false;
    if (this.running) {
      this.nowMs = Date.now();
      this.scheduleAligned();
    }
  };

  private clearTimers(): void {
    if (this.alignTimer !== null) {
      clearTimeout(this.alignTimer);
      this.alignTimer = null;
    }
    if (this.intervalTimer !== null) {
      clearInterval(this.intervalTimer);
      this.intervalTimer = null;
    }
  }

  private scheduleAligned(): void {
    this.clearTimers();
    if (this.bgSuspended || (typeof document !== 'undefined' && (document.hidden || document.visibilityState === 'hidden'))) {
      return;
    }
    const now = Date.now();
    const delayToNextMinute = Math.max(1000, MINUTE_MS - (now % MINUTE_MS));
    this.alignTimer = setTimeout(() => {
      this.alignTimer = null;
      if (!this.running || this.bgSuspended) return;
      this.nowMs = Date.now();
      this.emitTick(this.nowMs);
      this.intervalTimer = setInterval(() => {
        if (!this.running || this.bgSuspended) return;
        if (typeof document !== 'undefined' && document.hidden) return;
        this.nowMs = Date.now();
        this.emitTick(this.nowMs);
      }, MINUTE_MS);
    }, delayToNextMinute);
  }

  start(): void {
    if (this.running) return;
    this.running = true;
    this.bgSuspended = false;
    this.nowMs = Date.now();
    if (!this.visibilityBound) {
      if (typeof document !== 'undefined') {
        document.addEventListener('visibilitychange', this.handleVisibilityChange);
      }
      if (typeof window !== 'undefined') {
        window.addEventListener('bf-tablet-background', this.handleTabletBackground);
        window.addEventListener('bf-tablet-resume', this.handleTabletResume);
      }
      this.visibilityBound = true;
    }
    this.scheduleAligned();
  }

  stop(): void {
    this.running = false;
    this.bgSuspended = false;
    this.clearTimers();
    if (this.visibilityBound) {
      if (typeof document !== 'undefined') {
        document.removeEventListener('visibilitychange', this.handleVisibilityChange);
      }
      if (typeof window !== 'undefined') {
        window.removeEventListener('bf-tablet-background', this.handleTabletBackground);
        window.removeEventListener('bf-tablet-resume', this.handleTabletResume);
      }
      this.visibilityBound = false;
    }
  }

  tickNow(explicitMs?: number): void {
    const ts = explicitMs ?? Date.now();
    this.nowMs = ts;
    this.emitTick(ts);
  }
}

export const minuteClock = new MinuteClockStore();
if (typeof window !== 'undefined' && typeof document !== 'undefined') {
  minuteClock.start();
}

export function formatExactTimestamp(tsMs: number): string {
  const d = new Date(tsMs);
  const yyyy = d.getFullYear();
  const mm = String(d.getMonth() + 1).padStart(2, '0');
  const dd = String(d.getDate()).padStart(2, '0');
  const hh = String(d.getHours()).padStart(2, '0');
  const mi = String(d.getMinutes()).padStart(2, '0');
  const ss = String(d.getSeconds()).padStart(2, '0');
  return `${yyyy}-${mm}-${dd} ${hh}:${mi}:${ss}`;
}

export function formatCompletedRelative(
  finishedAtMs: number,
  nowMs: number,
  opts?: { pendingReview?: boolean; compact?: boolean },
): string {
  if (!Number.isFinite(finishedAtMs) || finishedAtMs <= 0) return '';
  const diffSec = Math.max(0, Math.floor((nowMs - finishedAtMs) / 1000));
  const pending = opts?.pendingReview === true;

  if (opts?.compact) {
    if (diffSec < 60) return t('刚刚完成');
    if (diffSec < 3600) return t('已完成 · {m}分前', { m: Math.floor(diffSec / 60) });
    if (diffSec < 86_400) return t('已完成 · {h}时前', { h: Math.floor(diffSec / 3600) });
    return t('已完成 · {d}天前', { d: Math.floor(diffSec / 86_400) });
  }

  if (diffSec < 60) {
    return pending ? t('已完成 · 刚刚 · 待审阅') : t('刚刚完成');
  }
  if (diffSec < 3600) {
    const m = Math.floor(diffSec / 60);
    return pending
      ? t('已完成 · {m} 分钟前 · 待审阅', { m })
      : t('已完成 · {m} 分钟前', { m });
  }
  if (diffSec < 86_400) {
    const h = Math.floor(diffSec / 3600);
    return pending
      ? t('已完成 · {h} 小时前 · 待审阅', { h })
      : t('已完成 · {h} 小时前', { h });
  }
  const d = Math.floor(diffSec / 86_400);
  return t('已完成 · {d} 天前', { d });
}

export function resolveMsgCompletedAtMs(msg: {
  finishedAtMs?: number;
  createdAtMs: number;
  thinkingMs?: number;
  elapsedMs?: number;
}): number {
  if (msg.finishedAtMs && msg.finishedAtMs > 0) return msg.finishedAtMs;
  if (msg.createdAtMs > 0) return msg.createdAtMs;
  return 0;
}

function isMultiBotConversation(conv: ConversationItem | null | undefined): boolean {
  if (!conv) return false;
  return Boolean(conv.isGroup || conv.kind === 'dm_bot' || conv.memberBotIds.length > 1);
}

export function resolveBotLastCompleted(
  bot: { id: number; dmConvId?: number; projId: number; lastCompletedAtMs?: number },
  convs: readonly ConversationItem[],
  getMessages: (convId: number) => readonly ChatMessage[],
  getStream: (convId: number) => TurnStreamState | null,
): { finishedAtMs: number; pendingReview: boolean } | null {
  const convById = new Map<number, ConversationItem>();
  for (const c of convs) convById.set(c.id, c);

  const dmConv =
    (bot.dmConvId ? convById.get(bot.dmConvId) : undefined) ??
    convs.find(
      (c) =>
        !c.dissolved &&
        c.projId === bot.projId &&
        !c.isGroup &&
        c.kind !== 'dm_bot' &&
        c.memberBotIds.includes(bot.id),
    );

  const candConvs = new Map<number, ConversationItem | null>();
  if (bot.dmConvId && bot.dmConvId > 0) {
    const known = convById.get(bot.dmConvId);
    if (!known || !known.dissolved) candConvs.set(bot.dmConvId, known ?? null);
  }
  for (const c of convs) {
    if (c.dissolved) continue;
    if (c.id === bot.dmConvId || c.memberBotIds.includes(bot.id)) {
      candConvs.set(c.id, c);
    }
  }

  for (const cid of candConvs.keys()) {
    const st = getStream(cid);
    if (st?.active && (!st.botId || st.botId === bot.id)) return null;
  }

  let bestMs =
    typeof bot.lastCompletedAtMs === 'number' &&
    Number.isFinite(bot.lastCompletedAtMs) &&
    bot.lastCompletedAtMs > 0
      ? bot.lastCompletedAtMs
      : 0;
  let pendingReview = Boolean(dmConv && dmConv.kind !== 'dm_bot' && (dmConv.unreadCount ?? 0) > 0);
  let dmLatestIsAssistant = false;

  for (const [cid, conv] of candConvs) {
    const isBotDm = conv?.kind === 'dm_bot';
    const multiBot = isMultiBotConversation(conv);
    const st = getStream(cid);
    if (
      st &&
      !st.active &&
      !st.aborted &&
      !st.cancelled &&
      !st.errorMessage &&
      st.finishedAtMs &&
      st.finishedAtMs > 0 &&
      (!st.botId || st.botId === bot.id)
    ) {
      if (st.finishedAtMs >= bestMs) {
        bestMs = st.finishedAtMs;
        if (!isBotDm && (!multiBot || (conv?.unreadCount ?? 0) > 0)) pendingReview = true;
      }
    }

    const msgs = getMessages(cid);
    let seenSemanticAfter = false;
    for (let i = msgs.length - 1; i >= 0; i -= 1) {
      const m = msgs[i]!;
      if (
        m.status === 'WITHDRAWN' ||
        m.msgKind === 'session_handoff' ||
        m.msgKind === 'turn_trace' ||
        m.isTurnTrace
      ) {
        continue;
      }
      if (multiBot) {
        if (m.senderRole === 'assistant' && m.status !== 'FAILED' && m.senderBotId === bot.id) {
          const ts = resolveMsgCompletedAtMs(m);
          if (ts > bestMs) {
            bestMs = ts;
            if (!isBotDm && (conv?.unreadCount ?? 0) > 0) pendingReview = true;
          }
          break;
        }
        continue;
      }
      if (m.senderRole === 'user') {
        seenSemanticAfter = true;
        continue;
      }
      if (
        m.senderRole === 'assistant' &&
        m.status !== 'FAILED' &&
        (!m.senderBotId || m.senderBotId === bot.id)
      ) {
        const ts = resolveMsgCompletedAtMs(m);
        if (ts > 0) {
          if (ts > bestMs) bestMs = ts;
          if (!seenSemanticAfter) dmLatestIsAssistant = true;
        }
        break;
      }
    }
  }

  if (bestMs <= 0) return null;
  return { finishedAtMs: bestMs, pendingReview: pendingReview || dmLatestIsAssistant };
}

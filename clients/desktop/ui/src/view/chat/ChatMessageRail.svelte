<script module lang="ts">
  import type { ChatTimelineMsg } from './chat-timeline-merge';

  const RAIL_CLEAN_CACHE_MAX = 500;
  const railCleanCache = new Map<string, { len: number; text: string }>();

  function cleanText(raw: string): string {
    return raw
      .replace(/```[\s\S]*?```/g, '[代码]')
      .replace(/[#*`>]/g, '')
      .replace(/(^|\s)_+|_+(\s|$)/g, '$1$2')
      .replace(/\s+/g, ' ')
      .trim();
  }

  /**
   * BF-641 (P0-J2): Memoize cleaned turn summaries in O(1) and skip regex passes while streaming.
   */
  function cleanMsgCached(msg: ChatTimelineMsg): string {
    if (msg.streaming === true) return '生成中…';
    const len = msg.content.length;
    const hit = railCleanCache.get(msg.key);
    if (hit && hit.len === len) return hit.text;
    const text = cleanText(msg.content);
    if (railCleanCache.size >= RAIL_CLEAN_CACHE_MAX) {
      const oldest = railCleanCache.keys().next().value;
      if (oldest !== undefined) railCleanCache.delete(oldest);
    }
    railCleanCache.set(msg.key, { len, text });
    return text;
  }
</script>

<script lang="ts">
  interface Props {
    items: readonly ChatTimelineMsg[];
    activeIndex: number;
    botName?: string;
    onJump: (index: number) => void;
  }

  interface TurnTick {
    id: string;
    jumpIndex: number;
    endIndex: number;
    title: string;
    summary: string;
  }

  let { items, activeIndex, botName = 'Bot', onJump }: Props = $props();
  let hoveredTurn = $state<number | null>(null);

  const turns = $derived.by<TurnTick[]>(() => {
    const out: TurnTick[] = [];
    for (let i = 0; i < items.length; i += 1) {
      const msg = items[i];
      if (!msg) continue;
      if (msg.senderRole === 'user') {
        const next = items[i + 1];
        const hasReply = next && next.senderRole !== 'user';
        out.push({
          id: msg.key,
          jumpIndex: i,
          endIndex: hasReply ? i + 1 : i,
          title: cleanMsgCached(msg),
          summary: hasReply ? cleanMsgCached(next) : '等待回复…',
        });
        if (hasReply) i += 1;
      } else {
        out.push({
          id: msg.key,
          jumpIndex: i,
          endIndex: i,
          title: `${msg.senderName || botName} 回复`,
          summary: cleanMsgCached(msg),
        });
      }
    }
    return out.slice(-28);
  });

  const activeTurnIdx = $derived.by(() => {
    for (let i = 0; i < turns.length; i += 1) {
      const t = turns[i];
      if (t && activeIndex >= t.jumpIndex && activeIndex <= t.endIndex) return i;
    }
    return Math.max(0, turns.length - 1);
  });

  function tickWidth(idx: number): number {
    if (hoveredTurn === null) return 6;
    const dist = Math.abs(idx - hoveredTurn);
    if (dist === 0) return 26;
    if (dist === 1) return 18;
    if (dist === 2) return 13;
    if (dist === 3) return 9;
    return 6;
  }
</script>

{#if turns.length >= 2}
  <nav
    class="bf-mr"
    class:is-hovering={hoveredTurn !== null}
    aria-label="对话消息快捷导航"
    data-testid="chat-message-rail"
    onmouseleave={() => (hoveredTurn = null)}
    onfocusout={(e) => {
      if (!e.currentTarget.contains(e.relatedTarget as Node | null)) hoveredTurn = null;
    }}
  >
    {#each turns as turn, idx (turn.id)}
      {@const isCurrent = idx === activeTurnIdx}
      {@const isHovered = idx === hoveredTurn}
      <button
        type="button"
        class="bf-mr-tick"
        class:is-current={isCurrent}
        class:is-hovered={isHovered}
        aria-label="跳转到第 {idx + 1} 轮对话：{turn.title}"
        onmouseenter={() => (hoveredTurn = idx)}
        onfocus={() => (hoveredTurn = idx)}
        onclick={() => onJump(turn.jumpIndex)}
      >
        <span class="bf-mr-bar" style:width="{tickWidth(idx)}px"></span>
        {#if isHovered}
          <span class="bf-mr-card" role="tooltip" data-testid="chat-rail-preview">
            <span class="bf-mr-card-title">{turn.title}</span>
            <span class="bf-mr-card-body">{turn.summary}</span>
          </span>
        {/if}
      </button>
    {/each}
  </nav>
{/if}

<style>
  .bf-mr {
    position: absolute;
    left: 0;
    top: 50%;
    transform: translateY(-50%);
    z-index: var(--z-sticky);
    min-width: 24px;
    display: flex;
    flex-direction: column;
    align-items: flex-start;
    gap: 2px;
    padding: 12px 8px 12px 8px;
    opacity: 0.42;
    transition: opacity 180ms ease;
  }
  .bf-mr:hover,
  .bf-mr:focus-within,
  .bf-mr.is-hovering {
    opacity: 1;
  }
  .bf-mr-tick {
    position: relative;
    border: none;
    background: transparent;
    padding: 4px 10px 4px 0;
    display: flex;
    align-items: center;
    cursor: pointer;
  }
  .bf-mr-bar {
    height: 2px;
    border-radius: var(--radius-pill);
    background: var(--color-text-muted);
    opacity: 0.36;
    transition:
      width 150ms cubic-bezier(0.2, 0.8, 0.2, 1),
      opacity 140ms ease,
      background 140ms ease;
  }
  .bf-mr-tick.is-current .bf-mr-bar {
    opacity: 0.82;
    background: var(--color-text-primary);
  }
  .bf-mr.is-hovering .bf-mr-bar {
    opacity: 0.55;
  }
  .bf-mr-tick.is-hovered .bf-mr-bar {
    height: 2.5px;
    opacity: 1;
    background: var(--color-text-primary);
  }
  .bf-mr-card {
    position: absolute;
    left: 34px;
    top: 50%;
    transform: translateY(-50%);
    width: 272px;
    padding: 10px 12px;
    border-radius: var(--radius-lg);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    box-shadow: var(--shadow-float);
    display: flex;
    flex-direction: column;
    gap: 5px;
    text-align: left;
    pointer-events: none;
  }
  .bf-mr-card-title {
    font-size: 0.8rem;
    font-weight: 600;
    color: var(--color-text-primary);
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .bf-mr-card-body {
    font-size: 0.74rem;
    line-height: 1.45;
    color: var(--color-text-secondary);
    display: -webkit-box;
    -webkit-line-clamp: 2;
    line-clamp: 2;
    -webkit-box-orient: vertical;
    overflow: hidden;
  }
</style>

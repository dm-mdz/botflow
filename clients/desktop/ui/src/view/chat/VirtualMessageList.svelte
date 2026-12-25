<script lang="ts">
  import './virtual-message-list.css';
  import { tick, untrack, type Snippet } from 'svelte';
  import type { ChatTimelineMsg } from './chat-timeline-merge';
  import {
    REPIN_DIST_PX,
    SCROLL_BTN_THRESHOLD_PX,
    attachFlowContainerListeners,
    attachFlowResizePin,
    captureTopVisibleAnchor,
    computeFlowFirstVisibleIndex,
    restoreViewportAnchor,
    type ViewportAnchor,
  } from './virtual-list-helper';

  interface Props {
    items: readonly ChatTimelineMsg[];
    listKey?: string;
    viewportHeight?: number;
    hasMoreTop?: boolean;
    loadingMoreTop?: boolean;
    onLoadMoreTop?: () => Promise<number> | number;
    onVisibleIndexChange?: (index: number) => void;
    onPinnedChange?: (pinned: boolean) => void;
    onFarFromBottomChange?: (far: boolean) => void;
    renderItem?: Snippet<[ChatTimelineMsg, number]>;
  }

  let {
    items,
    listKey,
    viewportHeight = 600,
    hasMoreTop = false,
    loadingMoreTop = false,
    onLoadMoreTop,
    onVisibleIndexChange,
    onPinnedChange,
    onFarFromBottomChange,
    renderItem,
  }: Props = $props();

  let containerEl: HTMLDivElement | undefined = $state();
  let flowEl: HTMLDivElement | undefined = $state();
  let measuredViewport = $state(0);
  let pinned = $state(true);
  let farFromBottom = $state(false);
  let firstVisibleIndex = $state(0);

  let prevListKey: string | null = null;
  let lastScrollTop = 0;
  let isProgrammaticCommit = false;
  let pendingAnchor: ViewportAnchor | null = null;
  let upwardIntentActive = false;
  let loadMoreInFlight = false;
  let topLoadTimer: ReturnType<typeof setTimeout> | null = null;

  const LIVE_TAIL_UNSETTLED_COUNT = 12;
  const effectiveViewport = $derived(measuredViewport > 0 ? measuredViewport : viewportHeight);
  const effectiveListKey = $derived(
    listKey !== undefined ? listKey : String(items[0]?.convId ?? ''),
  );
  const tailMutationSig = $derived.by(() => {
    const len = items.length;
    if (len === 0) return '0';
    const last = items[len - 1]!;
    let activeSig = '';
    for (let i = len - 1; i >= 0; i -= 1) {
      const m = items[i]!;
      if (!m.streaming) continue;
      activeSig = `|s:${m.key}:${m.content.length}:${m.thinking?.length ?? 0}:${m.blocks?.length ?? 0}:${m.toolSteps?.length ?? 0}:${m.normalizedTools?.length ?? 0}:${m.phase ?? ''}:${m.phaseLabel ?? ''}`;
      break;
    }
    return `${len}:${items[0]?.key ?? ''}:${last.key}:${last.content.length}:${last.thinking?.length ?? 0}:${last.blocks?.length ?? 0}:${last.toolSteps?.length ?? 0}:${last.normalizedTools?.length ?? 0}:${last.phase ?? ''}:${last.phaseLabel ?? ''}:${last.streaming ? 1 : 0}${activeSig}`;
  });

  function resolveMetrics(): { totalH: number; viewH: number } {
    const el = containerEl;
    const totalH = el && el.scrollHeight > 0 ? el.scrollHeight : 0;
    const viewH = el && el.clientHeight > 0 ? el.clientHeight : effectiveViewport;
    return { totalH, viewH };
  }

  function computeDistFromBottom(topOverride?: number): number {
    const el = containerEl;
    const { totalH, viewH } = resolveMetrics();
    const curTop = topOverride ?? (el ? el.scrollTop : lastScrollTop);
    return Math.max(0, totalH - (curTop + viewH));
  }

  function recomputeFarFromBottom(topOverride?: number): void {
    farFromBottom = pinned ? false : computeDistFromBottom(topOverride) > SCROLL_BTN_THRESHOLD_PX;
  }

  function commitScrollTop(nextTop: number): void {
    const el = containerEl;
    if (!el) return;
    const clamped = Math.max(0, nextTop);
    isProgrammaticCommit = true;
    el.scrollTop = clamped;
    lastScrollTop = el.scrollTop;
    recomputeFarFromBottom(lastScrollTop);
    queueMicrotask(() => {
      isProgrammaticCommit = false;
    });
  }

  function snapToBottomNow(): void {
    const el = containerEl;
    if (!el || !pinned) return;
    const maxTop = Math.max(0, el.scrollHeight - (el.clientHeight || effectiveViewport));
    if (Math.abs(el.scrollTop - maxTop) > 1) {
      commitScrollTop(maxTop);
    } else {
      lastScrollTop = el.scrollTop;
      farFromBottom = false;
    }
  }

  function unpinImmediately(): void {
    upwardIntentActive = true;
    if (!pinned) return;
    pinned = false;
    pendingAnchor = containerEl ? captureTopVisibleAnchor(containerEl) : null;
    recomputeFarFromBottom();
  }

  // Capture top-visible anchor synchronously BEFORE Svelte commits DOM mutations.
  $effect.pre(() => {
    void tailMutationSig;
    const curKey = effectiveListKey;
    const el = containerEl;
    untrack(() => {
      const keyChanged = prevListKey !== null && curKey !== prevListKey;
      if (prevListKey === null || keyChanged) {
        prevListKey = curKey;
      }
      if (keyChanged) {
        pinned = true;
        farFromBottom = false;
        upwardIntentActive = false;
        pendingAnchor = null;
        firstVisibleIndex = Math.max(0, items.length - 1);
        return;
      }
      if (!pinned && el) {
        pendingAnchor = captureTopVisibleAnchor(el);
      }
    });
  });

  // Restore anchor or snap to bottom synchronously AFTER DOM commit (before paint).
  $effect(() => {
    void tailMutationSig;
    void effectiveListKey;
    const el = containerEl;
    if (!el) return;
    untrack(() => {
      if (pinned) {
        snapToBottomNow();
      } else if (pendingAnchor) {
        isProgrammaticCommit = true;
        restoreViewportAnchor(el, pendingAnchor);
        lastScrollTop = el.scrollTop;
        pendingAnchor = null;
        queueMicrotask(() => {
          isProgrammaticCommit = false;
        });
        recomputeFarFromBottom(lastScrollTop);
      }
      firstVisibleIndex = computeFlowFirstVisibleIndex(flowEl, items.length, el.scrollTop);
    });
  });

  $effect(() => {
    const el = containerEl;
    if (!el) return;
    const detach = attachFlowContainerListeners(el, {
      onViewportHeight: (h) => {
        const prevH = measuredViewport > 0 ? measuredViewport : viewportHeight;
        measuredViewport = h;
        if (pinned && h < prevH) {
          snapToBottomNow();
        }
      },
      onImmediateUnpin: () => unpinImmediately(),
      onDownwardIntent: () => {
        upwardIntentActive = false;
      },
    });
    return () => {
      detach();
      if (topLoadTimer !== null) {
        clearTimeout(topLoadTimer);
        topLoadTimer = null;
      }
    };
  });

  $effect(() => {
    const target = flowEl;
    if (!target) return;
    return attachFlowResizePin(target, () => {
      const el = containerEl;
      if (!el) return;
      if (pinned) {
        snapToBottomNow();
      } else if (pendingAnchor) {
        isProgrammaticCommit = true;
        restoreViewportAnchor(el, pendingAnchor);
        lastScrollTop = el.scrollTop;
        queueMicrotask(() => {
          isProgrammaticCommit = false;
        });
      }
    });
  });

  export function scrollToBottom(syncAfterTick = false): void {
    pinned = true;
    farFromBottom = false;
    upwardIntentActive = false;
    pendingAnchor = null;
    snapToBottomNow();
    if (syncAfterTick) {
      void tick().then(() => {
        if (pinned) snapToBottomNow();
      });
    }
  }

  export function scrollToIndex(index: number): void {
    if (index < 0 || index >= items.length) return;
    pinned = index === items.length - 1;
    upwardIntentActive = false;
    pendingAnchor = null;
    firstVisibleIndex = index;
    const row = containerEl?.querySelector<HTMLElement>(`[data-msg-index="${index}"]`);
    const targetTop = row ? row.offsetTop : 0;
    commitScrollTop(targetTop);
    onVisibleIndexChange?.(index);
  }

  $effect(() => onVisibleIndexChange?.(firstVisibleIndex));
  $effect(() => onPinnedChange?.(pinned));
  $effect(() => onFarFromBottomChange?.(!pinned && farFromBottom));
  export const isPinned = (): boolean => pinned;
  export const getFirstVisibleIndex = (): number => firstVisibleIndex;
  export const getTotalHeight = (): number => (containerEl ? containerEl.scrollHeight : 0);

  async function triggerLoadMoreTop(manual = false): Promise<void> {
    if (!hasMoreTop || loadingMoreTop || loadMoreInFlight || !onLoadMoreTop) return;
    const el = containerEl;
    const curTopNow = el ? el.scrollTop : lastScrollTop;
    if (!manual && (pinned || curTopNow > 24)) return;
    loadMoreInFlight = true;
    pinned = false;
    const anchorBefore = el ? captureTopVisibleAnchor(el) : null;
    const prevScrollHeight = el ? el.scrollHeight : 0;
    const prevScrollTop = curTopNow;
    try {
      const added = await onLoadMoreTop();
      if (added > 0 && containerEl) {
        await tick();
        if (!containerEl) return;
        isProgrammaticCommit = true;
        if (anchorBefore) {
          restoreViewportAnchor(containerEl, anchorBefore);
        } else {
          const delta = containerEl.scrollHeight - prevScrollHeight;
          if (delta > 0) containerEl.scrollTop = prevScrollTop + delta;
        }
        lastScrollTop = containerEl.scrollTop;
        queueMicrotask(() => {
          isProgrammaticCommit = false;
        });
      }
    } finally {
      loadMoreInFlight = false;
    }
  }

  function handleScroll(): void {
    const el = containerEl;
    if (!el) return;
    const currentTop = el.scrollTop;
    const prevTop = lastScrollTop;
    lastScrollTop = currentTop;
    firstVisibleIndex = computeFlowFirstVisibleIndex(flowEl, items.length, currentTop);

    if (isProgrammaticCommit) {
      recomputeFarFromBottom(currentTop);
      return;
    }

    if (currentTop < prevTop - 0.5) {
      if (computeDistFromBottom(currentTop) > 4) {
        pinned = false;
        upwardIntentActive = true;
        pendingAnchor = captureTopVisibleAnchor(el);
      }
    } else if (!pinned) {
      if (currentTop > prevTop + 0.5) {
        upwardIntentActive = false;
      }
      const dist = computeDistFromBottom(currentTop);
      if (dist <= REPIN_DIST_PX && !upwardIntentActive) {
        pinned = true;
        pendingAnchor = null;
      } else {
        pendingAnchor = captureTopVisibleAnchor(el);
      }
    }

    recomputeFarFromBottom(currentTop);
    if (!pinned && currentTop <= 24 && hasMoreTop && !loadingMoreTop && !loadMoreInFlight && onLoadMoreTop) {
      if (topLoadTimer !== null) clearTimeout(topLoadTimer);
      topLoadTimer = setTimeout(() => {
        topLoadTimer = null;
        void triggerLoadMoreTop(false);
      }, 120);
    }
  }
</script>

{#snippet defaultRow(item: ChatTimelineMsg)}
  <article class="bf-default-msg" data-status={item.status}>
    <span class="bf-default-role">{item.senderRole}</span>
    <p class="bf-default-content">{item.content}</p>
  </article>
{/snippet}

<div
  bind:this={containerEl}
  class="bf-virtual-list"
  role="log"
  aria-live="polite"
  data-pinned={pinned ? 'true' : 'false'}
  data-layout="flow"
  onscroll={handleScroll}
>
  {#if hasMoreTop}
    <div class="bf-load-older-wrap" data-testid="load-older-wrap">
      <button
        type="button"
        class="bf-load-older-btn"
        data-testid="load-older-btn"
        disabled={Boolean(loadingMoreTop)}
        onclick={() => void triggerLoadMoreTop(true)}
      >
        {loadingMoreTop ? '正在加载更早消息…' : '加载更早消息'}
      </button>
    </div>
  {/if}
  <div bind:this={flowEl} class="bf-flow-list">
    {#each items as item, index (item.key)}
      <div
        class="bf-flow-row"
        class:is-settled={!item.streaming && index < items.length - LIVE_TAIL_UNSETTLED_COUNT}
        data-msg-key={item.key}
        data-msg-id={item.id}
        data-msg-index={index}
      >
        {#if renderItem}{@render renderItem(item, index)}{:else}{@render defaultRow(item)}{/if}
      </div>
    {/each}
  </div>
</div>

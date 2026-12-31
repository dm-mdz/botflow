<script lang="ts">
  import './virtual_message_list.css';
  import { tick, untrack } from 'svelte';
  import type { ChatTimelineMsg } from './chat_timeline_merge';
  import {
    captureReadingAnchorSnapshot, persistReadingAnchorSnapshot, readingAnchorStore, resolveInitialAnchorState,
    resolveRestoredAnchorStep, scheduleTwoFrameSettle, type ReadingAnchorSnapshot,
    type VirtualMessageListProps,
  } from './reading_anchor_dom';
  import {
    attachFlowContainerListeners, attachFlowResizePin, attachMediaLoadAnchorGuard, batchSnapPinnedToBottom,
    buildTailMutationSignature, buildVisibleRowSlice, captureTopVisibleAnchor, computeCachedFirstVisibleIndex,
    computeContainerDistFromBottom, computeFlowFirstVisibleIndex, computePrependShiftDeltaPx, computeVirtualWindow,
    estimateOffsetForIndex, hasMountedAnchorRow, isFarFromBottom, measureFlowRowHeights,
    PROGRAMMATIC_SCROLL_TOLERANCE_PX, readDomShellMode, resolveFirstVisibleIndexAfterCommit,
    resolveUserScrollTransition, resolveWindowActivationThreshold, restorePrependScrollPosition,
    syncCommitReadingAnchor, UNPIN_GRACE_MS, type ViewportAnchor,
  } from './virtual_list_helper';
  import { createPinnedStreamScrollLock } from './virtual_list_stick_lock';
  let {
    items, convId = 0, listKey, viewportHeight = 600, hasMoreTop = false, loadingMoreTop = false,
    containerTestId, containerClass = '', onLoadMoreTop, onVisibleIndexChange,
    onPinnedChange, onFarFromBottomChange, renderItem, emptySnippet, footerSnippet,
  }: VirtualMessageListProps = $props();

  const initAnchor = untrack(() => resolveInitialAnchorState(convId > 0 ? convId : (items[0]?.convId ?? 0), items));
  let containerEl: HTMLDivElement | undefined = $state(), flowEl: HTMLDivElement | undefined = $state();
  let measuredViewport = $state(0), pinned = $state(initAnchor.saved === null), farFromBottom = $state(false);
  let firstVisibleIndex = $state(initAnchor.anchorIdx >= 0 ? initAnchor.anchorIdx : 0);
  let windowScrollTop = $state(0), restoreAnchorIdx = $state(initAnchor.anchorIdx), shellMode = $state(readDomShellMode()), isScrolling = $state(false);
  const heightCache = new Map<string, number>();
  const stickLock = createPinnedStreamScrollLock();
  let prevListKey: string | null = null, prevFirstItemKey: string | null = null;
  let prevWinStart = -1, prevTopSpacerPx = -1;
  let skipNextPreAnchorCapture = false, lastScrollTop = 0;
  let isProgrammaticCommit = false, programmaticTargetTop: number | null = null, programmaticGuardUntilMs = 0;
  let restoreAnchorTarget: ReadingAnchorSnapshot | null = initAnchor.saved;
  let lastSavedAnchor: ReadingAnchorSnapshot | null = initAnchor.saved;
  let pendingAnchor: ViewportAnchor | null = initAnchor.saved
    ? { msgKey: initAnchor.saved.anchorMsgKey, topOffsetPx: initAnchor.saved.anchorOffsetPx }
    : null;
  let upwardIntentActive = false, downwardIntentActive = false, unpinnedAtMs = 0, loadMoreInFlight = false;
  let userTouchActive = false, lastUserScrollAtMs = 0, prependPending = false, scrollRafId: number | null = null;
  let topLoadTimer: ReturnType<typeof setTimeout> | null = null, scrollSettleTimer: ReturnType<typeof setTimeout> | null = null, cancelRestoreSettle: (() => void) | null = null;
  const LIVE_TAIL_UNSETTLED_COUNT = 12, MOMENTUM_COAST_MS = 250, SCROLL_SETTLE_MS = 180, WINDOW_SCROLL_STEP_PX = 96;
  const isUserScrolling = (): boolean => userTouchActive || (lastUserScrollAtMs > 0 && Date.now() - lastUserScrollAtMs < MOMENTUM_COAST_MS);
  const cancelScrollRaf = (): void => {
    if (scrollRafId !== null && typeof globalThis.cancelAnimationFrame === 'function') globalThis.cancelAnimationFrame(scrollRafId);
    scrollRafId = null;
  };
  const computeFirstVis = (top: number): number =>
    heightCache.size > 0 ? computeCachedFirstVisibleIndex(items, heightCache, top) : computeFlowFirstVisibleIndex(flowEl, items.length, top);
  function scheduleScrollSettle(): void {
    if (scrollSettleTimer !== null) clearTimeout(scrollSettleTimer);
    scrollSettleTimer = setTimeout(() => {
      scrollSettleTimer = null;
      isScrolling = false;
      if (!containerEl || userTouchActive) return;
      if (virtualWin.windowed || items.length > LIVE_TAIL_UNSETTLED_COUNT) measureFlowRowHeights(flowEl, heightCache);
      if (!pinned && !restoreAnchorTarget) {
        pendingAnchor = captureTopVisibleAnchor(containerEl);
        if (virtualWin.windowed && containerEl.scrollTop > 0 && Math.abs(containerEl.scrollTop - windowScrollTop) >= 2) windowScrollTop = containerEl.scrollTop;
      }
      persistAnchor();
    }, SCROLL_SETTLE_MS);
  }
  const effectiveViewport = $derived(measuredViewport > 0 ? measuredViewport : viewportHeight);
  const effectiveConvId = $derived(convId > 0 ? convId : (items[0]?.convId ?? 0)), effectiveListKey = $derived(listKey !== undefined ? listKey : String(items[0]?.convId ?? ''));
  const hasStreamingTail = $derived(items.some((m) => Boolean(m.streaming)));
  const virtualWin = $derived(computeVirtualWindow(items, heightCache, pinned ? 0 : windowScrollTop, effectiveViewport, pinned, !pinned ? restoreAnchorIdx : -1, resolveWindowActivationThreshold(shellMode)));
  const effectiveTopSpacerPx = $derived(stickLock.resolveEffectiveTopSpacerPx({ rawTopSpacerPx: virtualWin.topSpacerPx, winStart: virtualWin.start, pinned, hasStreamingTail }));
  const visibleRows = $derived(buildVisibleRowSlice(items, virtualWin));
  const tailMutationSig = $derived(buildTailMutationSignature(items));
  const recomputeFarFromBottom = (topOverride?: number): void => {
    farFromBottom = pinned ? false : isFarFromBottom(computeContainerDistFromBottom(containerEl, lastScrollTop, topOverride), false);
  };
  function markProgrammaticScroll(top: number, prevTop = top): void {
    isProgrammaticCommit = true; programmaticTargetTop = top; programmaticGuardUntilMs = Date.now() + 80;
    if (pinned) stickLock.recordCommit(prevTop, top, hasStreamingTail);
    queueMicrotask(() => { isProgrammaticCommit = false; });
  }
  function commitScrollTop(nextTop: number): void {
    const el = containerEl;
    if (!el) return;
    const prevTop = el.scrollTop, clamped = Math.max(0, nextTop);
    el.scrollTop = clamped; lastScrollTop = el.scrollTop;
    if (Math.abs(lastScrollTop - prevTop) > 0.1) markProgrammaticScroll(lastScrollTop, prevTop);
    if (!pinned) windowScrollTop = el.scrollHeight > 0 ? lastScrollTop : clamped;
    recomputeFarFromBottom(lastScrollTop);
  }
  function persistAnchor(forcePinned?: boolean): void {
    lastSavedAnchor = persistReadingAnchorSnapshot({ container: containerEl, flowEl, convId: effectiveConvId, pinned: forcePinned ?? pinned, items, fallbackIndex: firstVisibleIndex, lastSaved: lastSavedAnchor });
  }
  function snapToBottomNow(): void {
    const el = containerEl;
    if (!el || !pinned || isUserScrolling()) return;
    const res = batchSnapPinnedToBottom(el, (scrollHeight, clientHeight) => stickLock.computePinnedTargetTop({ scrollHeight, clientHeight, hasStreamingTail, itemCount: items.length }));
    lastScrollTop = res.nextTop; farFromBottom = false;
    if (res.moved && Math.abs(res.nextTop - res.prevTop) > 0.1) markProgrammaticScroll(res.nextTop, res.prevTop); else stickLock.recordCommit(res.prevTop, res.targetTop, hasStreamingTail);
  }
  function restoreAnchoredPosition(el: HTMLDivElement, preserveWinTop = false, measureWindowed = false): void {
    if (!pendingAnchor || pinned || (isUserScrolling() && !loadMoreInFlight && !prependPending) || !hasMountedAnchorRow(el, pendingAnchor.msgKey)) return;
    const prevTop = el.scrollTop;
    const { scrollTop, driftPx } = syncCommitReadingAnchor({ container: el, flowEl, anchor: pendingAnchor, heightCache, windowed: measureWindowed });
    const moved = Math.abs(scrollTop - prevTop) > 0.1 || Math.abs(driftPx) > 0.5;
    if (moved) markProgrammaticScroll(scrollTop);
    lastScrollTop = scrollTop;
    if (!preserveWinTop && scrollTop > 0 && (moved || windowScrollTop === 0) && Math.abs(scrollTop - windowScrollTop) > 1) windowScrollTop = scrollTop;
    recomputeFarFromBottom(scrollTop);
  }
  function applyRestoredAnchor(el: HTMLDivElement): boolean {
    if (!restoreAnchorTarget || pinned) return false;
    const step = resolveRestoredAnchorStep({ el, target: restoreAnchorTarget, items });
    if (!step) return false;
    if (restoreAnchorIdx !== step.idx) restoreAnchorIdx = step.idx;
    pendingAnchor = { msgKey: step.msgKey, topOffsetPx: step.desiredOffsetPx };
    if (step.rowFound) { restoreAnchoredPosition(el); if (el.scrollTop > 0 && Math.abs(el.scrollTop - windowScrollTop) > 1) windowScrollTop = el.scrollTop; firstVisibleIndex = step.idx; return true; }
    commitScrollTop(Math.max(0, estimateOffsetForIndex(items, heightCache, step.idx) - step.desiredOffsetPx));
    firstVisibleIndex = step.idx;
    return false;
  }
  function scheduleRestoreSettle(): void {
    cancelRestoreSettle?.();
    cancelRestoreSettle = restoreAnchorTarget
      ? scheduleTwoFrameSettle(() => { if (containerEl && restoreAnchorTarget && !pinned) applyRestoredAnchor(containerEl); })
      : null;
  }
  function unpinImmediately(): void {
    upwardIntentActive = true; downwardIntentActive = false; unpinnedAtMs = Date.now();
    isProgrammaticCommit = false; programmaticTargetTop = null; programmaticGuardUntilMs = 0;
    restoreAnchorTarget = null; restoreAnchorIdx = -1; stickLock.reset();
    if (!pinned) return;
    if (containerEl) { lastScrollTop = containerEl.scrollTop; windowScrollTop = lastScrollTop; }
    pinned = false; pendingAnchor = null; recomputeFarFromBottom(); persistAnchor(false);
  }
  function handleFlowLayoutShift(): void {
    const el = containerEl;
    if (!el || isUserScrolling()) return;
    if (pinned) { if (hasStreamingTail) stickLock.scheduleCoalescedSnap(snapToBottomNow); else snapToBottomNow(); }
    else if (restoreAnchorTarget) applyRestoredAnchor(el);
    else if (pendingAnchor && Math.abs(el.scrollTop - lastScrollTop) <= 1) restoreAnchoredPosition(el, false);
  }
  function resetForKeyChange(): void {
    if (effectiveConvId > 0) readingAnchorStore.clear(effectiveConvId);
    cancelScrollRaf(); stickLock.reset();
    [pinned, farFromBottom, isScrolling, upwardIntentActive, downwardIntentActive, unpinnedAtMs] = [true, false, false, false, false, 0];
    [userTouchActive, lastUserScrollAtMs, prependPending] = [false, 0, false];
    if (scrollSettleTimer !== null) { clearTimeout(scrollSettleTimer); scrollSettleTimer = null; }
    [restoreAnchorTarget, restoreAnchorIdx, lastSavedAnchor, pendingAnchor] = [null, -1, null, null];
    [windowScrollTop, prevWinStart, prevTopSpacerPx, skipNextPreAnchorCapture] = [0, -1, -1, false];
    prevFirstItemKey = items[0]?.key ?? null; heightCache.clear();
    firstVisibleIndex = Math.max(0, items.length - 1);
  }

  $effect.pre(() => {
    void tailMutationSig; void virtualWin.start; void effectiveTopSpacerPx;
    const curKey = effectiveListKey;
    const el = containerEl;
    untrack(() => {
      const keyChanged = prevListKey !== null && curKey !== prevListKey;
      if (prevListKey === null || keyChanged) prevListKey = curKey;
      if (keyChanged) { resetForKeyChange(); return; }
      if (!pinned) {
        const deltaEst = computePrependShiftDeltaPx(items, prevFirstItemKey, heightCache);
        if (deltaEst > 0) { windowScrollTop = Math.max(0, windowScrollTop + deltaEst); prependPending = true; }
      }
      prevFirstItemKey = items[0]?.key ?? null;
      if (skipNextPreAnchorCapture) { skipNextPreAnchorCapture = false; }
      else if (!pinned && el && !restoreAnchorTarget && !isUserScrolling() && (!pendingAnchor || !hasMountedAnchorRow(el, pendingAnchor.msgKey))) {
        pendingAnchor = captureTopVisibleAnchor(el);
      }
    });
  });

  $effect(() => {
    void tailMutationSig;
    void effectiveListKey;
    const curStart = virtualWin.start;
    const curTopSpacer = effectiveTopSpacerPx;
    const curWindowed = virtualWin.windowed;
    const el = containerEl;
    if (!el) return;
    untrack(() => {
      const winShifted = prevWinStart !== curStart || prevTopSpacerPx !== curTopSpacer;
      const wasPrepend = prependPending || loadMoreInFlight;
      prevWinStart = curStart; prevTopSpacerPx = curTopSpacer; prependPending = false;
      if (pinned) {
        if (isUserScrolling()) { stickLock.cancelPendingSnap(); scheduleScrollSettle(); }
        else {
          if (curWindowed || items.length > LIVE_TAIL_UNSETTLED_COUNT) measureFlowRowHeights(flowEl, heightCache);
          if (hasStreamingTail) stickLock.scheduleCoalescedSnap(snapToBottomNow);
          else snapToBottomNow();
        }
      } else if (restoreAnchorTarget) {
        applyRestoredAnchor(el);
        scheduleRestoreSettle();
        if (curWindowed) measureFlowRowHeights(flowEl, heightCache);
      } else if (isUserScrolling() && !wasPrepend) {
        // BF-900 (all platforms): block programmatic scrollTop rewrites during touch/pointer drag or momentum coast
        scheduleScrollSettle();
      } else if (pendingAnchor && (winShifted || wasPrepend)) {
        // BF-900/BF-1188: sync windowScrollTop on above-viewport anchor compensation to prevent heightCache ratchet to start=0
        restoreAnchoredPosition(el, false, curWindowed);
      } else {
        if (curWindowed) measureFlowRowHeights(flowEl, heightCache);
        if (winShifted) pendingAnchor = captureTopVisibleAnchor(el);
      }
      if (!restoreAnchorTarget) firstVisibleIndex = resolveFirstVisibleIndexAfterCommit({ pinned, items, heightCache, flowEl, scrollTop: pinned ? lastScrollTop : el.scrollTop, winStart: curStart });
    });
  });
  $effect(() => {
    const el = containerEl;
    if (!el) return;
    return untrack(() => {
      shellMode = readDomShellMode(el);
      const appHost = el.closest?.('.bf-app') ?? (typeof document !== 'undefined' ? document.querySelector('.bf-app') : null);
      const modeObs = appHost && typeof MutationObserver !== 'undefined' ? new MutationObserver(() => { shellMode = readDomShellMode(el); }) : null;
      modeObs?.observe(appHost!, { attributes: true, attributeFilter: ['data-shell-mode'] });
      const detach = attachFlowContainerListeners(el, {
        onViewportHeight: (h) => {
          const prevH = measuredViewport > 0 ? measuredViewport : viewportHeight;
          measuredViewport = h;
          if (pinned && h !== prevH && !isUserScrolling()) snapToBottomNow();
          else if (!pinned && restoreAnchorTarget) applyRestoredAnchor(el);
          else if (!pinned && h < prevH && pendingAnchor && !isUserScrolling()) restoreAnchoredPosition(el, false);
        },
        onImmediateUnpin: () => unpinImmediately(),
        onDownwardIntent: () => {
          downwardIntentActive = true;
          if (unpinnedAtMs <= 0 || Date.now() - unpinnedAtMs >= UNPIN_GRACE_MS) upwardIntentActive = false;
        },
        onTouchStart: () => {
          userTouchActive = true; stickLock.cancelPendingSnap();
          if (scrollSettleTimer !== null) { clearTimeout(scrollSettleTimer); scrollSettleTimer = null; }
        },
        onTouchEnd: () => {
          if (!userTouchActive) return;
          userTouchActive = false;
          if (!pinned) { lastUserScrollAtMs = Date.now(); scheduleScrollSettle(); }
        },
      });
      return () => {
        cancelScrollRaf(); persistAnchor(); stickLock.cancelPendingSnap(); detach(); modeObs?.disconnect();
        cancelRestoreSettle?.(); cancelRestoreSettle = null;
        if (topLoadTimer !== null) { clearTimeout(topLoadTimer); topLoadTimer = null; }
        if (scrollSettleTimer !== null) { clearTimeout(scrollSettleTimer); scrollSettleTimer = null; }
      };
    });
  });

  $effect(() => {
    const target = flowEl;
    if (!target) return;
    return untrack(() => { const d1 = attachFlowResizePin(target, handleFlowLayoutShift, { shouldCoalesceFrame: () => pinned && !hasStreamingTail }); const d2 = attachMediaLoadAnchorGuard(target, handleFlowLayoutShift); return () => { d1(); d2(); }; });
  });

  export function scrollToBottom(syncAfterTick = false): void {
    const wasUnpinned = !pinned;
    stickLock.reset();
    [userTouchActive, lastUserScrollAtMs, pinned, farFromBottom, upwardIntentActive, downwardIntentActive, unpinnedAtMs] = [false, 0, true, false, false, false, 0];
    [pendingAnchor, restoreAnchorTarget, restoreAnchorIdx] = [null, null, -1];
    snapToBottomNow(); persistAnchor(true);
    if (syncAfterTick || wasUnpinned || virtualWin.windowed) void tick().then(() => { if (pinned) snapToBottomNow(); });
  }
  export function scrollToIndex(index: number): void {
    if (index < 0 || index >= items.length) return;
    [userTouchActive, lastUserScrollAtMs, pinned, upwardIntentActive, downwardIntentActive, unpinnedAtMs] = [false, 0, index === items.length - 1, false, false, 0];
    [pendingAnchor, restoreAnchorTarget, restoreAnchorIdx, firstVisibleIndex] = [null, null, -1, index];
    const row = containerEl?.querySelector<HTMLElement>(`[data-msg-index="${index}"]`);
    const targetTop = row && row.offsetTop > 0 ? row.offsetTop : virtualWin.windowed ? estimateOffsetForIndex(items, heightCache, index) : 0;
    windowScrollTop = targetTop; commitScrollTop(targetTop);
    if (!pinned && containerEl) { if (row) pendingAnchor = captureTopVisibleAnchor(containerEl); else skipNextPreAnchorCapture = true; }
    persistAnchor(); onVisibleIndexChange?.(index);
  }

  export function captureCurrentAnchor(): ReadingAnchorSnapshot | null {
    if (effectiveConvId <= 0) return null;
    return captureReadingAnchorSnapshot({ container: containerEl, flowEl, convId: effectiveConvId, pinned, items, fallbackIndex: firstVisibleIndex }) ?? lastSavedAnchor;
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
    if (pinned && curTopNow > 0) windowScrollTop = curTopNow;
    loadMoreInFlight = true; pinned = false;
    const anchorBefore = el ? captureTopVisibleAnchor(el) : null;
    const anchorKeyBefore = anchorBefore?.msgKey ?? visibleRows[0]?.item.key ?? null;
    const prevScrollHeight = el ? el.scrollHeight : 0;
    try {
      const added = await onLoadMoreTop();
      if (added > 0 && containerEl) {
        await tick();
        if (!containerEl) return;
        const restored = restorePrependScrollPosition({
          container: containerEl, items, heightCache, windowed: virtualWin.windowed,
          anchorBefore, anchorKeyBefore, prevScrollHeight, prevScrollTop: curTopNow,
        });
        lastScrollTop = restored.lastScrollTop;
        markProgrammaticScroll(restored.lastScrollTop);
        if (restored.nextWindowScrollTop !== null) windowScrollTop = restored.nextWindowScrollTop;
      }
    } finally { loadMoreInFlight = false; }
  }

  function flushScrollRaf(): void {
    scrollRafId = null;
    const el = containerEl;
    if (!el) return;
    const currentTop = el.scrollTop;
    firstVisibleIndex = computeFirstVis(currentTop);
    if (!pinned && virtualWin.windowed && Math.abs(currentTop - windowScrollTop) >= WINDOW_SCROLL_STEP_PX) {
      windowScrollTop = currentTop;
    }
    if (!pinned && currentTop <= 24 && hasMoreTop && !loadingMoreTop && !loadMoreInFlight && onLoadMoreTop) {
      if (topLoadTimer !== null) clearTimeout(topLoadTimer);
      topLoadTimer = setTimeout(() => { topLoadTimer = null; void triggerLoadMoreTop(false); }, 120);
    }
  }

  function handleScroll(): void {
    const el = containerEl;
    if (!el) return;
    const currentTop = el.scrollTop, prevTop = lastScrollTop, nowMs = Date.now();
    if (pinned && !userTouchActive && !upwardIntentActive && stickLock.isLayoutClampScroll({ scrollHeight: el.scrollHeight, clientHeight: el.clientHeight })) {
      isProgrammaticCommit = false; snapToBottomNow(); return;
    }
    if (pinned && !userTouchActive && stickLock.shouldIgnorePinnedScroll({ currentTop, distFromBottom: computeContainerDistFromBottom(el, currentTop, currentTop), isProgrammaticCommit, upwardIntentActive, hasStreamingTail, nowMs })) {
      isProgrammaticCommit = false; lastScrollTop = Math.max(prevTop, currentTop); recomputeFarFromBottom(lastScrollTop); return;
    }
    lastScrollTop = currentTop;
    const matchesProg = programmaticTargetTop !== null && Math.abs(currentTop - programmaticTargetTop) <= PROGRAMMATIC_SCROLL_TOLERANCE_PX;
    if (isProgrammaticCommit || matchesProg) {
      isProgrammaticCommit = false;
      if (!matchesProg || nowMs > programmaticGuardUntilMs) programmaticTargetTop = null;
      recomputeFarFromBottom(currentTop); return;
    }
    if (!isScrolling && Math.abs(currentTop - prevTop) >= 2) isScrolling = true;
    programmaticTargetTop = null; restoreAnchorTarget = null; restoreAnchorIdx = -1;
    const next = resolveUserScrollTransition({ container: el, currentTop, prevTop, pinned, upwardIntentActive, pendingAnchor, downwardIntentActive, unpinnedAtMs, nowMs, deferAnchorCapture: true });
    if (pinned && !next.pinned) { stickLock.reset(); windowScrollTop = currentTop; }
    pinned = next.pinned; upwardIntentActive = next.upwardIntentActive; pendingAnchor = null; unpinnedAtMs = next.unpinnedAtMs; downwardIntentActive = false;
    if (!next.pinned) lastUserScrollAtMs = nowMs;
    scheduleScrollSettle();
    recomputeFarFromBottom(currentTop);
    if (typeof globalThis.requestAnimationFrame !== 'function') { flushScrollRaf(); return; }
    if (scrollRafId === null) {
      let syncFired = false;
      const id = globalThis.requestAnimationFrame(() => { syncFired = true; flushScrollRaf(); });
      if (!syncFired) scrollRafId = id;
    }
  }
</script>
{#snippet defaultRow(item: ChatTimelineMsg)}
  <article class="bf-default-msg" data-status={item.status}><span class="bf-default-role">{item.senderRole}</span><p class="bf-default-content">{item.content}</p></article>
{/snippet}
<div
  bind:this={containerEl}
  class={`bf-virtual-list ${containerClass}`.trim()} class:is-scrolling={isScrolling}
  role="log" aria-live="polite" data-testid={containerTestId}
  data-pinned={pinned ? 'true' : 'false'} data-stream-stick={pinned && hasStreamingTail ? 'true' : 'false'}
  data-layout="flow" data-windowed={virtualWin.windowed ? 'true' : 'false'} data-mounted-rows={visibleRows.length}
  onscroll={handleScroll}
>
  {#if hasMoreTop}
    <div class="bf-load-older-wrap" data-testid="load-older-wrap">
      <button type="button" class="bf-load-older-btn" data-testid="load-older-btn" disabled={Boolean(loadingMoreTop)} onclick={() => void triggerLoadMoreTop(true)}>
        {loadingMoreTop ? '正在加载更早消息…' : '加载更早消息'}
      </button>
    </div>
  {/if}
  <div bind:this={flowEl} class="bf-flow-list">
    {#if items.length === 0 && emptySnippet}{@render emptySnippet()}{/if}
    {#if virtualWin.windowed && effectiveTopSpacerPx > 0}
      <div class="bf-vlist-spacer" data-testid="virtual-top-spacer" style="height: {effectiveTopSpacerPx}px" aria-hidden="true"></div>
    {/if}
    {#each visibleRows as { item, index } (item.key)}
      {@const isSettled = !item.streaming && index < items.length - LIVE_TAIL_UNSETTLED_COUNT}
      {@const settledHeightPx = isSettled ? heightCache.get(item.key) : undefined}
      <div class="bf-flow-row" class:is-settled={isSettled} style:contain-intrinsic-block-size={settledHeightPx ? `auto ${settledHeightPx}px` : undefined} data-msg-key={item.key} data-msg-id={item.id} data-msg-index={index}>
        {#if renderItem}{@render renderItem(item, index)}{:else}{@render defaultRow(item)}{/if}
      </div>
    {/each}
    {#if virtualWin.windowed && virtualWin.bottomSpacerPx > 0}
      <div class="bf-vlist-spacer" data-testid="virtual-bottom-spacer" style="height: {virtualWin.bottomSpacerPx}px" aria-hidden="true"></div>
    {/if}
    {#if footerSnippet}{@render footerSnippet()}{/if}
  </div>
</div>

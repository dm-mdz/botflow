<script lang="ts">
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { buildHourlyChartBars, computeCacheHitRate, type HourlyChartBar } from './usage-analytics';
  import {
    buildDailyChartBars,
    computeTotalTokens,
    formatCompactTokens,
    type DailyChartBar,
    type UsageDailyBucket,
    type UsageRangeKey,
    type UsageTurnRow,
    type VendorBreakdown,
  } from './usage-wire';

  interface Props {
    turns: readonly UsageTurnRow[];
    byVendor: readonly VendorBreakdown[];
    range?: UsageRangeKey;
    dailyBuckets?: readonly UsageDailyBucket[];
    showVendorShare?: boolean;
  }

  let { turns, byVendor, range = '7d', dailyBuckets, showVendorShare = true }: Props = $props();

  const trendTitle = $derived(
    range === '1d'
      ? t('今日 Token 趋势')
      : range === '30d'
        ? t('近 30 日 Token 趋势')
        : t('近 7 日 Token 趋势'),
  );

  const trendAriaLabel = $derived(
    range === '1d'
      ? t('今日 Token 消耗柱状图')
      : range === '30d'
        ? t('近 30 日 Token 消耗柱状图')
        : t('近 7 日 Token 消耗柱状图'),
  );

  const dailyBars = $derived(buildDailyChartBars(range, dailyBuckets, turns));
  const hourlyBars = $derived(range === '1d' ? buildHourlyChartBars(turns) : []);
  let chartStageEl = $state<HTMLDivElement | null>(null);
  let selectedDate = $state<string | null>(null);
  let selectedHourKey = $state<string | null>(null);
  let hoveredKey = $state<string | null>(null);
  let lastTouchMs = 0;

  const selectedBar = $derived(
    selectedDate ? (dailyBars.find((b) => b.date === selectedDate) ?? null) : null,
  );
  const activeTooltipBar = $derived.by<DailyChartBar | HourlyChartBar | null>(() => {
    const k = hoveredKey ?? selectedHourKey ?? selectedDate;
    if (!k) return null;
    return (
      hourlyBars.find((b) => b.key === k || b.date === k) ??
      dailyBars.find((b) => b.key === k || b.date === k) ??
      null
    );
  });
  const topPeakDailyKeys = $derived.by(() => {
    const sorted = [...dailyBars].filter((b) => b.tokens > 0).sort((a, b) => b.tokens - a.tokens);
    return new Set(sorted.slice(0, 3).map((b) => b.key));
  });
  const topPeakHourlyKeys = $derived.by(() => {
    const sorted = [...hourlyBars].filter((b) => b.tokens > 0).sort((a, b) => b.tokens - a.tokens);
    return new Set(sorted.slice(0, 3).map((b) => b.key));
  });
  const periodTotals = $derived.by(() => {
    let totalTokens = 0;
    let inputTokens = 0;
    let outputTokens = 0;
    let cacheReadTokens = 0;
    let turnsSum = 0;
    let costUsd = 0;
    for (const b of dailyBars) {
      totalTokens += b.totalTokens;
      inputTokens += b.inputTokens;
      outputTokens += b.outputTokens;
      cacheReadTokens += b.cacheReadTokens;
      turnsSum += b.turns;
      costUsd += b.costUsd;
    }
    return { totalTokens, inputTokens, outputTokens, cacheReadTokens, turns: turnsSum, costUsd };
  });

  function clearTooltipSelection(): void {
    selectedDate = null;
    selectedHourKey = null;
    hoveredKey = null;
  }

  function isRecentTouch(): boolean {
    return lastTouchMs > 0 && Date.now() - lastTouchMs < 700;
  }

  function handleStagePointerDown(ev: PointerEvent): void {
    lastTouchMs = ev.pointerType === 'touch' ? Date.now() : 0;
  }

  function handleBarPointerEnter(ev: PointerEvent, key: string): void {
    if (ev.pointerType === 'touch') {
      lastTouchMs = Date.now();
      return;
    }
    lastTouchMs = 0;
    hoveredKey = key;
  }

  function handleBarPointerLeave(ev: PointerEvent, key: string): void {
    if (ev.pointerType === 'touch') return;
    if (hoveredKey === key) hoveredKey = null;
  }

  function handleBarMouseEnter(key: string): void {
    if (isRecentTouch()) return;
    hoveredKey = key;
  }

  function handleBarMouseLeave(key: string): void {
    if (isRecentTouch()) return;
    if (hoveredKey === key) hoveredKey = null;
  }

  function handleBarFocus(key: string): void {
    if (isRecentTouch()) return;
    hoveredKey = key;
  }

  function handleBarBlur(key: string): void {
    if (hoveredKey === key) hoveredKey = null;
  }

  function toggleBarSelection(date: string): void {
    if (selectedDate === date) {
      clearTooltipSelection();
    } else {
      selectedHourKey = null;
      selectedDate = date;
    }
  }

  function toggleHourlySelection(key: string): void {
    if (selectedHourKey === key) {
      clearTooltipSelection();
    } else {
      selectedDate = null;
      selectedHourKey = key;
    }
  }

  function handleBarKeydown(ev: KeyboardEvent): void {
    if (ev.key === 'Escape' && (selectedDate !== null || selectedHourKey !== null || hoveredKey !== null)) {
      ev.preventDefault();
      clearTooltipSelection();
    }
  }

  $effect(() => {
    void range;
    clearTooltipSelection();
  });

  $effect(() => {
    if (selectedDate === null && selectedHourKey === null && hoveredKey === null) return;
    if (typeof document === 'undefined') return;
    const onDocPointerDown = (ev: PointerEvent): void => {
      const target = ev.target as Node | null;
      if (target && chartStageEl?.contains(target)) return;
      clearTooltipSelection();
    };
    document.addEventListener('pointerdown', onDocPointerDown, true);
    return () => document.removeEventListener('pointerdown', onDocPointerDown, true);
  });

  const vendorShares = $derived.by(() => {
    const mapped = byVendor.map((v) => ({
      ...v,
      tokens: computeTotalTokens(v),
    }));
    const total = Math.max(
      1,
      mapped.reduce((sum, v) => sum + v.tokens, 0),
    );
    return mapped.map((v) => ({
      ...v,
      pct: Math.max(4, Math.round((v.tokens / total) * 100)),
    }));
  });

  function formatVendorBreakdownTitle(
    item: VendorBreakdown & { tokens: number; pct: number },
    metaText: string,
  ): string {
    const parts = [
      `in ${item.inputTokens.toLocaleString()}`,
      `cache ${item.cacheReadTokens.toLocaleString()}`,
      `out ${item.outputTokens.toLocaleString()}`,
    ];
    if ((item.cacheCreationTokens ?? 0) > 0) {
      parts.push(`cache_write ${(item.cacheCreationTokens ?? 0).toLocaleString()}`);
    }
    if ((item.reasoningTokens ?? 0) > 0) {
      parts.push(`reasoning ${(item.reasoningTokens ?? 0).toLocaleString()}`);
    }
    return `${metaText} (${parts.join(' · ')})`;
  }
</script>

<div class="bf-uv-grid" class:is-single={!showVendorShare} data-testid="usage-visual-charts">
  <section class="bf-uv-card">
    <header class="bf-uv-head">
      <UiIcon name="bar-chart" size={15} />
      <h3 data-testid="usage-trend-title">{trendTitle}</h3>
      <span class="bf-uv-summary" data-testid="usage-trend-summary">
        {#if selectedBar}
          {selectedBar.date} · {formatCompactTokens(selectedBar.totalTokens)} tok · {isEn() ? `${selectedBar.turns} turns` : `${selectedBar.turns} 轮`} · in {formatCompactTokens(selectedBar.inputTokens)} / out {formatCompactTokens(selectedBar.outputTokens)} / cache {formatCompactTokens(selectedBar.cacheReadTokens)}{#if selectedBar.costUsd > 0} · ${selectedBar.costUsd.toFixed(4)}{/if}
        {:else}
          {isEn()
            ? `Total ${formatCompactTokens(periodTotals.totalTokens)} tok · ${periodTotals.turns} turns`
            : `共 ${formatCompactTokens(periodTotals.totalTokens)} tok · ${periodTotals.turns} 轮`}
        {/if}
      </span>
    </header>
    <div bind:this={chartStageEl} class="bf-chart-stage">
      {#if activeTooltipBar}
        {@const tipHit = computeCacheHitRate(activeTooltipBar)}
        <div class="bf-bar-tooltip" role="tooltip" data-testid="usage-bar-tooltip">
          <div class="bf-tt-hdr">
            <span>{activeTooltipBar.date}</span>
            <span>{isEn() ? `${activeTooltipBar.turns} turns` : `${activeTooltipBar.turns} 轮`}</span>
          </div>
          <div class="bf-tt-row">
            <span>{isEn() ? 'Total' : '总计'}</span>
            <span class="is-mono">{formatCompactTokens(activeTooltipBar.totalTokens)} ({activeTooltipBar.totalTokens.toLocaleString()})</span>
          </div>
          <div class="bf-tt-row">
            <span>{isEn() ? 'In / Cache / Out' : '输入 / 缓存 / 输出'}</span>
            <span class="is-mono">{formatCompactTokens(activeTooltipBar.inputTokens)} / {formatCompactTokens(activeTooltipBar.cacheReadTokens)} / {formatCompactTokens(activeTooltipBar.outputTokens)}</span>
          </div>
          <div class="bf-tt-row">
            <span>{isEn() ? 'Cache Hit / Cost' : '缓存命中 / 费用'}</span>
            <span class="is-mono">{tipHit.toFixed(1)}% · ${activeTooltipBar.costUsd.toFixed(4)}</span>
          </div>
        </div>
      {/if}

      {#if range === '1d'}
        <div
          class="bf-bar-chart is-dense is-hourly"
          style:grid-template-columns="repeat(24, minmax(0, 1fr))"
          role="group"
          aria-label={isEn() ? 'Today 24-hour distribution' : '今日 24 小时分布'}
          data-testid="usage-hourly-bar-chart"
        >
          {#each hourlyBars as hbar, idx (hbar.key)}
            {@const isSelected = selectedHourKey === hbar.key}
            {@const isHover = hoveredKey === hbar.key}
            {@const showTopVal = hbar.tokens > 0 && (isSelected || isHover || topPeakHourlyKeys.has(hbar.key))}
            {@const showLbl = idx === 0 || idx === 6 || idx === 12 || idx === 18 || idx === 23}
            <button
              type="button"
              class="bf-bar-col"
              class:is-selected={isSelected || isHover}
              aria-pressed={isSelected ? 'true' : 'false'}
              aria-label="{hbar.date}: {formatCompactTokens(hbar.totalTokens)} tok, {hbar.turns} turns"
              data-testid="usage-hour-bar-{String(hbar.hour).padStart(2, '0')}"
              onpointerdown={handleStagePointerDown}
              onpointerenter={(ev) => handleBarPointerEnter(ev, hbar.key)}
              onpointerleave={(ev) => handleBarPointerLeave(ev, hbar.key)}
              onmouseenter={() => handleBarMouseEnter(hbar.key)}
              onmouseleave={() => handleBarMouseLeave(hbar.key)}
              onfocus={() => handleBarFocus(hbar.key)}
              onblur={() => handleBarBlur(hbar.key)}
              onclick={() => toggleHourlySelection(hbar.key)}
              onkeydown={handleBarKeydown}
            >
              <span class="bf-bar-val" data-testid={showTopVal ? `usage-bar-val-${hbar.key}` : undefined}>
                {showTopVal ? formatCompactTokens(hbar.tokens) : ''}
              </span>
              <div class="bf-bar-track">
                <div class="bf-bar-fill" style:height="{hbar.pct}%"></div>
              </div>
              <span class="bf-bar-lbl" class:is-hidden={!showLbl}>{showLbl ? String(hbar.hour).padStart(2, '0') : ''}</span>
            </button>
          {/each}
        </div>
      {/if}

      <div
        class="bf-bar-chart"
        class:is-dense={dailyBars.length > 10}
        class:is-compact-today={range === '1d'}
        style:grid-template-columns="repeat({Math.max(1, dailyBars.length)}, minmax(0, 1fr))"
        role="group"
        aria-label={trendAriaLabel}
        data-testid="usage-daily-bar-chart"
      >
        {#each dailyBars as bar, idx (bar.key)}
          {@const isSelected = selectedBar?.date === bar.date}
          {@const isHover = hoveredKey === bar.key}
          {@const showTopVal =
            bar.tokens > 0 &&
            (dailyBars.length <= 12 || isSelected || isHover || topPeakDailyKeys.has(bar.key))}
          {@const showLabel =
            dailyBars.length <= 10 ||
            idx === 0 ||
            idx === dailyBars.length - 1 ||
            idx % 5 === 0}
          <button
            type="button"
            class="bf-bar-col"
            class:is-selected={isSelected}
            aria-pressed={isSelected ? 'true' : 'false'}
            aria-label="{bar.date}: {formatCompactTokens(bar.totalTokens)} tok, {bar.turns} turns"
            data-testid="usage-bar-{bar.date}"
            onpointerdown={handleStagePointerDown}
            onpointerenter={(ev) => handleBarPointerEnter(ev, bar.key)}
            onpointerleave={(ev) => handleBarPointerLeave(ev, bar.key)}
            onmouseenter={() => handleBarMouseEnter(bar.key)}
            onmouseleave={() => handleBarMouseLeave(bar.key)}
            onfocus={() => handleBarFocus(bar.key)}
            onblur={() => handleBarBlur(bar.key)}
            onclick={() => toggleBarSelection(bar.date)}
            onkeydown={handleBarKeydown}
          >
            <span class="bf-bar-val" data-testid={showTopVal ? `usage-bar-val-${bar.key}` : undefined}>
              {showTopVal ? formatCompactTokens(bar.tokens) : ''}
            </span>
            <div class="bf-bar-track">
              <div class="bf-bar-fill" style:height="{bar.pct}%"></div>
            </div>
            <span class="bf-bar-lbl" class:is-hidden={!showLabel}>{showLabel ? bar.label : ''}</span>
          </button>
        {/each}
      </div>
    </div>
  </section>

  {#if showVendorShare}
  <section class="bf-uv-card" data-testid="usage-vendor-share-card">
    <header class="bf-uv-head">
      <UiIcon name="pie-chart" size={15} />
      <h3>{t('各模型平台消耗占比')}</h3>
      <span class="bf-uv-badge" data-testid="usage-share-cache-badge">{t('含缓存')}</span>
    </header>
    {#if vendorShares.length === 0}
      <p class="bf-uv-empty">{t('暂无平台消耗数据')}</p>
    {:else}
      <div class="bf-share-list">
        {#each vendorShares as item (item.vendor)}
          {@const metaText = `${item.tokens.toLocaleString()} tok · ${item.pct}% · $${item.costUsd.toFixed(4)}`}
          <div class="bf-share-row" data-testid="usage-share-row-{item.vendor}">
            <div class="bf-share-top">
              <span class="bf-share-name">{item.vendor}</span>
              <span
                class="bf-share-meta"
                title={formatVendorBreakdownTitle(item, metaText)}
              >{metaText}</span>
            </div>
            <div class="bf-share-track">
              <div class="bf-share-fill" style:width="{item.pct}%"></div>
            </div>
          </div>
        {/each}
      </div>
    {/if}
  </section>
  {/if}
</div>

<style>
  .bf-uv-grid {
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(290px, 1fr));
    gap: var(--space-3);
  }
  .bf-uv-grid.is-single {
    grid-template-columns: 1fr;
  }
  .bf-uv-card {
    min-width: 0;
    padding: var(--space-4);
    border-radius: var(--radius-md);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
    display: flex;
    flex-direction: column;
    gap: var(--space-3);
  }
  .bf-uv-head {
    display: flex;
    align-items: center;
    flex-wrap: wrap;
    gap: 7px;
    color: var(--color-text-secondary);
  }
  .bf-uv-head h3 {
    margin: 0;
    font-size: 0.86rem;
    font-weight: 600;
    color: var(--color-text-primary);
  }
  .bf-uv-summary {
    margin-left: auto;
    font-size: 0.72rem;
    font-family: var(--font-mono);
    color: var(--color-text-muted);
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
    max-width: 100%;
  }
  .bf-uv-badge {
    margin-left: auto;
    padding: 1px 6px;
    border-radius: var(--radius-pill);
    background: var(--color-surface-elevated);
    color: var(--color-text-muted);
    font-size: 0.68rem;
    white-space: nowrap;
  }
  .bf-chart-stage {
    position: relative;
    display: flex;
    flex-direction: column;
    gap: 8px;
  }
  .bf-bar-tooltip {
    position: absolute;
    top: 0;
    right: 0;
    z-index: var(--z-popover);
    pointer-events: none;
    min-width: 210px;
    padding: 7px 10px;
    border-radius: var(--radius-sm);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    box-shadow: var(--shadow-float);
    font-size: 0.7rem;
    color: var(--color-text-secondary);
    display: flex;
    flex-direction: column;
    gap: 3px;
  }
  .bf-tt-hdr,
  .bf-tt-row {
    display: flex;
    justify-content: space-between;
    gap: 10px;
  }
  .bf-tt-hdr {
    font-weight: 600;
    color: var(--color-text-primary);
    border-bottom: 1px solid var(--color-border-subtle);
    padding-bottom: 3px;
  }
  .bf-tt-row .is-mono {
    font-family: var(--font-mono);
    color: var(--color-text-primary);
  }
  .bf-bar-chart {
    display: grid;
    gap: 8px;
    height: 132px;
    align-items: end;
  }
  .bf-bar-chart.is-compact-today {
    height: 56px;
  }
  .bf-bar-chart.is-dense {
    gap: 3px;
  }
  .bf-bar-val {
    font-size: 0.62rem;
    font-family: var(--font-mono);
    color: var(--color-text-muted);
    white-space: nowrap;
    min-height: 0.9em;
  }
  .bf-bar-col {
    min-width: 0;
    height: 100%;
    padding: 0;
    border: none;
    background: transparent;
    cursor: pointer;
    display: flex;
    flex-direction: column;
    align-items: center;
    gap: 6px;
  }
  .bf-bar-col:focus-visible {
    outline: 1.5px solid var(--color-accent);
    outline-offset: 2px;
    border-radius: var(--radius-sm);
  }
  .bf-bar-col.is-selected .bf-bar-track {
    box-shadow: 0 0 0 1.5px var(--color-accent);
  }
  .bf-bar-col.is-selected .bf-bar-lbl {
    color: var(--color-accent);
    font-weight: 600;
  }
  .bf-bar-track {
    flex: 1;
    width: 100%;
    max-width: 24px;
    border-radius: var(--radius-sm);
    background: var(--color-surface-elevated);
    display: flex;
    align-items: flex-end;
    overflow: hidden;
  }
  .bf-bar-fill {
    width: 100%;
    border-radius: var(--radius-sm);
    background: var(--color-accent);
    transition: height 0.25s ease;
  }
  .bf-bar-lbl {
    font-size: 0.68rem;
    color: var(--color-text-muted);
    font-family: var(--font-mono);
    white-space: nowrap;
    min-height: 1em;
  }
  .bf-bar-lbl.is-hidden {
    visibility: hidden;
  }
  .bf-share-list {
    display: flex;
    flex-direction: column;
    gap: 10px;
  }
  .bf-share-row {
    min-width: 0;
    display: flex;
    flex-direction: column;
    gap: 5px;
  }
  .bf-share-top {
    min-width: 0;
    display: flex;
    justify-content: space-between;
    align-items: baseline;
    gap: 4px 12px;
    flex-wrap: wrap;
    font-size: 0.78rem;
  }
  .bf-share-name {
    font-weight: 600;
    color: var(--color-text-primary);
    text-transform: uppercase;
    white-space: nowrap;
    flex-shrink: 0;
  }
  .bf-share-meta {
    min-width: 0;
    max-width: 100%;
    font-size: 0.72rem;
    color: var(--color-text-muted);
    font-family: var(--font-mono);
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .bf-share-track {
    height: 6px;
    border-radius: var(--radius-pill);
    background: var(--color-surface-elevated);
    overflow: hidden;
  }
  .bf-share-fill {
    height: 100%;
    border-radius: var(--radius-pill);
    background: var(--color-accent);
  }
  .bf-uv-empty {
    margin: 0;
    font-size: 0.78rem;
    color: var(--color-text-muted);
  }
</style>

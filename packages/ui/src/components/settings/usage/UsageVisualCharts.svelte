<script lang="ts">
  import './usage_visual_charts.css';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { UiIcon } from '../../common';
  import UsageVendorShareCard from './UsageVendorShareCard.svelte';
  import {
    buildDailyChartBars,
    computeCacheHitPct,
    formatCompactTokens,
    type DailyChartBar,
    type HourlyChartBar,
    type UsageDailyBucket,
    type UsageRangeKey,
    type UsageTurnRow,
    type VendorBreakdown,
  } from './usage_wire';

  interface Props {
    turns: readonly UsageTurnRow[];
    byVendor: readonly VendorBreakdown[];
    range?: UsageRangeKey;
    dailyBuckets?: readonly UsageDailyBucket[];
    hourlyBuckets?: readonly HourlyChartBar[];
    showVendorShare?: boolean;
  }

  let { turns, byVendor, range = '7d', dailyBuckets, hourlyBuckets, showVendorShare = true }: Props = $props();

  function buildEmptyHourlyBars(): HourlyChartBar[] {
    const now = new Date();
    const day = `${now.getFullYear()}-${String(now.getMonth() + 1).padStart(2, '0')}-${String(now.getDate()).padStart(2, '0')}`;
    return Array.from({ length: 24 }, (_, hour) => {
      const hh = String(hour).padStart(2, '0');
      return {
        key: `${day}T${hh}`, hour, label: `${hh}:00`, date: `${day} ${hh}:00`,
        tokens: 0, totalTokens: 0, inputTokens: 0, outputTokens: 0,
        cacheReadTokens: 0, cacheHitPct: 0, turns: 0, costUsd: 0, pct: 4,
      };
    });
  }

  const trendTitle = $derived(
    range === '1d' ? t('今日 Token 趋势') : range === '30d' ? t('近 30 日 Token 趋势') : t('近 7 日 Token 趋势'),
  );
  const trendAriaLabel = $derived(
    range === '1d'
      ? t('今日 Token 消耗柱状图')
      : range === '30d'
        ? t('近 30 日 Token 消耗柱状图')
        : t('近 7 日 Token 消耗柱状图'),
  );

  const dailyBars = $derived(buildDailyChartBars(range, dailyBuckets, turns));
  const hourlyBars = $derived(
    range !== '1d' ? [] : (hourlyBuckets && hourlyBuckets.length > 0 ? hourlyBuckets : buildEmptyHourlyBars()),
  );
  let chartStageEl = $state<HTMLDivElement | null>(null);
  let selectedDate = $state<string | null>(null);
  let selectedHourKey = $state<string | null>(null);
  let hoveredKey = $state<string | null>(null);
  let lastTouchMs = 0;

  const selectedBar = $derived(selectedDate ? (dailyBars.find((b) => b.date === selectedDate) ?? null) : null);
  const activeTooltipBar = $derived.by<DailyChartBar | HourlyChartBar | null>(() => {
    const k = hoveredKey ?? selectedHourKey ?? selectedDate;
    if (!k) return null;
    return hourlyBars.find((b) => b.key === k || b.date === k) ?? dailyBars.find((b) => b.key === k || b.date === k) ?? null;
  });
  const topPeakDailyKeys = $derived(
    new Set([...dailyBars].filter((b) => b.tokens > 0).sort((a, b) => b.tokens - a.tokens).slice(0, 3).map((b) => b.key)),
  );
  const topPeakHourlyKeys = $derived(
    new Set([...hourlyBars].filter((b) => b.tokens > 0).sort((a, b) => b.tokens - a.tokens).slice(0, 3).map((b) => b.key)),
  );
  const periodTotals = $derived.by(() => {
    let totalTokens = 0, inputTokens = 0, outputTokens = 0, cacheReadTokens = 0, turnsSum = 0, costUsd = 0;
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
  const isRecentTouch = () => lastTouchMs > 0 && Date.now() - lastTouchMs < 700;
  function handleStagePointerDown(ev: PointerEvent): void { lastTouchMs = ev.pointerType === 'touch' ? Date.now() : 0; }
  function handleBarPointerEnter(ev: PointerEvent, key: string): void {
    if (ev.pointerType === 'touch') {
      lastTouchMs = Date.now();
      return;
    }
    lastTouchMs = 0;
    hoveredKey = key;
  }
  function handleBarPointerLeave(ev: PointerEvent, key: string): void {
    if (ev.pointerType !== 'touch' && hoveredKey === key) hoveredKey = null;
  }
  function handleBarMouseEnter(key: string): void { if (!isRecentTouch()) hoveredKey = key; }
  function handleBarMouseLeave(key: string): void { if (!isRecentTouch() && hoveredKey === key) hoveredKey = null; }
  function handleBarFocus(key: string): void { if (!isRecentTouch()) hoveredKey = key; }
  function handleBarBlur(key: string): void { if (hoveredKey === key) hoveredKey = null; }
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

  $effect(() => { void range; clearTooltipSelection(); });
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
        {@const tipHit = computeCacheHitPct(activeTooltipBar)}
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
        <div class="bf-bar-chart is-dense is-hourly" style:grid-template-columns="repeat(24, minmax(0, 1fr))" role="group" aria-label={isEn() ? 'Today 24-hour distribution' : '今日 24 小时分布'} data-testid="usage-hourly-bar-chart">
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
              <span class="bf-bar-val" data-testid={showTopVal ? `usage-bar-val-${hbar.key}` : undefined}>{showTopVal ? formatCompactTokens(hbar.tokens) : ''}</span>
              <div class="bf-bar-track"><div class="bf-bar-fill" style:height="{hbar.pct}%"></div></div>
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
          {@const showTopVal = bar.tokens > 0 && (dailyBars.length <= 12 || isSelected || isHover || topPeakDailyKeys.has(bar.key))}
          {@const showLabel = dailyBars.length <= 10 || idx === 0 || idx === dailyBars.length - 1 || idx % 5 === 0}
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
            <span class="bf-bar-val" data-testid={showTopVal ? `usage-bar-val-${bar.key}` : undefined}>{showTopVal ? formatCompactTokens(bar.tokens) : ''}</span>
            <div class="bf-bar-track"><div class="bf-bar-fill" style:height="{bar.pct}%"></div></div>
            <span class="bf-bar-lbl" class:is-hidden={!showLabel}>{showLabel ? bar.label : ''}</span>
          </button>
        {/each}
      </div>
    </div>
  </section>

  {#if showVendorShare}
    <UsageVendorShareCard {byVendor} />
  {/if}
</div>

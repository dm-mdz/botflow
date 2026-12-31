<script module lang="ts">
  const USAGE_NUM_FMT = new Intl.NumberFormat();
  export const formatUsageNumber = (value: number): string => USAGE_NUM_FMT.format(value);
</script>

<script lang="ts">
  import { isEn } from '../../../lib/i18n/index.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { UiIcon } from '../../common';
  import {
    computeCacheHitPct,
    computeTotalTokens,
    formatCompactTokens,
    type DestinationRankItem,
    type UsageBotBucket,
    type UsageBucketMetrics,
    type UsageDailyBucket,
    type UsageDestinationDim,
    type UsageModelBucket,
    type UsageProjectBucket,
    type UsageTurnRow,
    type VendorBreakdown,
  } from './usage_wire';

  interface Props {
    byVendor: readonly VendorBreakdown[];
    byModel?: readonly UsageModelBucket[];
    byProject?: readonly UsageProjectBucket[];
    byBot?: readonly UsageBotBucket[];
    hasAuthoritativeDims?: boolean;
    turns: readonly UsageTurnRow[];
    dailyBuckets: readonly UsageDailyBucket[];
    totalTurns: number;
  }

  let {
    byVendor,
    byModel = [],
    byProject = [],
    byBot = [],
    hasAuthoritativeDims = false,
    turns,
    dailyBuckets,
    totalTurns,
  }: Props = $props();

  let activeDim = $state<UsageDestinationDim>('vendor');
  let showAllDays = $state(false);

  const projectNameById = $derived(
    new Map(workspaceStore.projects.map((p) => [p.id, p.name] as const)),
  );
  const botNameById = $derived(
    new Map(workspaceStore.bots.map((b) => [b.id, b.name] as const)),
  );
  const isSampled = $derived(
    activeDim !== 'vendor' && !hasAuthoritativeDims && totalTurns > turns.length && turns.length > 0,
  );

  function toRankItems(
    entries: ReadonlyArray<{ id: string; label: string; m: UsageBucketMetrics }>,
  ): DestinationRankItem[] {
    const sliced = entries.slice(0, 10);
    const grandTotal = Math.max(1, sliced.reduce((sum, e) => sum + computeTotalTokens(e.m), 0));
    return sliced.map((e) => {
      const tot = computeTotalTokens(e.m);
      const pct = typeof e.m.pct === 'number' && e.m.pct >= 0
        ? e.m.pct
        : Math.max(tot > 0 ? 2 : 0, Math.round((tot / grandTotal) * 100));
      return {
        id: e.id,
        label: e.label,
        totalTokens: tot,
        compactTokens: formatCompactTokens(tot),
        exactTokens: formatUsageNumber(tot),
        pct,
        turns: e.m.turns,
        cacheHitPct: computeCacheHitPct(e.m),
        costUsd: e.m.costUsd,
      };
    });
  }

  const rankings = $derived.by<DestinationRankItem[]>(() => {
    if (activeDim === 'vendor') {
      return toRankItems(byVendor.map((v) => {
        const id = (v.vendor || 'unknown').trim() || 'unknown';
        return { id, label: id.toUpperCase(), m: v };
      }));
    }
    if (activeDim === 'model') {
      return toRankItems(byModel.map((b) => {
        const model = (b.model || '').trim() || 'unknown';
        return { id: `model:${model}`, label: model, m: b };
      }));
    }
    if (activeDim === 'project') {
      return toRankItems(byProject.map((b) => ({
        id: `proj:${b.projId}`,
        label: projectNameById.get(b.projId) ?? (b.projId > 0 ? `Project #${b.projId}` : 'Unassigned'),
        m: b,
      })));
    }
    return toRankItems(byBot.map((b) => ({
      id: `bot:${b.botId}`,
      label: botNameById.get(b.botId) ?? (b.botId > 0 ? `Bot #${b.botId}` : 'Unknown Bot'),
      m: b,
    })));
  });
  const sortedDaily = $derived(
    [...dailyBuckets].sort((a, b) => b.date.localeCompare(a.date)),
  );
  const visibleDaily = $derived(showAllDays ? sortedDaily : sortedDaily.slice(0, 7));

  const dimTabs = $derived<ReadonlyArray<{ id: UsageDestinationDim; label: string }>>([
    { id: 'vendor', label: isEn() ? 'Platform' : '按平台' },
    { id: 'project', label: isEn() ? 'Project' : '按项目' },
    { id: 'bot', label: isEn() ? 'Bot' : '按 Bot' },
    { id: 'model', label: isEn() ? 'Model' : '按模型' },
  ]);
</script>

<div class="bf-ub-container">
  <div class="bf-ub-grid" data-testid="usage-bottom-grid">
  <section class="bf-ub-card" data-testid="usage-leaderboard-card">
    <header class="bf-ub-head">
      <div class="bf-ub-title-grp">
        <UiIcon name="layers" size={15} />
        <h3>{isEn() ? 'Usage Breakdown' : '消耗去向排行'}</h3>
        {#if isSampled && activeDim !== 'vendor'}
          <span class="bf-ub-sampled" data-testid="usage-sampled-badge">
            {isEn() ? `Recent ${turns.length} turns` : `基于最近 ${turns.length} 轮明细`}
          </span>
        {/if}
      </div>
      <div class="bf-ub-tabs" role="tablist" aria-label={isEn() ? 'Breakdown dimension' : '消耗维度'}>
        {#each dimTabs as tab (tab.id)}
          <button
            type="button"
            role="tab"
            class="bf-ub-tab"
            class:is-active={activeDim === tab.id}
            aria-selected={activeDim === tab.id}
            data-testid="usage-rank-tab-{tab.id}"
            onclick={() => (activeDim = tab.id)}
          >
            {tab.label}
          </button>
        {/each}
      </div>
    </header>

    {#if rankings.length === 0}
      <p class="bf-ub-empty">{isEn() ? 'No breakdown data in this range' : '当前范围内暂无排行数据'}</p>
    {:else}
      <div class="bf-ub-list" data-testid="usage-leaderboard-list">
        {#each rankings as item, idx (item.id)}
          <div class="bf-ub-row" data-testid="usage-rank-row-{idx}">
            <div
              class="bf-ub-row-top"
              data-testid={activeDim === 'vendor' ? `usage-share-row-${item.id}` : undefined}
            >
              <span class="bf-ub-rank">{idx + 1}</span>
              <span class="bf-ub-name" title={item.label}>{item.label}</span>
              <span class="bf-ub-meta" title="{item.exactTokens} tok">
                {item.compactTokens} ({item.exactTokens} tok) · {item.pct}% · {isEn() ? `${item.turns}t` : `${item.turns}轮`} · ${item.costUsd.toFixed(4)}
              </span>
            </div>
            <div class="bf-ub-track">
              <div class="bf-ub-fill" style:width="{item.pct}%"></div>
            </div>
          </div>
        {/each}
      </div>
    {/if}
    {#if activeDim === 'vendor'}
      <span class="bf-ub-scope-note" data-testid="usage-share-cache-badge">
        {isEn() ? 'Full SQL by_vendor aggregate (incl. cache)' : '全量 SQL by_vendor 聚合（含缓存）'}
      </span>
    {/if}
  </section>

  <section class="bf-ub-card" data-testid="usage-daily-table-card">
    <header class="bf-ub-head">
      <div class="bf-ub-title-grp">
        <UiIcon name="list" size={15} />
        <h3>{isEn() ? 'Daily Detail' : '每日清晰明细'}</h3>
      </div>
      {#if sortedDaily.length > 7}
        <button
          type="button"
          class="bf-ub-toggle"
          data-testid="usage-daily-table-toggle"
          onclick={() => (showAllDays = !showAllDays)}
        >
          {showAllDays
            ? (isEn() ? 'Show 7 days' : '仅看近 7 天')
            : (isEn() ? `Expand all ${sortedDaily.length} days` : `展开全部 ${sortedDaily.length} 天`)}
        </button>
      {/if}
    </header>

    {#if visibleDaily.length === 0}
      <p class="bf-ub-empty">{isEn() ? 'No daily buckets in this range' : '当前范围内暂无每日明细'}</p>
    {:else}
      <div class="bf-ub-tbl-wrap">
        <table class="bf-ub-tbl" data-testid="usage-daily-table">
          <thead>
            <tr>
              <th>{isEn() ? 'Date' : '日期'}</th>
              <th class="is-num">{isEn() ? 'Turns' : '轮数'}</th>
              <th class="is-num">{isEn() ? 'Total' : '总 Token'}</th>
              <th class="is-num">{isEn() ? 'Input' : '新增输入'}</th>
              <th class="is-num">{isEn() ? 'Cache Read' : '缓存命中'}</th>
              <th class="is-num">{isEn() ? 'Output' : '输出'}</th>
              <th class="is-num">{isEn() ? 'Cost' : '估算费用'}</th>
            </tr>
          </thead>
          <tbody>
            {#each visibleDaily as row (row.date)}
              {@const tot = computeTotalTokens(row)}
              {@const hitPct = computeCacheHitPct(row)}
              <tr data-testid="usage-daily-row-{row.date}">
                <td class="is-mono" data-label={isEn() ? 'Date' : '日期'}>{row.date}</td>
                <td class="is-num is-mono" data-label={isEn() ? 'Turns' : '轮数'}>{formatUsageNumber(row.turns)}</td>
                <td class="is-num is-mono" data-label={isEn() ? 'Total' : '总 Token'} title={formatUsageNumber(tot)}>{formatCompactTokens(tot)}</td>
                <td class="is-num is-mono" data-label={isEn() ? 'Input' : '新增输入'} title={formatUsageNumber(row.inputTokens)}>{formatCompactTokens(row.inputTokens)}</td>
                <td class="is-num is-mono" data-label={isEn() ? 'Cache Read' : '缓存命中'} title={formatUsageNumber(row.cacheReadTokens)}>
                  {formatCompactTokens(row.cacheReadTokens)} ({hitPct.toFixed(0)}%)
                </td>
                <td class="is-num is-mono" data-label={isEn() ? 'Output' : '输出'} title={formatUsageNumber(row.outputTokens)}>{formatCompactTokens(row.outputTokens)}</td>
                <td class="is-num is-mono" data-label={isEn() ? 'Cost' : '估算费用'}>${row.costUsd.toFixed(4)}</td>
              </tr>
            {/each}
          </tbody>
        </table>
      </div>
    {/if}
  </section>
  </div>
</div>

<style>
  .bf-ub-container { container-type: inline-size; width: 100%; }
  .bf-ub-grid { display: grid; grid-template-columns: minmax(0, 1fr) minmax(0, 1.15fr); gap: var(--space-3); }
  @container (max-width: 820px) { .bf-ub-grid { grid-template-columns: 1fr; } }
  .bf-ub-card { min-width: 0; padding: var(--space-4); border-radius: var(--radius-md); background: var(--color-surface-card); border: 1px solid var(--color-border-subtle); display: flex; flex-direction: column; gap: var(--space-3); }
  .bf-ub-scope-note { align-self: flex-start; padding: 2px 8px; border-radius: var(--radius-pill); background: var(--color-surface-elevated); color: var(--color-text-muted); font-size: 0.7rem; font-family: var(--font-mono); }
  .bf-ub-head { display: flex; align-items: center; justify-content: space-between; flex-wrap: wrap; gap: 8px; }
  .bf-ub-title-grp { display: inline-flex; align-items: center; gap: 7px; color: var(--color-text-secondary); }
  .bf-ub-title-grp h3 { margin: 0; font-size: 0.86rem; font-weight: 600; color: var(--color-text-primary); }
  .bf-ub-sampled { padding: 1px 7px; border-radius: var(--radius-pill); background: var(--color-warning-subtle); color: var(--color-warning); font-size: 0.68rem; font-weight: 600; }
  .bf-ub-tabs { display: inline-flex; padding: 2px; border-radius: var(--radius-sm); background: var(--color-surface-elevated); border: 1px solid var(--color-border-subtle); gap: 2px; }
  .bf-ub-tab { padding: 3px 10px; border: none; border-radius: var(--radius-sm); background: transparent; color: var(--color-text-muted); font-size: 0.74rem; cursor: pointer; }
  .bf-ub-tab.is-active { background: var(--color-surface-card); color: var(--color-text-primary); font-weight: 600; box-shadow: var(--shadow-card); }
  .bf-ub-list { display: flex; flex-direction: column; gap: 9px; }
  .bf-ub-row { display: flex; flex-direction: column; gap: 4px; }
  .bf-ub-row-top { display: flex; align-items: center; flex-wrap: wrap; gap: 8px; row-gap: 2px; font-size: 0.76rem; }
  .bf-ub-rank { width: 18px; height: 18px; border-radius: var(--radius-pill); background: var(--color-surface-elevated); color: var(--color-text-muted); font-family: var(--font-mono); font-size: 0.68rem; display: inline-flex; align-items: center; justify-content: center; flex-shrink: 0; }
  .bf-ub-name { font-weight: 600; color: var(--color-text-primary); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; min-width: 64px; }
  .bf-ub-meta { margin-left: auto; font-size: 0.71rem; font-family: var(--font-mono); color: var(--color-text-muted); white-space: normal; text-align: right; max-width: 100%; }
  .bf-ub-track { height: 5px; border-radius: var(--radius-pill); background: var(--color-surface-elevated); overflow: hidden; }
  .bf-ub-fill { height: 100%; border-radius: var(--radius-pill); background: var(--color-accent); }
  .bf-ub-toggle { padding: 3px 9px; border-radius: var(--radius-sm); border: 1px solid var(--color-border-subtle); background: var(--color-surface-elevated); color: var(--color-text-secondary); font-size: 0.73rem; cursor: pointer; }
  .bf-ub-tbl-wrap { width: 100%; overflow-x: auto; }
  .bf-ub-tbl { width: 100%; border-collapse: collapse; font-size: 0.75rem; }
  .bf-ub-tbl th, .bf-ub-tbl td { padding: 6px 8px; border-bottom: 1px solid var(--color-border-subtle); text-align: left; white-space: nowrap; }
  .bf-ub-tbl th { font-size: 0.7rem; font-weight: 600; color: var(--color-text-muted); }
  .bf-ub-tbl .is-num { text-align: right; }
  .bf-ub-tbl .is-mono { font-family: var(--font-mono); }
  .bf-ub-empty { margin: 0; font-size: 0.78rem; color: var(--color-text-muted); }

  /* BF-987: Portrait / <=760px / .ph-subpage stacked 2-col daily detail cards (0 horizontal scroll, 0 clipped columns) */
  :global(html[data-shell-mode='phone_portrait']) .bf-ub-tbl-wrap,
  :global(.ph-subpage) .bf-ub-tbl-wrap { overflow-x: hidden; max-width: 100%; }
  :global(html[data-shell-mode='phone_portrait']) .bf-ub-tbl,
  :global(html[data-shell-mode='phone_portrait']) .bf-ub-tbl tbody,
  :global(.ph-subpage) .bf-ub-tbl,
  :global(.ph-subpage) .bf-ub-tbl tbody { display: block; width: 100%; }
  :global(html[data-shell-mode='phone_portrait']) .bf-ub-tbl thead,
  :global(.ph-subpage) .bf-ub-tbl thead { display: none; }
  :global(html[data-shell-mode='phone_portrait']) .bf-ub-tbl tr,
  :global(.ph-subpage) .bf-ub-tbl tr {
    display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 6px 10px;
    padding: 10px 12px; margin-bottom: 8px; border: 1px solid var(--color-border-subtle);
    border-radius: var(--radius-md); background: var(--color-surface-elevated); box-sizing: border-box;
  }
  :global(html[data-shell-mode='phone_portrait']) .bf-ub-tbl tr:last-child,
  :global(.ph-subpage) .bf-ub-tbl tr:last-child { margin-bottom: 0; }
  :global(html[data-shell-mode='phone_portrait']) .bf-ub-tbl td,
  :global(.ph-subpage) .bf-ub-tbl td {
    display: flex; align-items: baseline; justify-content: space-between; gap: 6px;
    padding: 0; border-bottom: none; white-space: normal; min-width: 0; text-align: right;
  }
  :global(html[data-shell-mode='phone_portrait']) .bf-ub-tbl td:first-child,
  :global(.ph-subpage) .bf-ub-tbl td:first-child {
    grid-column: 1 / -1; padding-bottom: 6px; margin-bottom: 2px;
    border-bottom: 1px solid var(--color-border-subtle); font-weight: 600; color: var(--color-text-primary);
  }
  :global(html[data-shell-mode='phone_portrait']) .bf-ub-tbl td::before,
  :global(.ph-subpage) .bf-ub-tbl td::before {
    content: attr(data-label); font-family: inherit; font-size: 0.72rem;
    font-weight: 500; color: var(--color-text-muted); text-align: left; flex-shrink: 0;
  }
  @media (max-width: 760px) {
    .bf-ub-tbl-wrap { overflow-x: hidden; max-width: 100%; }
    .bf-ub-tbl, .bf-ub-tbl tbody { display: block; width: 100%; }
    .bf-ub-tbl thead { display: none; }
    .bf-ub-tbl tr {
      display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 6px 10px;
      padding: 10px 12px; margin-bottom: 8px; border: 1px solid var(--color-border-subtle);
      border-radius: var(--radius-md); background: var(--color-surface-elevated); box-sizing: border-box;
    }
    .bf-ub-tbl tr:last-child { margin-bottom: 0; }
    .bf-ub-tbl td {
      display: flex; align-items: baseline; justify-content: space-between; gap: 6px;
      padding: 0; border-bottom: none; white-space: normal; min-width: 0; text-align: right;
    }
    .bf-ub-tbl td:first-child {
      grid-column: 1 / -1; padding-bottom: 6px; margin-bottom: 2px;
      border-bottom: 1px solid var(--color-border-subtle); font-weight: 600; color: var(--color-text-primary);
    }
    .bf-ub-tbl td::before {
      content: attr(data-label); font-family: inherit; font-size: 0.72rem;
      font-weight: 500; color: var(--color-text-muted); text-align: left; flex-shrink: 0;
    }
  }
</style>

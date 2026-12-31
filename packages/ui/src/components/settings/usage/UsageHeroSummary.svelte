<script lang="ts">
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { UiIcon } from '../../common';
  import { formatUsageNumber } from './UsageBreakdownSection.svelte';
  import {
    formatCompactTokens,
    type BudgetProgressView,
    type BudgetScopeType,
    type NormalizedUsageQuery,
    type PeriodDeltaResult,
  } from './usage_wire';

  type UsageSummary = NormalizedUsageQuery['summary'];
  type BudgetProgressDisplay = BudgetProgressView;
  type PeriodDeltaDisplay = PeriodDeltaResult;

  interface Props {
    summary: UsageSummary;
    totalTokens: number;
    billedTokens: number;
    cacheHitPct: number;
    avgTokensPerTurn: number;
    avgCostPerTurn: number;
    periodDelta: PeriodDeltaDisplay;
    deltaLabel: string;
    budgetProgress: BudgetProgressDisplay;
    budgetError: string | null;
    scopeType: BudgetScopeType;
  }

  let {
    summary,
    totalTokens,
    billedTokens,
    cacheHitPct,
    avgTokensPerTurn,
    avgCostPerTurn,
    periodDelta,
    deltaLabel,
    budgetProgress,
    budgetError,
    scopeType,
  }: Props = $props();
</script>

<section class="bf-hero-grid" data-testid="usage-hero-grid">
  <div class="bf-hero-card" data-testid="usage-hero-card">
    <div class="bf-hero-top">
      <div class="bf-hero-lead">
        <div class="bf-hero-lbl">
          <UiIcon name="activity" size={14} />
          <span>{isEn() ? 'Total Tokens' : '总消耗 Token'}</span>
        </div>
        <div class="bf-hero-val-row">
          <span class="bf-hero-val" title="{formatUsageNumber(totalTokens)} tok" data-testid="usage-hero-total">
            {formatCompactTokens(totalTokens)}
          </span>
          {#if periodDelta.deltaPct !== null}
            <span
              class="bf-hero-delta"
              class:is-up={periodDelta.deltaPct > 0}
              class:is-down={periodDelta.deltaPct < 0}
              data-testid="usage-period-delta"
            >
              {deltaLabel} {periodDelta.deltaPct >= 0 ? '+' : ''}{periodDelta.deltaPct.toFixed(1)}%
            </span>
          {/if}
        </div>
      </div>
      <span class="bf-cache-pill" data-testid="usage-hero-cache-hit">
        {isEn() ? 'Cache Hit' : '缓存命中率'} {cacheHitPct.toFixed(1)}%
      </span>
    </div>
    <div class="bf-hero-submetrics">
      <span title="{formatUsageNumber(billedTokens)} tok" data-testid="usage-hero-billed">
        {isEn() ? 'Billed:' : '有效计费：'}<strong>{formatCompactTokens(billedTokens)}</strong>
      </span>
      <span data-testid="usage-kpi-turns" data-exact-value={formatUsageNumber(summary.totalTurns)}>
        {isEn() ? 'Turns:' : '对话轮数：'}<strong>{formatUsageNumber(summary.totalTurns)}</strong>
      </span>
      <span title="{formatUsageNumber(summary.cacheReadTokens)} tok" data-testid="usage-hero-cache-saved">
        {isEn() ? 'Cache Saved:' : '缓存节省：'}<strong>{formatCompactTokens(summary.cacheReadTokens)}</strong>
      </span>
    </div>
  </div>

  <div class="bf-hero-card bf-hero-budget-card" data-testid="usage-hero-budget-card">
    <div class="bf-hero-lbl">
      <UiIcon name="dollar" size={14} />
      <span>{isEn() ? 'Est. Cost & Daily Budget' : '估算费用 & 今日预算进度'}</span>
    </div>
    <div class="bf-hero-b-head" data-testid="usage-budget-progress">
      <span class="bf-cost-big" data-testid="usage-kpi-cost" data-exact-value={summary.costUsd.toFixed(4)}>
        <span data-testid="usage-hero-cost">${summary.costUsd.toFixed(4)}</span>
      </span>
      {#if budgetError}
        <span class="bf-hero-b-err" data-testid="usage-budget-error">{isEn() ? 'Budget RPC failed' : '预算加载失败'}</span>
      {:else if !budgetProgress.enabled}
        <span class="bf-hero-b-off" data-testid="usage-budget-disabled">{isEn() ? 'Daily budget alert disabled' : '未启用日预算预警'}</span>
      {:else}
        <span class="bf-hero-b-num">
          {isEn()
            ? `Today $${budgetProgress.todayCostUsd.toFixed(2)} / Cap $${budgetProgress.limitUsd.toFixed(2)} (${budgetProgress.ratioPct}%)`
            : `今日 $${budgetProgress.todayCostUsd.toFixed(2)} / 熔断 $${budgetProgress.limitUsd.toFixed(2)} (${budgetProgress.ratioPct}%)`}
        </span>
      {/if}
    </div>
    {#if budgetProgress.enabled}
      <div class="bf-hero-b-track" role="progressbar" aria-label={isEn() ? 'Daily budget usage' : '今日预算已用比例'}>
        <div class="bf-hero-b-fill is-{budgetProgress.tone}" style:width="{Math.min(100, budgetProgress.ratioPct)}%"></div>
      </div>
      <div class="bf-hero-b-sub">
        {isEn()
          ? `Warn $${budgetProgress.warnUsd.toFixed(2)} · Hard Cap $${budgetProgress.limitUsd.toFixed(2)} · ${scopeType === 'proj' ? 'Project daily budget on' : 'Global daily budget on'}`
          : `预警线 $${budgetProgress.warnUsd.toFixed(2)} · 硬熔断 $${budgetProgress.limitUsd.toFixed(2)} · ${scopeType === 'proj' ? '项目日预算已开启' : '全局日预算已开启'}`}
      </div>
    {:else if !budgetError}
      <div class="bf-hero-b-track is-disabled" aria-hidden="true"></div>
      <div class="bf-hero-b-sub">
        {isEn() ? 'Configure warn & hard cap thresholds below' : '可在下方配置预警线与硬熔断阈值'}
      </div>
    {/if}
  </div>
</section>

<div class="bf-kpi-grid" data-testid="usage-kpi-strip" data-bf912-kpi="minimal">
  <div class="bf-kpi" data-testid="usage-kpi-input" data-exact-value={formatUsageNumber(summary.inputTokens)}>
    <div class="bf-k-top">
      <span class="bf-k-lbl"><UiIcon name="arrow-up-right" size={14} /><span>{t('新增输入 Token')}</span></span>
      <span class="bf-k-corner">{formatUsageNumber(summary.inputTokens)}</span>
    </div>
    <div class="bf-k-val" title={formatUsageNumber(summary.inputTokens)}>{formatCompactTokens(summary.inputTokens)}</div>
  </div>
  <div class="bf-kpi" data-testid="usage-kpi-cache-read" data-exact-value={formatUsageNumber(summary.cacheReadTokens)}>
    <div class="bf-k-top">
      <span class="bf-k-lbl"><UiIcon name="database" size={14} /><span>{t('缓存读取 Token')}</span></span>
      <span class="bf-k-corner">{formatUsageNumber(summary.cacheReadTokens)}</span>
    </div>
    <div class="bf-k-val" title={formatUsageNumber(summary.cacheReadTokens)}>{formatCompactTokens(summary.cacheReadTokens)}</div>
  </div>
  <div class="bf-kpi" data-testid="usage-kpi-output" data-exact-value={formatUsageNumber(summary.outputTokens)}>
    <div class="bf-k-top">
      <span class="bf-k-lbl"><UiIcon name="arrow-down-left" size={14} /><span>{t('输出 Token')}</span></span>
      <span class="bf-k-corner">{formatUsageNumber(summary.outputTokens)}</span>
    </div>
    <div class="bf-k-val" title={formatUsageNumber(summary.outputTokens)}>{formatCompactTokens(summary.outputTokens)}</div>
  </div>
  <div class="bf-kpi" data-testid="usage-kpi-avg-per-turn" data-exact-value={formatUsageNumber(avgTokensPerTurn)}>
    <div class="bf-k-top">
      <span class="bf-k-lbl"><UiIcon name="bar-chart" size={14} /><span>{isEn() ? 'Avg / Turn' : '平均单轮消耗'}</span></span>
      <span class="bf-k-corner">{isEn() ? `~$${avgCostPerTurn.toFixed(4)} / turn` : `约 $${avgCostPerTurn.toFixed(4)} / 轮`}</span>
    </div>
    <div class="bf-k-val" title={formatUsageNumber(avgTokensPerTurn)}>{formatCompactTokens(avgTokensPerTurn)}</div>
  </div>
</div>

<style>
  .bf-hero-card,
  .bf-kpi {
    border-radius: 12px;
  }
  .bf-cache-pill,
  .bf-hero-delta,
  .bf-k-corner {
    border-radius: 8px;
    font-variant-numeric: tabular-nums;
  }
  .bf-k-top {
    justify-content: space-between;
    gap: 8px;
  }
  .bf-k-lbl {
    display: inline-flex;
    align-items: center;
    gap: 4px;
    min-width: 0;
  }
  .bf-k-corner {
    padding: 1px 6px;
    background: var(--color-surface-elevated);
    color: var(--color-text-muted);
    font-family: var(--font-mono);
    font-size: 0.68rem;
    white-space: nowrap;
    max-width: 100%;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  :global(html[data-shell-mode='phone_portrait']) .bf-k-top,
  :global(.ph-subpage) .bf-k-top {
    flex-direction: column;
    align-items: flex-start;
    justify-content: flex-start;
    gap: 4px;
  }
  :global(html[data-shell-mode='phone_portrait']) .bf-k-lbl,
  :global(.ph-subpage) .bf-k-lbl {
    max-width: 100%;
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  @media (max-width: 1280px) {
    .bf-k-top {
      flex-direction: column;
      align-items: flex-start;
      justify-content: flex-start;
      gap: 4px;
    }
    .bf-k-lbl {
      max-width: 100%;
      white-space: nowrap;
      overflow: hidden;
      text-overflow: ellipsis;
    }
  }
  @media (max-width: 640px) {
    .bf-kpi {
      padding: var(--space-3);
    }
    .bf-k-top {
      flex-direction: column;
      align-items: flex-start;
      justify-content: flex-start;
      gap: 4px;
    }
    .bf-k-lbl {
      max-width: 100%;
      white-space: nowrap;
      overflow: hidden;
      text-overflow: ellipsis;
    }
  }
</style>

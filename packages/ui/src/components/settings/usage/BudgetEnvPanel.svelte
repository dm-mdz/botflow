<script lang="ts">
  import './budget_env_panel.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import { getVendorDisplayName } from '../../../lib/vendor_connection';
  import { BrandLogo } from '../../common';
  import { formatUsageNumber } from './UsageBreakdownSection.svelte';
  import type {
    BudgetRow,
    BudgetScopeType,
    VendorBreakdown,
  } from './usage_wire';

  interface Props {
    byVendor: readonly VendorBreakdown[];
    budgets: readonly BudgetRow[];
    scopeType: BudgetScopeType;
    warnUsd: string;
    blockUsd: string;
    warnTokens: string;
    budgetEnabled: boolean;
    saving: boolean;
    feedback: string | null;
    onScopeChange: (scope: BudgetScopeType) => void;
    onSaveBudget: (ev: SubmitEvent) => void;
  }

  let {
    byVendor,
    budgets,
    scopeType = $bindable(),
    warnUsd = $bindable(),
    blockUsd = $bindable(),
    warnTokens = $bindable(),
    budgetEnabled = $bindable(),
    saving,
    feedback,
    onScopeChange,
    onSaveBudget,
  }: Props = $props();
</script>

<form class="bf-us-card" onsubmit={onSaveBudget} data-testid="budget-form">
  <div class="bf-us-sec-row">
    <h3 class="bf-us-sec-title">{t('预算阈值控制 ({count})', { count: budgets.length })}</h3>
    <select
      class="bf-us-in"
      bind:value={scopeType}
      onchange={() => onScopeChange(scopeType)}
      data-testid="budget-scope-select"
    >
      <option value="daily_global">{t('每日全局')}</option>
      <option value="proj">{t('当前项目')}</option>
    </select>
  </div>
  <div class="bf-us-b-fields">
    <div class="bf-us-b-inputs">
      <label class="bf-us-fld">
        <span>{t('预警费用 (USD)')}</span>
        <input
          type="number"
          step="0.01"
          min="0"
          class="bf-us-in"
          bind:value={warnUsd}
          data-testid="budget-warn-usd"
        />
      </label>
      <label class="bf-us-fld">
        <span>{t('熔断费用 (USD)')}</span>
        <input
          type="number"
          step="0.01"
          min="0"
          class="bf-us-in"
          bind:value={blockUsd}
          data-testid="budget-block-usd"
        />
      </label>
      <label class="bf-us-fld">
        <span>{t('预警 Tokens')}</span>
        <input type="number" min="0" class="bf-us-in" bind:value={warnTokens} />
      </label>
    </div>
    <div class="bf-us-b-actions">
      <label class="bf-us-chk">
        <input type="checkbox" bind:checked={budgetEnabled} />
        <span>{t('启用拦截')}</span>
      </label>
      <button type="submit" class="bf-us-save-btn" disabled={saving} data-testid="budget-save-btn">
        {saving ? t('保存中…') : t('保存预算')}
      </button>
    </div>
  </div>
  {#if feedback}
    <p class="bf-us-fb" role="status" data-testid="usage-feedback">{feedback}</p>
  {/if}
</form>

<div class="bf-us-card">
  <h3 class="bf-us-sec-title">{t('按厂商分布')}</h3>
  {#if byVendor.length === 0}
    <p class="bf-us-muted">{t('当前周期暂无用量记录。')}</p>
  {:else}
    <div class="bf-us-tbl-wrap">
      <table class="bf-us-tbl" data-testid="usage-vendor-table">
        <thead>
          <tr><th>{t('平台')}</th><th>{t('对话轮数')}</th><th>{t('新增输入 Token')}</th><th>{t('缓存读 Token')}</th><th>{t('输出 Token')}</th><th>{t('费用')}</th></tr>
        </thead>
        <tbody>
          {#each byVendor as row (row.vendor)}
            <tr>
              <td><span class="bf-us-vendor-cell"><BrandLogo brand={row.vendor} size={14} /><span>{getVendorDisplayName(row.vendor)}</span></span></td>
              <td>{row.turns}</td>
              <td>{formatUsageNumber(row.inputTokens)}</td>
              <td>{formatUsageNumber(row.cacheReadTokens)}</td>
              <td>{formatUsageNumber(row.outputTokens)}</td>
              <td>${row.costUsd.toFixed(4)}</td>
            </tr>
          {/each}
        </tbody>
      </table>
    </div>
  {/if}
</div>

<style>
  .bf-us-vendor-cell { display: inline-flex; align-items: center; gap: 6px; }
</style>

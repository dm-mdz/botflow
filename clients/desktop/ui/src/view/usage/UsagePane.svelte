<script lang="ts">
  import type { RpcMethodName } from '../../gen/rpc.gen';
  import { toIntId } from '../../lib/format';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { rpcClient } from '../../rpc/client';
  import { routerStore } from '../../stores/router.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import BudgetEnvPanel from './BudgetEnvPanel.svelte';
  import UsageBreakdownSection from './UsageBreakdownSection.svelte';
  import UsageVisualCharts from './UsageVisualCharts.svelte';
  import {
    buildBudgetProgress,
    computeCacheHitRate,
    computeEffectiveBilledTokens,
    computePeriodDelta,
    computePrevPeriodSinceMs,
  } from './usage-analytics';
  import {
    computeTotalTokens,
    computeUsageSinceMsForRange,
    filterTurnsByRange,
    formatCompactTokens,
    getLocalTzOffsetMin,
    normalizeBudgets,
    normalizeUsageQueryResponse,
    type BudgetRow,
    type BudgetScopeType,
    type NormalizedUsageQuery,
    type UsageDailyBucket,
    type UsageRangeKey,
  } from './usage-wire';

  type RpcCaller = <T = unknown>(
    method: RpcMethodName,
    params?: Record<string, unknown>,
  ) => Promise<T>;

  interface Props {
    projId?: number | string | null;
    paneVisible?: boolean;
    callRpc?: RpcCaller;
  }

  let { projId, paneVisible = true, callRpc }: Props = $props();

  const resolvedProjId = $derived(
    projId !== undefined ? projId : (routerStore.projId > 0 ? routerStore.projId : null),
  );

  const invokeRpc: RpcCaller = (method, params) =>
    callRpc ? callRpc(method, params) : rpcClient.call(method, params ?? {});

  let range = $state<UsageRangeKey>('7d');
  let usageData = $state<NormalizedUsageQuery>(normalizeUsageQueryResponse({}));
  let deltaDailyBuckets = $state<UsageDailyBucket[]>([]);
  let budgets = $state<BudgetRow[]>([]);
  let scopeType = $state<BudgetScopeType>('daily_global');
  let warnUsd = $state('5');
  let blockUsd = $state('20');
  let warnTokens = $state('500000');
  let budgetEnabled = $state(true);
  let saving = $state(false);
  let loading = $state(false);
  let usageError = $state<string | null>(null);
  let budgetError = $state<string | null>(null);
  let feedback = $state<string | null>(null);
  let usageReqSeq = 0;
  let budgetReqSeq = 0;
  let hasAuthoritativeUsage = false;
  let lastLoadedUsageProjId: number | null = null;
  let hasLoadedBudgets = false;

  const loadError = $derived(usageError ?? budgetError);
  const summary = $derived(usageData.summary);
  const byVendor = $derived(usageData.byVendor);
  const chartDailyBuckets = $derived(
    usageData.hasAuthoritativeDaily
      ? usageData.dailyBuckets
      : usageData.hasAuthoritativeSummary && summary.totalTurns === 0
        ? []
        : undefined,
  );
  const chartTurns = $derived(
    usageData.hasAuthoritativeSummary && summary.totalTurns === 0
      ? []
      : filterTurnsByRange(usageData.turns, range),
  );
  const totalTokens = $derived(computeTotalTokens(summary));
  const billedTokens = $derived(computeEffectiveBilledTokens(summary));
  const cacheHitPct = $derived(computeCacheHitRate(summary));
  const avgTokensPerTurn = $derived(
    summary.totalTurns > 0 ? Math.round(totalTokens / summary.totalTurns) : 0,
  );
  const avgCostPerTurn = $derived(
    summary.totalTurns > 0 ? summary.costUsd / summary.totalTurns : 0,
  );
  const periodDelta = $derived(
    computePeriodDelta(
      deltaDailyBuckets.length > 0 ? deltaDailyBuckets : usageData.dailyBuckets,
      range,
    ),
  );
  const todayIso = $derived.by(() => {
    const d = new Date();
    return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;
  });
  const todayStats = $derived.by(() => {
    const hit = usageData.dailyBuckets.find((b) => b.date === todayIso);
    if (hit) return { costUsd: hit.costUsd, totalTokens: computeTotalTokens(hit) };
    if (range === '1d') return { costUsd: summary.costUsd, totalTokens };
    return { costUsd: 0, totalTokens: 0 };
  });
  const budgetProgress = $derived(
    buildBudgetProgress(
      todayStats.costUsd,
      todayStats.totalTokens,
      budgets,
      scopeType,
      toIntId(resolvedProjId),
    ),
  );
  const deltaLabel = $derived(
    range === '1d'
      ? (isEn() ? 'vs yesterday' : '较昨日')
      : range === '7d'
        ? (isEn() ? 'vs prev 7d' : '较上7日')
        : (isEn() ? 'vs prev 30d' : '较上30日'),
  );

  const projectSubtitle = $derived.by(() => {
    const pid = toIntId(resolvedProjId);
    if (pid <= 0) return t('全部项目');
    const proj = workspaceStore.projects.find((p) => p.id === pid);
    return proj?.name ?? t('项目 #{id}', { id: pid });
  });

  function syncBudgetForm(list: readonly BudgetRow[], scope: BudgetScopeType): void {
    const pid = scope === 'proj' ? toIntId(resolvedProjId) : 0;
    const hit = list.find((b) => b.scope_type === scope && b.scope_id === pid);
    if (!hit) return;
    warnUsd = String(hit.warn_usd);
    blockUsd = String(hit.block_usd);
    warnTokens = String(hit.warn_tokens);
    budgetEnabled = hit.enabled;
  }

  async function fetchUsage(targetRange: UsageRangeKey, pid: number): Promise<void> {
    const reqSeq = ++usageReqSeq;
    loading = true;
    usageError = null;
    if (lastLoadedUsageProjId !== null && lastLoadedUsageProjId !== pid) {
      hasAuthoritativeUsage = false;
    }
    try {
      const params: Record<string, unknown> = {
        since_ms: computeUsageSinceMsForRange(targetRange),
        tz_offset_min: getLocalTzOffsetMin(),
      };
      if (pid > 0) params.proj_id = pid;
      const raw = await invokeRpc('acct.usage.query', params);
      if (reqSeq !== usageReqSeq) return;
      const parsed = normalizeUsageQueryResponse(raw);
      usageData =
        !parsed.hasAuthoritativeSummary &&
        !parsed.hasAuthoritativeDaily &&
        !parsed.hasAuthoritativeVendor
          ? normalizeUsageQueryResponse({ turns: filterTurnsByRange(parsed.turns, targetRange) })
          : parsed;
      hasAuthoritativeUsage = true;
      lastLoadedUsageProjId = pid;
      loading = false;
      const deltaParams: Record<string, unknown> = {
        since_ms: computePrevPeriodSinceMs(targetRange),
        tz_offset_min: getLocalTzOffsetMin(),
        limit: 1,
      };
      if (pid > 0) deltaParams.proj_id = pid;
      void invokeRpc('acct.usage.query', deltaParams)
        .then((deltaRaw) => {
          if (reqSeq !== usageReqSeq) return;
          deltaDailyBuckets = deltaRaw ? normalizeUsageQueryResponse(deltaRaw).dailyBuckets : [];
        })
        .catch(() => {
          if (reqSeq === usageReqSeq && !hasAuthoritativeUsage) deltaDailyBuckets = [];
        });
    } catch (err) {
      if (reqSeq !== usageReqSeq) return;
      // BF-702 Outage Fallback Integrity: preserve last-known-good authoritative snapshot on 4875 RPC failure;
      // only show empty/zero state when no prior authoritative snapshot exists yet.
      if (!hasAuthoritativeUsage) {
        usageData = normalizeUsageQueryResponse({});
        deltaDailyBuckets = [];
      }
      usageError = err instanceof Error ? err.message : t('用量记录加载失败');
      loading = false;
    }
  }

  async function fetchBudgets(pid: number, scope: BudgetScopeType): Promise<void> {
    const reqSeq = ++budgetReqSeq;
    budgetError = null;
    try {
      const raw = await invokeRpc('acct.budget.get', {
        scope_type: scope === 'proj' ? 'proj' : 'global',
        scope_id: scope === 'proj' ? pid : 0,
        period: 'daily',
      });
      if (reqSeq !== budgetReqSeq) return;
      budgets = normalizeBudgets(raw, scope);
      hasLoadedBudgets = true;
      syncBudgetForm(budgets, scope);
    } catch (err) {
      if (reqSeq !== budgetReqSeq) return;
      if (!hasLoadedBudgets) budgets = [];
      budgetError = err instanceof Error ? err.message : t('预算配置加载失败');
    }
  }

  async function refreshAll(): Promise<void> {
    const pid = toIntId(resolvedProjId);
    await Promise.all([fetchUsage(range, pid), fetchBudgets(pid, scopeType)]);
  }

  let lastUsageKey = '';
  let lastUsageAt = 0;
  let lastBudgetKey = '';
  let lastBudgetAt = 0;

  $effect(() => {
    const pid = toIntId(resolvedProjId);
    const curRange = range;
    if (!paneVisible) return;
    const key = `${pid}:${curRange}`;
    const now = Date.now();
    if (key === lastUsageKey && lastUsageAt > 0 && now - lastUsageAt < 5000) return;
    lastUsageKey = key;
    lastUsageAt = now;
    void fetchUsage(curRange, pid);
  });

  $effect(() => {
    const pid = toIntId(resolvedProjId);
    const curScope = scopeType;
    if (!paneVisible) return;
    const key = `${pid}:${curScope}`;
    const now = Date.now();
    if (key === lastBudgetKey && lastBudgetAt > 0 && now - lastBudgetAt < 5000) return;
    lastBudgetKey = key;
    lastBudgetAt = now;
    void fetchBudgets(pid, curScope);
  });

  async function handleSaveBudget(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (saving) return;
    const wUsd = Number.parseFloat(warnUsd);
    const bUsd = Number.parseFloat(blockUsd);
    const wTok = Number.parseInt(warnTokens, 10) || 0;
    if (!Number.isFinite(wUsd) || wUsd < 0 || !Number.isFinite(bUsd) || bUsd < 0) {
      feedback = t('请输入有效的非负 USD 阈值');
      return;
    }
    saving = true;
    feedback = null;
    try {
      await invokeRpc('acct.budget.set', {
        scope_type: scopeType === 'proj' ? 'proj' : 'global',
        scope_id: scopeType === 'proj' ? toIntId(resolvedProjId) : 0,
        period: 'daily',
        warn_usd: wUsd,
        block_usd: bUsd,
        warn_tokens: Math.max(0, wTok),
        enabled: budgetEnabled,
      });
      feedback = t('预算阈值已保存');
      await refreshAll();
    } catch (err) {
      feedback = err instanceof Error ? err.message : t('保存预算失败');
    } finally {
      saving = false;
    }
  }
</script>

<section class="bf-usage" aria-label={t('用量与预算')} data-testid="usage-pane">
  <header class="bf-us-head">
    <div>
      <h2 class="bf-us-title">{t('用量与预算')}</h2>
      <span class="bf-us-sub">{projectSubtitle}</span>
    </div>
    <div class="bf-us-bar">
      {#each [['1d', '今日'], ['7d', '近7天'], ['30d', '近30天']] as [key, label] (key)}
        <button
          type="button"
          class="bf-us-pill"
          class:is-active={range === key}
          onclick={() => (range = key as UsageRangeKey)}
          data-testid="usage-range-{key}"
        >
          {t(label)}
        </button>
      {/each}
      <button type="button" class="bf-us-pill" onclick={() => void refreshAll()}>{t('刷新')}</button>
    </div>
  </header>

  {#if loadError}
    <div class="bf-us-banner is-error" role="alert" data-testid="usage-load-error">
      <span data-testid="usage-rpc-error">{t('用量数据加载失败：{err}', { err: loadError })}</span>
      <button type="button" class="bf-us-pill" data-testid="usage-rpc-retry" onclick={() => void refreshAll()}>{t('重试')}</button>
    </div>
  {:else if !loading && summary.totalTurns === 0 && usageData.turns.length === 0}
    <div class="bf-us-banner" data-testid="usage-empty-state">
      <span>{t('当前时间范围内暂无用量记录')}</span>
    </div>
  {/if}

  <section class="bf-hero-grid" data-testid="usage-hero-grid">
    <div class="bf-hero-card" data-testid="usage-hero-card">
      <div class="bf-hero-top">
        <div class="bf-hero-lead">
          <div class="bf-hero-lbl">
            <UiIcon name="activity" size={14} />
            <span>{isEn() ? 'Total Tokens' : '总消耗 Token'}</span>
          </div>
          <div class="bf-hero-val-row">
            <span class="bf-hero-val" title="{totalTokens.toLocaleString()} tok" data-testid="usage-hero-total">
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
        <span title="{billedTokens.toLocaleString()} tok" data-testid="usage-hero-billed">
          {isEn() ? 'Billed:' : '有效计费：'}<strong>{formatCompactTokens(billedTokens)}</strong>
        </span>
        <span data-testid="usage-kpi-turns" data-exact-value={summary.totalTurns.toLocaleString()}>
          {isEn() ? 'Turns:' : '对话轮数：'}<strong>{summary.totalTurns.toLocaleString()}</strong>
        </span>
        <span title="{summary.cacheReadTokens.toLocaleString()} tok" data-testid="usage-hero-cache-saved">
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
          <div
            class="bf-hero-b-fill is-{budgetProgress.tone}"
            style:width="{Math.min(100, budgetProgress.ratioPct)}%"
          ></div>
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

  <div class="bf-kpi-grid" data-testid="usage-kpi-strip">
    <div class="bf-kpi" data-testid="usage-kpi-input" data-exact-value={summary.inputTokens.toLocaleString()}>
      <div class="bf-k-top">
        <UiIcon name="arrow-up-right" size={14} /><span>{t('新增输入 Token')}</span>
      </div>
      <div class="bf-k-val" title={summary.inputTokens.toLocaleString()}>{formatCompactTokens(summary.inputTokens)}</div>
      <div class="bf-k-exact">{summary.inputTokens.toLocaleString()}</div>
    </div>
    <div class="bf-kpi" data-testid="usage-kpi-cache-read" data-exact-value={summary.cacheReadTokens.toLocaleString()}>
      <div class="bf-k-top">
        <UiIcon name="database" size={14} /><span>{t('缓存读取 Token')}</span>
      </div>
      <div class="bf-k-val" title={summary.cacheReadTokens.toLocaleString()}>{formatCompactTokens(summary.cacheReadTokens)}</div>
      <div class="bf-k-exact">{summary.cacheReadTokens.toLocaleString()}</div>
    </div>
    <div class="bf-kpi" data-testid="usage-kpi-output" data-exact-value={summary.outputTokens.toLocaleString()}>
      <div class="bf-k-top">
        <UiIcon name="arrow-down-left" size={14} /><span>{t('输出 Token')}</span>
      </div>
      <div class="bf-k-val" title={summary.outputTokens.toLocaleString()}>{formatCompactTokens(summary.outputTokens)}</div>
      <div class="bf-k-exact">{summary.outputTokens.toLocaleString()}</div>
    </div>
    <div class="bf-kpi" data-testid="usage-kpi-avg-per-turn" data-exact-value={avgTokensPerTurn.toLocaleString()}>
      <div class="bf-k-top">
        <UiIcon name="bar-chart" size={14} /><span>{isEn() ? 'Avg / Turn' : '平均单轮消耗'}</span>
      </div>
      <div class="bf-k-val" title={avgTokensPerTurn.toLocaleString()}>{formatCompactTokens(avgTokensPerTurn)}</div>
      <div class="bf-k-exact">
        {isEn() ? `~$${avgCostPerTurn.toFixed(4)} / turn` : `约 $${avgCostPerTurn.toFixed(4)} / 轮`}
      </div>
    </div>
  </div>

  <UsageVisualCharts
    {range}
    dailyBuckets={chartDailyBuckets}
    turns={chartTurns}
    {byVendor}
    showVendorShare={false}
  />

  <UsageBreakdownSection
    {byVendor}
    turns={chartTurns}
    dailyBuckets={usageData.dailyBuckets}
    totalTurns={summary.totalTurns}
  />

  <BudgetEnvPanel
    {byVendor}
    {budgets}
    bind:scopeType
    bind:warnUsd
    bind:blockUsd
    bind:warnTokens
    bind:budgetEnabled
    {saving}
    {feedback}
    onScopeChange={(s) => syncBudgetForm(budgets, s)}
    onSaveBudget={(ev) => void handleSaveBudget(ev)}
  />
</section>

<style>
  .bf-usage {
    flex: 1;
    min-width: 0;
    overflow-y: auto;
    padding: var(--space-5) var(--space-6);
    display: flex;
    flex-direction: column;
    gap: var(--space-4);
  }
  .bf-us-head,
  .bf-us-bar {
    display: flex;
    align-items: center;
    gap: var(--space-2);
    flex-wrap: wrap;
  }
  .bf-us-head {
    justify-content: space-between;
  }
  .bf-us-title {
    margin: 0;
    font-size: 0.96rem;
    font-weight: 600;
  }
  .bf-us-sub {
    font-size: 0.78rem;
    color: var(--color-text-muted);
  }
  .bf-us-pill {
    padding: 5px 12px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card);
    color: var(--color-text-secondary);
    font-size: 0.8rem;
    white-space: nowrap;
    cursor: pointer;
  }
  .bf-us-pill.is-active {
    background: var(--color-surface-active);
    color: var(--color-text-primary);
    border-color: var(--color-accent);
  }
  .bf-us-banner {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: var(--space-3);
    padding: 9px 12px;
    border-radius: var(--radius-md);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card);
    color: var(--color-text-secondary);
    font-size: 0.8rem;
  }
  .bf-us-banner.is-error {
    border-color: var(--color-danger);
    background: var(--color-danger-subtle);
    color: var(--color-danger);
  }
  .bf-hero-grid {
    display: grid;
    grid-template-columns: minmax(0, 1.35fr) minmax(0, 1fr);
    gap: var(--space-3);
  }
  @media (max-width: 820px) {
    .bf-hero-grid { grid-template-columns: 1fr; }
  }
  .bf-hero-card {
    display: flex;
    flex-direction: column;
    justify-content: space-between;
    gap: var(--space-3);
    padding: var(--space-4) var(--space-5);
    border-radius: var(--radius-md);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
    min-width: 0;
  }
  .bf-hero-top { display: flex; align-items: flex-start; justify-content: space-between; gap: var(--space-3); flex-wrap: wrap; }
  .bf-hero-lead { display: flex; flex-direction: column; gap: 6px; min-width: 0; }
  .bf-hero-lbl { display: inline-flex; align-items: center; gap: 6px; font-size: 0.76rem; color: var(--color-text-muted); font-weight: 500; }
  .bf-hero-val-row { display: flex; align-items: baseline; gap: 10px; flex-wrap: wrap; }
  .bf-hero-val { font-size: 1.95rem; font-weight: 700; font-family: var(--font-mono); line-height: 1.05; }
  .bf-hero-delta { padding: 2px 8px; border-radius: var(--radius-pill); background: var(--color-surface-elevated); font-family: var(--font-mono); font-size: 0.7rem; font-weight: 600; }
  .bf-hero-delta.is-down { background: var(--color-success-subtle); color: var(--color-success); }
  .bf-hero-delta.is-up { background: var(--color-warning-subtle); color: var(--color-warning); }
  .bf-cache-pill { display: inline-flex; align-items: center; padding: 2px 8px; border-radius: var(--radius-pill); background: var(--color-success-subtle); color: var(--color-success); font-family: var(--font-mono); font-size: 0.72rem; font-weight: 600; white-space: nowrap; }
  .bf-hero-submetrics { display: flex; align-items: center; gap: 16px; flex-wrap: wrap; font-size: 0.75rem; color: var(--color-text-secondary); padding-top: 8px; border-top: 1px solid var(--color-border-subtle); }
  .bf-hero-submetrics strong { font-family: var(--font-mono); color: var(--color-text-primary); font-weight: 600; }
  .bf-hero-budget-card { gap: 10px; }
  .bf-hero-b-head { display: flex; align-items: baseline; justify-content: space-between; gap: 8px; flex-wrap: wrap; }
  .bf-cost-big { font-family: var(--font-mono); font-size: 1.5rem; font-weight: 700; color: var(--color-text-primary); }
  .bf-hero-b-num { font-family: var(--font-mono); font-size: 0.74rem; color: var(--color-text-secondary); }
  .bf-hero-b-off { color: var(--color-text-muted); font-size: 0.72rem; }
  .bf-hero-b-err { color: var(--color-danger); font-size: 0.72rem; }
  .bf-hero-b-track { height: 8px; border-radius: var(--radius-pill); background: var(--color-surface-elevated); overflow: hidden; }
  .bf-hero-b-track.is-disabled { opacity: 0.45; }
  .bf-hero-b-fill { height: 100%; border-radius: var(--radius-pill); background: var(--color-accent); transition: width 0.25s ease; }
  .bf-hero-b-fill.is-warn { background: var(--color-warning); }
  .bf-hero-b-fill.is-block { background: var(--color-danger); }
  .bf-hero-b-sub { font-family: var(--font-mono); font-size: 0.72rem; color: var(--color-text-muted); }
  .bf-kpi-grid {
    display: grid;
    grid-template-columns: repeat(4, minmax(0, 1fr));
    gap: var(--space-3);
  }
  @media (max-width: 720px) {
    .bf-kpi-grid { grid-template-columns: repeat(2, minmax(0, 1fr)); }
  }
  .bf-kpi {
    min-width: 0;
    padding: 12px 14px;
    border-radius: var(--radius-md);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
  }
  .bf-k-top {
    display: flex;
    align-items: center;
    gap: 6px;
    font-size: 0.74rem;
    color: var(--color-text-muted);
    margin-bottom: 6px;
  }
  .bf-k-val {
    font-size: 1.2rem;
    font-weight: 700;
    font-family: var(--font-mono);
  }
  .bf-k-exact {
    margin-top: 2px;
    font-size: 0.7rem;
    font-family: var(--font-mono);
    color: var(--color-text-muted);
  }
</style>

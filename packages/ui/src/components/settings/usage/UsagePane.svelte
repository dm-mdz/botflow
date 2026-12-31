<script lang="ts">
  import './usage_pane.css';
  import type { RpcMethodName } from '@botflow/core/protocol';
  import { toIntId } from '../../../lib/format';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { callSettingsRpc } from '../../../bindings/actions/settings_rpc_actions';
  import { routerStore } from '../../../bindings/router.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import BudgetEnvPanel from './BudgetEnvPanel.svelte';
  import UsageBreakdownSection from './UsageBreakdownSection.svelte';
  import UsageHeroSummary from './UsageHeroSummary.svelte';
  import UsageVisualCharts from './UsageVisualCharts.svelte';
  import {
    buildBudgetProgress,
    computePeriodDelta,
    computePrevPeriodSinceMs,
    computeTotalTokens,
    computeUsageSinceMsForRange,
    filterTurnsByRange,
    getLocalTzOffsetMin,
    normalizeBudgets,
    normalizeUsageQueryResponse,
    type BudgetRow,
    type BudgetScopeType,
    type NormalizedUsageQuery,
    type UsageDailyBucket,
    type UsageRangeKey,
  } from './usage_wire';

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
    callRpc ? callRpc(method, params) : callSettingsRpc(method, params ?? {});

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
  const chartHourlyBuckets = $derived(
    usageData.hasAuthoritativeHourly ? usageData.hourlyBuckets : undefined,
  );
  const totalTokens = $derived(summary.totalTokens);
  const billedTokens = $derived(summary.effectiveBilledTokens);
  const cacheHitPct = $derived(summary.cacheHitPct);
  const avgTokensPerTurn = $derived(summary.totalTurns > 0 ? Math.round(totalTokens / summary.totalTurns) : 0);
  const avgCostPerTurn = $derived(summary.totalTurns > 0 ? summary.costUsd / summary.totalTurns : 0);
  const periodDelta = $derived(
    computePeriodDelta(deltaDailyBuckets.length > 0 ? deltaDailyBuckets : usageData.dailyBuckets, range),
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
    buildBudgetProgress(todayStats.costUsd, todayStats.totalTokens, budgets, scopeType, toIntId(resolvedProjId)),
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
    if (lastLoadedUsageProjId !== null && lastLoadedUsageProjId !== pid) hasAuthoritativeUsage = false;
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
        !parsed.hasAuthoritativeSummary && !parsed.hasAuthoritativeDaily && !parsed.hasAuthoritativeVendor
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
        <button type="button" class="bf-us-pill" class:is-active={range === key} onclick={() => (range = key as UsageRangeKey)} data-testid="usage-range-{key}">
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

  <UsageHeroSummary
    {summary}
    {totalTokens}
    {billedTokens}
    {cacheHitPct}
    {avgTokensPerTurn}
    {avgCostPerTurn}
    {periodDelta}
    {deltaLabel}
    {budgetProgress}
    {budgetError}
    {scopeType}
  />

  <UsageVisualCharts
    {range}
    dailyBuckets={chartDailyBuckets}
    hourlyBuckets={chartHourlyBuckets}
    turns={chartTurns}
    {byVendor}
    showVendorShare={false}
  />

  <UsageBreakdownSection
    {byVendor}
    byModel={usageData.byModel}
    byProject={usageData.byProject}
    byBot={usageData.byBot}
    hasAuthoritativeDims={usageData.hasAuthoritativeModel || usageData.hasAuthoritativeProject || usageData.hasAuthoritativeBot}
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

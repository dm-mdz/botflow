<script module lang="ts">
  import type { VendorId } from '../../gen/vendors.gen';
  import { buildLiveVendorCatalogForDevice, catalogStore } from '../../stores/catalog.svelte';

  export function readModelVisibility(vendorId: VendorId, baseId: string): boolean {
    return catalogStore.isModelVisible(vendorId, baseId);
  }

  export function writeModelVisibility(vendorId: VendorId, baseId: string, visible: boolean): void {
    void catalogStore.setModelVisible(vendorId, baseId, visible).catch(() => undefined);
  }
</script>

<script lang="ts">
  import './bot-model-table.css';
  import './settings-shared.css';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { formatModelDisplayLabel, formatPermModeLabel, prettifyModelIdFallback } from '../../lib/model-display';
  import { aggregateBaseModels, findBaseModelForId, resolveModelIdForTier, stripModelTierSuffix } from '../../lib/model-tiers';
  import { getVendorShortName, isVendorActiveForSelection } from '../../lib/vendor-connection';
  import { acctUsageStore } from '../../stores/acct_usage.svelte';
  import { clusterStore, formatDeviceLabel, type ClusterNode } from '../../stores/cluster.svelte';
  import type { BotItem } from '../../stores/workspace.svelte';
  import {
    formatReasoningTierLabel,
    normalizeModelTierSelection,
    resolveModelTierOptions,
    type CodexServiceTier,
    type ComposerVendorCapability,
  } from '../chat/composer-selection';
  import UiIcon from '../common/UiIcon.svelte';
  import * as beh from './bot-exec-helpers';
  import BotModelBatchDrawer from './BotModelBatchDrawer.svelte';
  import BotModelToolbar from './BotModelToolbar.svelte';
  import { readFileAsText } from './storage-import-helpers';

  interface Props {
    projId?: number | null;
    onModelVisibilityChange?: (vendorId: VendorId, baseId: string, visible: boolean) => void;
  }

  let { projId = null, onModelVisibilityChange }: Props = $props();
  let batchVendor = $state<VendorId | ''>('');
  let batchModel = $state('');
  let batchTier = $state('medium');
  let batchServiceTier = $state<CodexServiceTier>('');
  let batchPermMode = $state('');
  let batchScopeProjId = $state('all');
  let batchExecDeviceId = $state('');
  let switchingBotIds = $state<Record<number, boolean>>({});
  let batchOpen = $state(false);
  let visVendor = $state<VendorId>('agy');
  let feedback = $state<string | null>(null);
  let errorMsg = $state<string | null>(null);
  let clusterRefreshAttempted = false;

  $effect(() => {
    if (!clusterRefreshAttempted && clusterStore.nodes.length <= 1) {
      clusterRefreshAttempted = true;
      const prevNodes = clusterStore.nodes;
      void clusterStore.refreshCluster().then(() => {
        if (prevNodes.length > 0 && clusterStore.nodes.length === 0) clusterStore.nodes = prevNodes;
      }).catch(() => undefined);
    }
  });

  const harnessNodes = $derived(clusterStore.getComputeNodes());
  const modelsRefreshing = $derived(Boolean(catalogStore.refreshingKey));
  const allVendors = $derived(buildLiveVendorCatalogForDevice(batchExecDeviceId || undefined));
  const connCtx = $derived({
    harnessDiag: catalogStore.harnessDiag,
    providers: acctUsageStore.providers,
    quotaByProvider: acctUsageStore.quotaByProvider,
  });
  const activeVendors = $derived.by(() => {
    const filtered = allVendors.filter((v) => isVendorActiveForSelection(v.id, connCtx));
    return filtered.length > 0 ? filtered : allVendors;
  });
  const resolvedVisVendor = $derived<VendorId>(
    activeVendors.some((v) => v.id === visVendor) ? visVendor : (activeVendors[0]?.id ?? 'agy'),
  );

  function devLabel(id: string, node?: ClusterNode): string {
    const raw = formatDeviceLabel(id, node);
    return raw === '本机电脑' || raw === '当前连接电脑' ? t(raw) : raw;
  }

  function vendorOptionsFor(currentVendorId: VendorId | ''): ComposerVendorCapability[] {
    if (!currentVendorId || activeVendors.some((v) => v.id === currentVendorId)) return activeVendors;
    const floor = allVendors.find((v) => v.id === currentVendorId);
    return floor ? [floor, ...activeVendors] : activeVendors;
  }

  function getVendorMeta(vendorId: string, execDeviceId?: string): ComposerVendorCapability | undefined {
    const list = execDeviceId ? buildLiveVendorCatalogForDevice(execDeviceId) : allVendors;
    return list.find((v) => v.id === vendorId);
  }

  function baseModelsFor(vendorId: VendorId, currentModel: string, meta?: ComposerVendorCapability) {
    return aggregateBaseModels({
      vendorId,
      models: beh.buildModelOptions(currentModel, meta),
      modelLabels: meta?.modelLabels,
      vendorTiers: meta?.reasoningTiers,
      defaultTier: meta?.defaultTier,
    });
  }

  const batchVendorMeta = $derived(batchVendor ? (getVendorMeta(batchVendor) ?? activeVendors[0]) : undefined);
  const batchBaseModels = $derived(batchVendor ? baseModelsFor(batchVendor, batchModel, batchVendorMeta) : []);
  const batchCurrentBase = $derived(batchVendor ? findBaseModelForId(batchBaseModels, batchModel) : null);
  const batchResolvedTier = $derived(
    batchVendor
      ? resolveModelTierOptions({ vendor: batchVendor, model: batchModel, tier: batchTier, meta: batchVendorMeta })
      : { tiers: ['medium'], effectiveTier: 'medium', embeddedTier: false },
  );
  const batchPermModes = $derived(beh.getVendorPermModes(batchVendor || (activeVendors[0]?.id ?? 'agy')));
  const buckets = $derived(beh.groupBotsByProject(projId));
  const allBots = $derived(buckets.flatMap((b) => b.bots));
  const allProjectBuckets = $derived(beh.groupBotsByProject(null));
  const allScopeBots = $derived(allProjectBuckets.flatMap((b) => b.bots));
  const effectiveBatchScopeId = $derived(
    batchScopeProjId === 'all' || allProjectBuckets.some((b) => String(b.projId) === batchScopeProjId)
      ? batchScopeProjId
      : 'all',
  );
  const batchTargetBots = $derived(
    effectiveBatchScopeId === 'all'
      ? allScopeBots
      : (allProjectBuckets.find((b) => String(b.projId) === effectiveBatchScopeId)?.bots ?? []),
  );
  const batchProjectScopes = $derived(
    allProjectBuckets.map((b) => ({ id: b.projId, name: b.projName, count: b.bots.length })),
  );
  const batchExecDevices = $derived(
    harnessNodes.map((n) => ({ deviceId: n.deviceId, label: devLabel(n.deviceId, n), online: n.online })),
  );

  $effect(() => {
    if (batchScopeProjId !== 'all' && !allProjectBuckets.some((b) => String(b.projId) === batchScopeProjId)) {
      batchScopeProjId = 'all';
    }
  });

  const visVendorMeta = $derived(getVendorMeta(resolvedVisVendor));
  const visBaseModels = $derived(baseModelsFor(resolvedVisVendor, '', visVendorMeta));
  const visVisibleCount = $derived(
    visBaseModels.filter((g) => catalogStore.isModelVisible(resolvedVisVendor, g.baseId)).length,
  );

  async function handleToggleModelVis(vendorId: VendorId, baseId: string, nextVisible: boolean): Promise<void> {
    errorMsg = null;
    try {
      await catalogStore.setModelVisible(vendorId, baseId, nextVisible);
      onModelVisibilityChange?.(vendorId, baseId, nextVisible);
    } catch (err) { errorMsg = err instanceof Error ? err.message : t('更新模型可见性失败'); }
  }

  async function handleShowAllModels(vendorId: VendorId): Promise<void> {
    errorMsg = null;
    const prefix = `${vendorId}:`;
    try {
      await catalogStore.setHiddenModelKeys(catalogStore.hiddenModelKeys.filter((k) => !k.startsWith(prefix)));
      for (const g of visBaseModels) onModelVisibilityChange?.(vendorId, g.baseId, true);
    } catch (err) { errorMsg = err instanceof Error ? err.message : t('恢复显示模型失败'); }
  }

  function handleBatchVendorChange(nextVendor: VendorId | ''): void {
    [batchVendor, batchPermMode] = [nextVendor, ''];
    if (!nextVendor) { [batchModel, batchTier, batchServiceTier] = ['', 'medium', '']; return; }
    if (nextVendor !== 'codex') batchServiceTier = '';
    const meta = getVendorMeta(nextVendor);
    if (meta) {
      const norm = normalizeModelTierSelection({ vendor: nextVendor, model: meta.defaultModel, tier: meta.defaultTier, changed: 'vendor', meta });
      [batchModel, batchTier] = [norm.model, norm.tier];
    }
  }

  function handleBatchBaseModelChange(nextBaseId: string): void {
    const group = batchBaseModels.find((g) => g.baseId === nextBaseId);
    const resolved = resolveModelIdForTier(group ?? null, batchTier, group?.defaultModelId ?? nextBaseId);
    batchModel = resolved.modelId;
    batchTier = resolved.tier || batchTier;
  }

  function handleBatchTierChange(nextTier: string): void {
    const resolved = resolveModelIdForTier(batchCurrentBase, nextTier, batchModel);
    batchModel = resolved.modelId;
    batchTier = resolved.tier;
  }

  async function handleUpdateBot(
    bot: BotItem,
    patch: Partial<{ vendor: VendorId; model: string; tier: string; serviceTier: CodexServiceTier }>,
    revertEl?: HTMLSelectElement,
    prevVal?: string,
  ): Promise<boolean> {
    [feedback, errorMsg] = [null, null];
    const cur = beh.resolveBotModel(bot);
    const nextVendor = patch.vendor ?? cur.vendor;
    const meta = getVendorMeta(nextVendor, bot.execDeviceId);
    const changed = patch.vendor ? 'vendor' : patch.model !== undefined ? 'model' : patch.tier !== undefined ? 'tier' : undefined;
    const rawModel = patch.model ?? (patch.vendor ? (meta?.defaultModel ?? cur.model) : cur.model);
    const rawTier = patch.tier ?? (patch.vendor ? (meta?.defaultTier ?? cur.tier) : cur.tier);
    const norm = normalizeModelTierSelection({ vendor: nextVendor, model: rawModel, tier: rawTier, changed, meta });
    const nextServiceTier: CodexServiceTier = nextVendor === 'codex' ? (patch.serviceTier ?? cur.serviceTier ?? '') : '';
    try {
      await beh.applyBotModelUpdate(bot, { vendor: nextVendor, model: norm.model, tier: norm.tier, serviceTier: nextServiceTier }, changed);
      feedback = t('已更新 {name} 模型为 {model}', {
        name: bot.name,
        model: stripModelTierSuffix(formatModelDisplayLabel(norm.model, meta?.modelLabels)),
      });
      return true;
    } catch (err) {
      if (revertEl && prevVal !== undefined) revertEl.value = prevVal;
      errorMsg = err instanceof Error ? err.message : t('更新 {name} 模型配置失败', { name: bot.name });
      return false;
    }
  }

  async function handleUpdateBotPerm(bot: BotItem, nextPerm: string): Promise<void> {
    [feedback, errorMsg] = [null, null];
    try {
      await beh.applyBotPermUpdate(bot, nextPerm);
      const rawName = beh.getVendorPermModes(bot.vendor).find((m) => m.id === nextPerm)?.name ?? nextPerm;
      feedback = t('已更新「{name}」执行权限：{label}', { name: bot.name, label: formatPermModeLabel(rawName, nextPerm) });
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : t('更新「{name}」执行权限失败', { name: bot.name });
    }
  }

  async function handleUpdateBotExecDevice(
    bot: BotItem, targetDeviceId: string, revertEl?: HTMLSelectElement, prevVal?: string,
  ): Promise<void> {
    [feedback, errorMsg] = [null, null];
    if (!targetDeviceId || targetDeviceId === prevVal || switchingBotIds[bot.id]) return;
    switchingBotIds = { ...switchingBotIds, [bot.id]: true };
    try {
      const res = await beh.applyBotExecDeviceSwitch(bot, beh.resolveBotModel(bot).vendor, targetDeviceId);
      if (!res.ok) {
        if (revertEl && prevVal !== undefined) revertEl.value = prevVal;
        errorMsg = res.error ?? t('不可执行');
      } else if (res.state === 'pending') {
        if (revertEl && prevVal !== undefined) revertEl.value = prevVal;
        feedback = res.crossOs
          ? t('待当前轮次结束后切换至 {device}，跨平台切机请核对项目工作目录', { device: res.targetName })
          : t('待当前轮次结束后切换至 {device}', { device: res.targetName });
      } else {
        void catalogStore.refreshCatalog(false, targetDeviceId).catch(() => undefined);
        feedback = res.crossOs
          ? t('已切换至 {device}，跨平台切机请核对项目工作目录', { device: res.targetName })
          : t('已切换至 {device}', { device: res.targetName });
      }
    } finally {
      const { [bot.id]: _drop, ...rest } = switchingBotIds;
      switchingBotIds = rest;
    }
  }

  async function handleBatchApply(): Promise<void> {
    if (batchTargetBots.length === 0) return void (feedback = t('当前没有可批量设置的 Bot'));
    if (!batchVendor && !batchPermMode && !batchExecDeviceId) return void (errorMsg = t('请至少选择一项要批量修改的配置'));
    [feedback, errorMsg] = [null, null];
    try {
      if (batchVendor) {
        await beh.batchApplyBotModels(batchTargetBots, { vendor: batchVendor, model: batchModel, tier: batchTier, serviceTier: batchVendor === 'codex' ? batchServiceTier : '' });
      }
      if (batchPermMode) await Promise.allSettled(batchTargetBots.map((bot) => beh.applyBotPermUpdate(bot, batchPermMode)));
      const devRes = batchExecDeviceId
        ? await beh.batchApplyBotExecDevices(batchTargetBots.map((bot) => ({ bot, effectiveVendor: batchVendor || beh.resolveBotModel(bot).vendor })), batchExecDeviceId)
        : null;
      batchOpen = false;
      if (devRes) {
        const targetName = devLabel(batchExecDeviceId, harnessNodes.find((n) => n.deviceId === batchExecDeviceId));
        if (devRes.pending > 0 || devRes.failed > 0) {
          const baseMsg = t('批量切机完成：已切换 {ok}、待空闲切换 {pending}、失败 {fail}', { ok: devRes.switched, pending: devRes.pending, fail: devRes.failed });
          feedback =
            devRes.pending > 0 && devRes.crossOs
              ? `${baseMsg}（${t('待当前轮次结束后切换至 {device}，跨平台切机请核对项目工作目录', { device: targetName })}）`
              : baseMsg;
          if (devRes.firstError) errorMsg = devRes.firstError;
        } else {
          feedback = devRes.crossOs
            ? t('已切换至 {device}，跨平台切机请核对项目工作目录', { device: targetName })
            : t('已为 {count} 个 Bot 切换至 {device}', { count: devRes.switched + devRes.skipped, device: targetName });
        }
      } else {
        const lbl = batchVendor ? stripModelTierSuffix(formatModelDisplayLabel(batchModel, batchVendorMeta?.modelLabels)) : batchPermMode;
        feedback = t('已为 {count} 个 Bot 批量应用 {model}', { count: batchTargetBots.length, model: lbl });
      }
    } catch (err) { errorMsg = err instanceof Error ? err.message : t('批量更新模型失败'); }
  }

  async function handleImportJson(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const file = input.files?.[0];
    input.value = '';
    if (!file) return;
    [feedback, errorMsg] = [null, null];
    try {
      const { total, applied } = await beh.importBotModelsFromJson(await readFileAsText(file));
      feedback =
        total === 0
          ? t('JSON 中未解析到有效的 Bot 模型映射条目')
          : t('已从 {file} 导入 {total} 条记录，匹配更新 {applied} 个 Bot', { file: file.name, total, applied });
    } catch (err) {
      errorMsg = err instanceof Error ? t('导入失败：{msg}', { msg: err.message }) : t('JSON 模型导入失败');
    }
  }

  function handleDownloadTemplate(): void {
    beh.triggerJsonDownload('botflow-bot-models-template.json', beh.buildModelTemplateJson(allBots));
    feedback = t('已生成 Bot 模型导入模板（botflow-bot-models-template.json）');
  }
</script>

<div class="bf-st-col" data-testid="bot-model-subtab">
  <BotModelToolbar
    {batchOpen}
    onToggleBatch={() => (batchOpen = !batchOpen)}
    onImportFile={(ev) => void handleImportJson(ev)}
    onDownloadTemplate={handleDownloadTemplate}
  />

  {#if batchOpen}
    <BotModelBatchDrawer
      {batchVendor} vendorOptions={vendorOptionsFor(batchVendor)} baseModels={batchBaseModels}
      currentBaseId={batchCurrentBase?.baseId ?? batchModel}
      tierChoices={batchCurrentBase?.tiers.length ? batchCurrentBase.tiers : batchResolvedTier.tiers}
      effectiveTier={batchResolvedTier.effectiveTier} serviceTier={batchServiceTier}
      permMode={batchPermMode} permModes={batchPermModes} botCount={batchTargetBots.length}
      totalBotCount={allScopeBots.length} projectScopes={batchProjectScopes} batchScopeProjId={effectiveBatchScopeId}
      execDeviceId={batchExecDeviceId} execDevices={batchExecDevices}
      onScopeChange={(s) => (batchScopeProjId = s)}
      onExecDeviceChange={(d) => {
        batchExecDeviceId = d;
        if (d && !catalogStore.getDeviceBucket(d)) void catalogStore.refreshCatalog(false, d).catch(() => undefined);
      }}
      onVendorChange={handleBatchVendorChange} onBaseModelChange={handleBatchBaseModelChange}
      onTierChange={handleBatchTierChange} onServiceTierChange={(st) => (batchServiceTier = st)}
      onPermModeChange={(pm) => (batchPermMode = pm)} onApply={() => void handleBatchApply()}
    />
  {/if}

  {#if errorMsg}<p class="bf-st-err" role="alert" data-testid="bot-model-error">{errorMsg}</p>{/if}
  {#if feedback}<p class="bf-st-fb" role="status">{feedback}</p>{/if}

  {#if buckets.length === 0 || allBots.length === 0}
    <div class="bf-st-empty">{t('当前工作区暂无 Bot，请在项目内新建 Bot 后配置模型与权限。')}</div>
  {:else}
    {#each buckets as bucket (bucket.projId)}
      <details class="bf-bm-proj" open>
        <summary class="bf-bm-proj-head">
          <span class="bf-bm-proj-title">
            <span class="bf-bm-caret"><UiIcon name="chevron-down" size={14} /></span>
            <strong>{bucket.projName}</strong>
          </span>
          <span class="bf-st-sub">{t('{count} 个 Bot', { count: bucket.bots.length })}</span>
        </summary>
        <div class="bf-bm-grid bf-bm-head" role="row">
          <div>{t('Bot')}</div>
          <div>{t('平台与模型')}</div>
          <div>{t('思考深度')}</div>
          <div>{t('执行权限')}</div>
          <div>{t('工作设备')}</div>
        </div>
        <ul class="bf-bm-list">
          {#each bucket.bots as bot (bot.id)}
            {@const cur = beh.resolveBotModel(bot)}
            {@const meta = getVendorMeta(cur.vendor)}
            {@const baseModels = baseModelsFor(cur.vendor, cur.model, meta)}
            {@const curBase = findBaseModelForId(baseModels, cur.model)}
            {@const selectedModelVal = curBase?.baseId ?? (cur.model || baseModels[0]?.baseId || '')}
            {@const fallbackModelLabel = cur.model
              ? prettifyModelIdFallback(stripModelTierSuffix(formatModelDisplayLabel(cur.model, meta?.modelLabels)))
              : t('默认模型')}
            {@const resolvedTier = resolveModelTierOptions({ vendor: cur.vendor, model: cur.model, tier: cur.tier, meta })}
            {@const tierChoices = curBase?.tiers.length ? curBase.tiers : resolvedTier.tiers}
            {@const permModes = beh.getVendorPermModes(cur.vendor)}
            {@const curPerm = beh.resolveBotEffectivePermMode(bot)}
            {@const groupName = beh.resolveBotGroupLabel(bot)}
            {@const curDevId = beh.resolveBotExecDeviceId(bot, harnessNodes)}
            {@const curDevNode = clusterStore.nodes.find((n) => n.deviceId === curDevId)}
            {@const curInHarness = harnessNodes.some((n) => n.deviceId === curDevId)}
            <li class="bf-bm-grid bf-bm-row" data-testid="bot-model-row-{bot.id}">
              <div class="bf-bm-cell bf-bm-bot-cell">
                <span class="bf-bm-bot-name" title={bot.name}>{bot.name}</span>
                <span class="bf-bm-bot-role" title={groupName}>{groupName}</span>
              </div>
              <div class="bf-bm-cell bf-bm-model-combo">
                <select class="bf-bm-cell-sel bf-bm-vendor-sel" aria-label={t('{name} 平台', { name: bot.name })} title={getVendorShortName(cur.vendor)} data-testid="bot-model-vendor-{bot.id}" value={cur.vendor} onchange={(ev) => void handleUpdateBot(bot, { vendor: (ev.currentTarget as HTMLSelectElement).value as VendorId })}>
                  {#each vendorOptionsFor(cur.vendor) as v (v.id)}<option value={v.id}>{getVendorShortName(v.id)}</option>{/each}
                </select>
                <select class="bf-bm-cell-sel bf-bm-model-sel" aria-label={t('{name} 模型', { name: bot.name })} title={curBase?.label ?? fallbackModelLabel} data-testid="bot-model-name-{bot.id}" value={selectedModelVal} onchange={(ev) => { const val = (ev.currentTarget as HTMLSelectElement).value; const nextBase = baseModels.find((g) => g.baseId === val); const next = resolveModelIdForTier(nextBase ?? null, resolvedTier.effectiveTier, nextBase?.defaultModelId ?? val); void handleUpdateBot(bot, { model: next.modelId, tier: next.tier }); }}>
                  {#if baseModels.length === 0}<option value={cur.model || ''}>{fallbackModelLabel}</option>
                  {:else}
                    {#if cur.model && !curBase}<option value={cur.model}>{fallbackModelLabel}</option>{/if}
                    {#each baseModels as g (g.baseId)}<option value={g.baseId}>{g.label}</option>{/each}
                  {/if}
                </select>
                {#if cur.vendor === 'codex'}
                  <select class="bf-bm-cell-sel bf-bm-stier-sel" aria-label={t('{name} Codex 服务档位', { name: bot.name })} title={cur.serviceTier || t('标准')} data-testid="bot-model-service-tier-{bot.id}" value={cur.serviceTier ?? ''} onchange={(ev) => void handleUpdateBot(bot, { serviceTier: (ev.currentTarget as HTMLSelectElement).value as CodexServiceTier })}>
                    <option value="">{t('标准')}</option><option value="fast">Fast</option><option value="flex">Flex</option>
                  </select>
                {/if}
              </div>
              <div class="bf-bm-cell">
                <select class="bf-bm-cell-sel" aria-label={t('{name} 推理档位', { name: bot.name })} title={formatReasoningTierLabel(resolvedTier.effectiveTier, t)} data-testid="bot-model-tier-{bot.id}" disabled={tierChoices.length <= 1} value={resolvedTier.effectiveTier} onchange={(ev) => { const el = ev.currentTarget as HTMLSelectElement; const mapped = resolveModelIdForTier(curBase, el.value, cur.model); void handleUpdateBot(bot, { model: mapped.modelId, tier: mapped.tier }, el, resolvedTier.effectiveTier); }}>
                  {#each tierChoices.length > 0 ? tierChoices : [resolvedTier.effectiveTier] as tier (tier)}<option value={tier}>{formatReasoningTierLabel(tier, t)}</option>{/each}
                </select>
              </div>
              <div class="bf-bm-cell">
                <select class="bf-bm-cell-sel" aria-label={t('{name} 权限模式', { name: bot.name })} title={formatPermModeLabel(permModes.find((m) => m.id === curPerm)?.name ?? curPerm, curPerm)} data-testid="bot-model-perm-{bot.id}" value={curPerm} onchange={(ev) => void handleUpdateBotPerm(bot, (ev.currentTarget as HTMLSelectElement).value)}>
                  {#each permModes as pm (pm.id)}<option value={pm.id}>{formatPermModeLabel(pm.name, pm.id)}</option>{/each}
                </select>
              </div>
              <div class="bf-bm-cell">
                <select class="bf-bm-cell-sel" aria-label={t('{name} 工作设备', { name: bot.name })} data-testid="bot-model-device-{bot.id}" disabled={Boolean(switchingBotIds[bot.id]) || (harnessNodes.length === 0 && !curDevId)} value={curDevId} onchange={(ev) => { const el = ev.currentTarget as HTMLSelectElement; void handleUpdateBotExecDevice(bot, el.value, el, curDevId); }}>
                  {#if curDevId && !curInHarness}<option value={curDevId} disabled>{devLabel(curDevId, curDevNode)} ({t('不可执行')})</option>{/if}
                  {#each harnessNodes as node (node.deviceId)}<option value={node.deviceId} disabled={!node.online}>{devLabel(node.deviceId, node)}{!node.online ? ` (${t('离线')})` : ''}</option>{/each}
                </select>
              </div>
            </li>
          {/each}
        </ul>
      </details>
    {/each}
  {/if}

  <details class="bf-st-card bf-st-fold bf-bm-vis-card" data-testid="model-visibility-section">
    <summary class="bf-st-fold-sum" data-testid="model-visibility-summary">
      <div class="bf-st-meta">
        <strong class="bf-st-lbl">{t('聊天选择器可见模型')}</strong>
        <span class="bf-st-sub">{t('勾选后在聊天模型选择器中显示')}</span>
      </div>
      <span class="bf-st-fold-right">
        {#if visBaseModels.length > 0}
          <span class="bf-st-mono" data-testid="model-visibility-count">
            {t('已显示 {shown}/{total}', { shown: visVisibleCount, total: visBaseModels.length })}
          </span>
        {/if}
        <span class="bf-st-fold-caret" aria-hidden="true"></span>
      </span>
    </summary>

    <div class="bf-st-fold-body">
      <div class="bf-st-row">
        <div class="bf-bm-vis-vendors" role="tablist" aria-label={t('选择模型厂商')}>
          {#each activeVendors as v (v.id)}
            <button
              type="button"
              role="tab"
              class="bf-bm-vis-vbtn"
              class:is-active={resolvedVisVendor === v.id}
              aria-selected={resolvedVisVendor === v.id}
              data-testid="model-vis-vendor-{v.id}"
              onclick={() => (visVendor = v.id)}
            >
              {getVendorShortName(v.id)}
            </button>
          {/each}
        </div>
          <button
            type="button"
            class="bf-st-sec bf-bm-vis-reset"
            data-testid="settings-refresh-models-btn"
            disabled={modelsRefreshing}
            onclick={() => void catalogStore.forceRefreshModels({ vendor: resolvedVisVendor })}
          >
            <UiIcon name="refresh" size={12} />
            <span>{modelsRefreshing ? (isEn() ? 'Refreshing…' : '刷新中…') : (isEn() ? 'Refresh models' : '刷新模型')}</span>
          </button>
        {#if visBaseModels.length > 0 && visVisibleCount < visBaseModels.length}
          <button
            type="button"
            class="bf-st-sec bf-bm-vis-reset"
            data-testid="model-visibility-show-all"
            onclick={() => void handleShowAllModels(resolvedVisVendor)}
          >
            {t('全部显示')}
          </button>
        {/if}
      </div>
      {#if catalogStore.refreshNotice}
        <p class="bf-st-fb" role="status" data-testid="settings-refresh-models-notice">{catalogStore.refreshNotice}</p>
      {:else if catalogStore.refreshError}
        <p class="bf-st-err" role="alert" data-testid="settings-refresh-models-error">{catalogStore.refreshError}</p>
      {/if}

      {#if visBaseModels.length === 0}
        <div class="bf-st-empty">{t('连接后自动同步模型列表')}</div>
      {:else}
        <ul class="bf-bm-vis-list" data-testid="model-visibility-list">
          {#each visBaseModels as model (model.baseId)}
            {@const visible = catalogStore.isModelVisible(resolvedVisVendor, model.baseId)}
            <li class="bf-bm-vis-item" class:is-hidden={!visible}>
              <label class="bf-bm-vis-row">
                <span class="bf-bm-vis-info">
                  <span class="bf-bm-vis-name" title={model.label}>{model.label}</span>
                  <span class="bf-bm-vis-id" title={model.baseId}>{model.baseId}</span>
                </span>
                <input
                  type="checkbox"
                  role="switch"
                  class="bf-bm-vis-switch"
                  checked={visible}
                  aria-label={t('在选择器中显示 {model}', { model: model.label })}
                  data-testid="model-vis-toggle-{resolvedVisVendor}-{model.baseId}"
                  onchange={(ev) =>
                    void handleToggleModelVis(
                      resolvedVisVendor,
                      model.baseId,
                      (ev.currentTarget as HTMLInputElement).checked,
                    )}
                />
              </label>
            </li>
          {/each}
        </ul>
      {/if}
    </div>
  </details>
</div>

<style>
  .bf-bm-vis-card { margin-top: var(--space-1); gap: var(--space-2); }
  .bf-bm-vis-reset { padding: 3px 8px; font-size: 0.72rem; }
  .bf-bm-vis-vendors { display: flex; flex-wrap: wrap; gap: 4px; }
  .bf-bm-vis-vbtn { padding: 4px 10px; border: 1px solid var(--color-border-subtle); border-radius: var(--radius-pill); background: var(--color-surface-card); color: var(--color-text-secondary); font-size: 0.74rem; cursor: pointer; }
  .bf-bm-vis-vbtn.is-active { border-color: var(--color-accent); background: var(--color-accent-subtle); color: var(--color-accent); font-weight: 600; }
  .bf-bm-vis-list { list-style: none; margin: 0; padding: 0; display: flex; flex-direction: column; border: 1px solid var(--color-border-subtle); border-radius: var(--radius-sm); background: var(--color-surface-card); overflow: hidden; }
  .bf-bm-vis-item { border-bottom: 1px solid var(--color-border-subtle); }
  .bf-bm-vis-item:last-child { border-bottom: none; }
  .bf-bm-vis-item.is-hidden .bf-bm-vis-name { color: var(--color-text-muted); }
  .bf-bm-vis-row { display: flex; align-items: center; justify-content: space-between; gap: var(--space-3); padding: 7px 10px; cursor: pointer; }
  .bf-bm-vis-row:hover { background: var(--color-surface-hover); }
  .bf-bm-vis-info { display: flex; align-items: baseline; gap: 8px; min-width: 0; flex: 1; }
  .bf-bm-vis-name { font-size: 0.78rem; font-weight: 500; color: var(--color-text-primary); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .bf-bm-vis-id { font-size: 0.68rem; font-family: var(--font-mono); color: var(--color-text-muted); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .bf-bm-vis-switch { appearance: none; -webkit-appearance: none; position: relative; width: 32px; height: 18px; margin: 0; border-radius: var(--radius-pill); background: var(--color-border-strong); cursor: pointer; flex-shrink: 0; transition: background 0.15s ease; }
  .bf-bm-vis-switch::after { content: ''; position: absolute; top: 2px; left: 2px; width: 14px; height: 14px; border-radius: var(--radius-pill); background: var(--color-text-inverse); transition: transform 0.15s ease; }
  .bf-bm-vis-switch:checked { background: var(--color-accent); }
  .bf-bm-vis-switch:checked::after { transform: translateX(14px); }
</style>

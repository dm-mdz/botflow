<script module lang="ts">
  import type { VendorId } from '@botflow/core/protocol';
  import { buildLiveVendorCatalogForDevice, catalogStore } from '../../../bindings/catalog.svelte';

  export function readModelVisibility(vendorId: VendorId, baseId: string): boolean {
    return catalogStore.isModelVisible(vendorId, baseId);
  }

  export function writeModelVisibility(vendorId: VendorId, baseId: string, visible: boolean): void {
    void catalogStore.setModelVisible(vendorId, baseId, visible).catch(() => undefined);
  }
</script>

<script lang="ts">
  import type { Snippet } from 'svelte';
  import './bot_model_table.css';
  import './settings_shared.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import { formatPermModeLabel, resolveCleanModelLabel } from '../../../lib/model_display';
  import { aggregateBaseModels, findBaseModelForId, resolveModelIdForTier } from '../../../lib/model_tiers';
  import { isVendorActiveForSelection } from '../../../lib/vendor_connection';
  import { acctUsageStore } from '../../../bindings/acct_usage.svelte';
  import {
    clusterStore,
    formatDeviceLabel,
    type ClusterNode,
    type ExecDeviceBusyChoice,
  } from '../../../bindings/cluster.svelte';
  import type { BotItem } from '../../../bindings/workspace.svelte';
  import {
    normalizeModelTierSelection,
    resolveModelTierOptions,
    type CodexServiceTier,
    type ComposerVendorCapability,
  } from '../../chat';
  import * as beh from './bot_exec_helpers';
  import BotExecBusyConfirmBar from './BotExecBusyConfirmBar.svelte';
  import BotModelBatchDrawer from './BotModelBatchDrawer.svelte';
  import BotModelProjectSection from './BotModelProjectSection.svelte';
  import BotModelToolbar from './BotModelToolbar.svelte';
  import BotModelVisibilitySection from './BotModelVisibilitySection.svelte';
  import { formatBatchExecSwitchFeedback, formatSingleExecSwitchFeedback } from './bot_model_feedback';
  import { readFileAsText } from './storage_import_helpers';

  interface Props {
    projId?: number | null;
    toolbarLead?: Snippet;
    onModelVisibilityChange?: (vendorId: VendorId, baseId: string, visible: boolean) => void;
  }

  let { projId = null, toolbarLead, onModelVisibilityChange }: Props = $props();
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
  let pendingBusySwitch = $state<beh.PendingBusyExecSwitch | null>(null);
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
  const displayBuckets = $derived<readonly beh.ProjectBotBucket[]>(
    buckets.length > 0 && allBots.length > 0
      ? buckets
      : [{ projId: projId ?? 0, projName: projId ? t('项目 #{id}', { id: projId }) : t('当前未选择项目'), workdir: '', bots: [] }],
  );
  const allProjectBuckets = $derived(beh.groupBotsByProject(null));
  const allScopeBots = $derived(allProjectBuckets.flatMap((b) => b.bots));
  const effectiveBatchScopeId = $derived(
    batchScopeProjId === 'all' || allProjectBuckets.some((b) => String(b.projId) === batchScopeProjId)
      ? batchScopeProjId
      : 'all',
  );
  const batchTargetBots = $derived(
    effectiveBatchScopeId === 'all' ? allScopeBots : (allProjectBuckets.find((b) => String(b.projId) === effectiveBatchScopeId)?.bots ?? []),
  );
  const batchProjectScopes = $derived(allProjectBuckets.map((b) => ({ id: b.projId, name: b.projName, count: b.bots.length })));
  const batchExecDevices = $derived(harnessNodes.map((n) => ({ deviceId: n.deviceId, label: devLabel(n.deviceId, n), online: n.online })));

  const visVendorMeta = $derived(getVendorMeta(resolvedVisVendor));
  const visBaseModels = $derived(baseModelsFor(resolvedVisVendor, '', visVendorMeta));
  const visVisibleCount = $derived(visBaseModels.filter((g) => catalogStore.isModelVisible(resolvedVisVendor, g.baseId)).length);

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
    [batchModel, batchTier] = [resolved.modelId, resolved.tier || batchTier];
  }

  function handleBatchTierChange(nextTier: string): void {
    const resolved = resolveModelIdForTier(batchCurrentBase, nextTier, batchModel);
    [batchModel, batchTier] = [resolved.modelId, resolved.tier];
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
        model: resolveCleanModelLabel({ modelId: norm.model, vendorId: nextVendor, modelLabels: meta?.modelLabels }),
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
    bot: BotItem,
    targetDeviceId: string,
    revertEl?: HTMLSelectElement,
    prevVal?: string,
    busyChoice?: ExecDeviceBusyChoice,
  ): Promise<void> {
    feedback = null;
    errorMsg = null;
    if (!targetDeviceId || targetDeviceId === prevVal || switchingBotIds[bot.id]) return;
    switchingBotIds = { ...switchingBotIds, [bot.id]: true };
    const vendor = beh.resolveBotModel(bot).vendor;
    try {
      const res = await beh.applyBotExecDeviceSwitch(bot, vendor, targetDeviceId, busyChoice);
      if (res.state === 'confirm_busy') {
        if (revertEl && prevVal !== undefined) revertEl.value = prevVal;
        pendingBusySwitch = { bot, vendor, targetDeviceId, targetName: res.targetName, revertEl, prevVal };
        return;
      }
      if (res.state === 'cancelled') {
        if (revertEl && prevVal !== undefined) revertEl.value = prevVal;
        pendingBusySwitch = null;
        return;
      }
      pendingBusySwitch = null;
      if (!res.ok) {
        if (revertEl && prevVal !== undefined) revertEl.value = prevVal;
        errorMsg = res.error ?? t('不可执行');
      } else {
        if (res.state === 'pending' && revertEl && prevVal !== undefined) revertEl.value = prevVal;
        if (res.state !== 'pending') {
          void catalogStore.refreshCatalog(false, targetDeviceId).catch(() => undefined);
        }
        feedback = formatSingleExecSwitchFeedback(res);
      }
    } finally {
      const { [bot.id]: _drop, ...rest } = switchingBotIds;
      switchingBotIds = rest;
    }
  }

  async function handleChooseBusySwitch(choice: ExecDeviceBusyChoice): Promise<void> {
    const pending = pendingBusySwitch;
    if (!pending) return;
    await handleUpdateBotExecDevice(
      pending.bot,
      pending.targetDeviceId,
      pending.revertEl,
      pending.prevVal,
      choice,
    );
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
        const formatted = formatBatchExecSwitchFeedback(devRes, targetName);
        feedback = formatted.feedback;
        if (formatted.errorMsg) errorMsg = formatted.errorMsg;
      } else {
        const lbl = batchVendor
          ? resolveCleanModelLabel({ modelId: batchModel, vendorId: batchVendor, modelLabels: batchVendorMeta?.modelLabels })
          : batchPermMode;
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
      feedback = total === 0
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
  {#snippet toolbarActionsSlot()}
    <BotModelToolbar
      {batchOpen}
      onToggleBatch={() => (batchOpen = !batchOpen)}
      onImportFile={(ev) => void handleImportJson(ev)}
      onDownloadTemplate={handleDownloadTemplate}
    />
  {/snippet}

  {#snippet batchDrawerSlot()}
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
  {/snippet}

  {#if pendingBusySwitch}
    <BotExecBusyConfirmBar
      botName={pendingBusySwitch.bot.name}
      targetName={pendingBusySwitch.targetName}
      busy={Boolean(switchingBotIds[pendingBusySwitch.bot.id])}
      onChoose={(choice) => void handleChooseBusySwitch(choice)}
    />
  {/if}

  {#if errorMsg}<p class="bf-st-err" role="alert" data-testid="bot-model-error">{errorMsg}</p>{/if}
  {#if feedback}<p class="bf-st-fb" role="status">{feedback}</p>{/if}

  {#each displayBuckets as bucket, idx (idx === 0 ? '__primary__' : bucket.projId)}
    <BotModelProjectSection
      {bucket} {harnessNodes} {switchingBotIds} {getVendorMeta} {baseModelsFor} {vendorOptionsFor} {devLabel}
      projSelector={idx === 0 ? toolbarLead : undefined}
      toolbarActions={idx === 0 ? toolbarActionsSlot : undefined}
      batchDrawer={idx === 0 && batchOpen ? batchDrawerSlot : undefined}
      onUpdateBot={(b, patch, el, prev) => void handleUpdateBot(b, patch, el, prev)}
      onUpdatePerm={(b, perm) => void handleUpdateBotPerm(b, perm)}
      onUpdateExecDevice={(b, devId, el, prev) => void handleUpdateBotExecDevice(b, devId, el, prev)}
    />
  {/each}

  <BotModelVisibilitySection
    {activeVendors} {resolvedVisVendor} {visBaseModels} {visVisibleCount} {modelsRefreshing}
    onSelectVendor={(v) => (visVendor = v)}
    onShowAllModels={(v) => void handleShowAllModels(v)}
    onToggleModelVis={(v, baseId, next) => void handleToggleModelVis(v, baseId, next)}
  />
</div>

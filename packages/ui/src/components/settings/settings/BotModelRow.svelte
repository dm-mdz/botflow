<script lang="ts">
  import type { VendorId } from '@botflow/core/protocol';
  import { t } from '../../../lib/i18n/index.svelte';
  import { resolveModelFamilyBrand } from '../../../lib/model_brand';
  import { formatPermModeLabel, resolveCleanModelLabel } from '../../../lib/model_display';
  import {
    findBaseModelForId,
    resolveModelIdForTier,
    type AggregatedBaseModel,
  } from '../../../lib/model_tiers';
  import { getVendorShortName } from '../../../lib/vendor_connection';
  import { clusterStore, type ClusterNode } from '../../../bindings/cluster.svelte';
  import type { BotItem } from '../../../bindings/workspace.svelte';
  import {
    formatReasoningTierLabel,
    resolveModelTierOptions,
    type CodexServiceTier,
    type ComposerVendorCapability,
  } from '../../chat';
  import { BrandLogo } from '../../common';
  import * as beh from './bot_exec_helpers';

  interface Props {
    bot: BotItem;
    meta: ComposerVendorCapability | undefined;
    baseModels: readonly AggregatedBaseModel[];
    vendorOptions: readonly ComposerVendorCapability[];
    harnessNodes: readonly ClusterNode[];
    switching: boolean;
    devLabel: (id: string, node?: ClusterNode) => string;
    onUpdateBot: (
      bot: BotItem,
      patch: Partial<{ vendor: VendorId; model: string; tier: string; serviceTier: CodexServiceTier }>,
      revertEl?: HTMLSelectElement,
      prevVal?: string,
    ) => void;
    onUpdatePerm: (bot: BotItem, nextPerm: string) => void;
    onUpdateExecDevice: (bot: BotItem, targetDeviceId: string, revertEl?: HTMLSelectElement, prevVal?: string) => void;
  }

  let {
    bot,
    meta,
    baseModels,
    vendorOptions,
    harnessNodes,
    switching,
    devLabel,
    onUpdateBot,
    onUpdatePerm,
    onUpdateExecDevice,
  }: Props = $props();

  const cur = $derived(beh.resolveBotModel(bot));
  const curBase = $derived(findBaseModelForId(baseModels, cur.model));
  const selectedModelVal = $derived(curBase?.baseId ?? (cur.model || baseModels[0]?.baseId || ''));
  const formatBaseOptionLabel = (g: AggregatedBaseModel): string =>
    resolveCleanModelLabel({
      modelId: g.defaultModelId || g.baseId,
      vendorId: cur.vendor,
      modelLabels: meta?.modelLabels,
      baseLabel: g.label,
    });
  const fallbackModelLabel = $derived(
    cur.model
      ? resolveCleanModelLabel({
          modelId: cur.model,
          vendorId: cur.vendor,
          modelLabels: meta?.modelLabels,
          fallbackLabel: t('默认模型'),
        })
      : t('默认模型'),
  );
  const activeModelTitle = $derived(curBase ? formatBaseOptionLabel(curBase) : fallbackModelLabel);
  const activeModelBrand = $derived(
    resolveModelFamilyBrand(cur.model || meta?.defaultModel, activeModelTitle, cur.vendor),
  );
  const resolvedTier = $derived(resolveModelTierOptions({ vendor: cur.vendor, model: cur.model, tier: cur.tier, meta }));
  const tierChoices = $derived(curBase?.tiers.length ? curBase.tiers : resolvedTier.tiers);
  const permModes = $derived(beh.getVendorPermModes(cur.vendor));
  const curPerm = $derived(beh.resolveBotEffectivePermMode(bot));
  const groupName = $derived(beh.resolveBotGroupLabel(bot));
  const curDevId = $derived(beh.resolveBotExecDeviceId(bot, harnessNodes));
  const curDevNode = $derived(clusterStore.nodes.find((n) => n.deviceId === curDevId));
  const curInHarness = $derived(harnessNodes.some((n) => n.deviceId === curDevId));
</script>

<li class="bf-bm-grid bf-bm-row" data-testid="bot-model-row-{bot.id}">
  <div class="bf-bm-cell bf-bm-bot-cell">
    <span class="bf-bm-bot-name" title={bot.name}>{bot.name}</span>
    <span class="bf-bm-bot-role" title={groupName}>{groupName}</span>
  </div>
  <div class="bf-bm-cell bf-bm-model-combo">
    <div class="bf-bm-fld bf-bm-fld-vendor">
      <span class="bf-bm-fld-lbl">{t('供应商')}</span>
      <span class="bf-bm-sel-wrap">
        <BrandLogo brand={cur.vendor} size={14} />
        <select class="bf-bm-cell-sel bf-bm-vendor-sel" aria-label={t('{name} 平台', { name: bot.name })} title={getVendorShortName(cur.vendor)} data-testid="bot-model-vendor-{bot.id}" value={cur.vendor} onchange={(ev) => onUpdateBot(bot, { vendor: (ev.currentTarget as HTMLSelectElement).value as VendorId })}>
          {#each vendorOptions as v (v.id)}<option value={v.id}>{getVendorShortName(v.id)}</option>{/each}
        </select>
      </span>
    </div>
    <div class="bf-bm-fld bf-bm-fld-model">
      <span class="bf-bm-fld-lbl">{t('模型')}</span>
      <span class="bf-bm-sel-wrap is-model">
        <BrandLogo brand={activeModelBrand} size={14} />
        <select class="bf-bm-cell-sel bf-bm-model-sel" aria-label={t('{name} 模型', { name: bot.name })} title={activeModelTitle} data-testid="bot-model-name-{bot.id}" value={selectedModelVal} onchange={(ev) => { const val = (ev.currentTarget as HTMLSelectElement).value; const nextBase = baseModels.find((g) => g.baseId === val); const next = resolveModelIdForTier(nextBase ?? null, resolvedTier.effectiveTier, nextBase?.defaultModelId ?? val); onUpdateBot(bot, { model: next.modelId, tier: next.tier }); }}>
          {#if baseModels.length === 0}<option value={cur.model || ''}>{fallbackModelLabel}</option>
          {:else}
            {#if cur.model && !curBase}<option value={cur.model}>{fallbackModelLabel}</option>{/if}
            {#each baseModels as g (g.baseId)}<option value={g.baseId}>{formatBaseOptionLabel(g)}</option>{/each}
          {/if}
        </select>
      </span>
    </div>
    {#if cur.vendor === 'codex'}
      <div class="bf-bm-fld bf-bm-fld-stier">
        <span class="bf-bm-fld-lbl">{t('服务档位')}</span>
        <select class="bf-bm-cell-sel bf-bm-stier-sel" aria-label={t('{name} Codex 服务档位', { name: bot.name })} title={cur.serviceTier || t('标准')} data-testid="bot-model-service-tier-{bot.id}" value={cur.serviceTier ?? ''} onchange={(ev) => onUpdateBot(bot, { serviceTier: (ev.currentTarget as HTMLSelectElement).value as CodexServiceTier })}>
          <option value="">{t('标准')}</option><option value="fast">Fast</option><option value="flex">Flex</option>
        </select>
      </div>
    {/if}
  </div>
  <div class="bf-bm-cell bf-bm-labeled-cell bf-bm-tier-cell">
    <span class="bf-bm-fld-lbl">{t('推理档位')}</span>
    <select class="bf-bm-cell-sel" aria-label={t('{name} 推理档位', { name: bot.name })} title={tierChoices.length === 0 ? t('默认') : (formatReasoningTierLabel(resolvedTier.effectiveTier, t) || t('默认'))} data-testid="bot-model-tier-{bot.id}" disabled={tierChoices.length <= 1} value={tierChoices.length === 0 ? '' : resolvedTier.effectiveTier} onchange={(ev) => { const el = ev.currentTarget as HTMLSelectElement; const mapped = resolveModelIdForTier(curBase, el.value, cur.model); onUpdateBot(bot, { model: mapped.modelId, tier: mapped.tier }, el, resolvedTier.effectiveTier); }}>
      {#if tierChoices.length === 0}<option value="">{t('默认')}</option>
      {:else}{#each tierChoices as tier (tier)}<option value={tier}>{formatReasoningTierLabel(tier, t) || t('默认')}</option>{/each}{/if}
    </select>
  </div>
  <div class="bf-bm-cell bf-bm-labeled-cell bf-bm-perm-cell">
    <span class="bf-bm-fld-lbl">{t('权限模式')}</span>
    <select class="bf-bm-cell-sel" aria-label={t('{name} 权限模式', { name: bot.name })} title={formatPermModeLabel(permModes.find((m) => m.id === curPerm)?.name ?? curPerm, curPerm)} data-testid="bot-model-perm-{bot.id}" value={curPerm} onchange={(ev) => onUpdatePerm(bot, (ev.currentTarget as HTMLSelectElement).value)}>
      {#each permModes as pm (pm.id)}<option value={pm.id}>{formatPermModeLabel(pm.name, pm.id)}</option>{/each}
    </select>
  </div>
  <div class="bf-bm-cell bf-bm-labeled-cell bf-bm-dev-cell">
    <span class="bf-bm-fld-lbl">{t('工作设备')}</span>
    <select class="bf-bm-cell-sel" aria-label={t('{name} 工作设备', { name: bot.name })} data-testid="bot-model-device-{bot.id}" disabled={switching || (harnessNodes.length === 0 && !curDevId)} value={curDevId} onchange={(ev) => { const el = ev.currentTarget as HTMLSelectElement; onUpdateExecDevice(bot, el.value, el, curDevId); }}>
      {#if curDevId && !curInHarness}<option value={curDevId} disabled>{devLabel(curDevId, curDevNode)} ({t('不可执行')})</option>{/if}
      {#each harnessNodes as node (node.deviceId)}<option value={node.deviceId} disabled={!node.online}>{devLabel(node.deviceId, node)}{!node.online ? ` (${t('离线')})` : ''}</option>{/each}
    </select>
  </div>
</li>

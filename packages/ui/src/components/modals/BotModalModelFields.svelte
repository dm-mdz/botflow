<script lang="ts">
  import type { VendorId } from '@botflow/core/protocol';
  import { t } from '../../lib/i18n/index.svelte';
  import { resolveModelFamilyBrand } from '../../lib/model_brand';
  import { formatModelDisplayLabel, resolveCleanModelLabel } from '../../lib/model_display';
  import type { workspaceStore } from '../../bindings/workspace.svelte';
  import {
    formatReasoningTierLabel,
    type CodexServiceTier,
    type ComposerVendorCapability,
    type resolveModelTierOptions,
  } from '../chat';
  import { BrandLogo } from '../common';

  type ProjectGroupEntry = ReturnType<typeof workspaceStore.groupsByProject>[number];
  type ModelTierOptionsResult = ReturnType<typeof resolveModelTierOptions>;

  interface Props {
    groupId: string;
    vendor: VendorId;
    model: string;
    serviceTier: CodexServiceTier;
    projectGroups: readonly ProjectGroupEntry[];
    vendors: readonly ComposerVendorCapability[];
    currentVendorMeta: ComposerVendorCapability | null;
    liveModels: readonly string[];
    hasLiveModels: boolean;
    resolvedTier: ModelTierOptionsResult;
    tierLocked: boolean;
    onVendorChange: (next: VendorId) => void;
    onModelChange: (nextModel: string) => void;
    onTierChange: (nextTier: string) => void;
  }

  let {
    groupId = $bindable(),
    vendor,
    model,
    serviceTier = $bindable(),
    projectGroups,
    vendors,
    currentVendorMeta,
    liveModels,
    hasLiveModels,
    resolvedTier,
    tierLocked,
    onVendorChange,
    onModelChange,
    onTierChange,
  }: Props = $props();

  const optionLabelMap = $derived.by(() => {
    const cleanById = new Map<string, string>();
    const counts = new Map<string, number>();
    const ids = model && !liveModels.includes(model) ? [model, ...liveModels] : [...liveModels];
    for (const id of ids) {
      const clean = resolveCleanModelLabel({
        modelId: id,
        vendorId: vendor,
        modelLabels: currentVendorMeta?.modelLabels,
      });
      cleanById.set(id, clean);
      counts.set(clean, (counts.get(clean) ?? 0) + 1);
    }
    const out = new Map<string, string>();
    for (const id of ids) {
      const clean = cleanById.get(id) ?? id;
      out.set(
        id,
        (counts.get(clean) ?? 0) > 1
          ? formatModelDisplayLabel(id, currentVendorMeta?.modelLabels, vendor)
          : clean,
      );
    }
    return out;
  });

  const activeModelBrand = $derived(
    resolveModelFamilyBrand(
      model || currentVendorMeta?.defaultModel,
      optionLabelMap.get(model) ?? '',
      vendor,
    ),
  );
</script>

<div class="bf-mf-grid">
  <label class="bf-mf-field">
    <span>分组</span>
    <select class="bf-mf-in" data-testid="bot-group-select" bind:value={groupId}>
      <option value="">默认分组</option>
      {#each projectGroups as grp (grp.id)}
        <option value={String(grp.id)}>{grp.name}</option>
      {/each}
    </select>
  </label>

  <label class="bf-mf-field">
    <span class="bf-mf-lbl-row"><BrandLogo brand={vendor} size={14} /><span>智能体厂商</span></span>
    <select
      class="bf-mf-in"
      data-testid="bot-vendor-select"
      value={vendor}
      onchange={(ev) => onVendorChange(ev.currentTarget.value as VendorId)}
    >
      {#each vendors as v (v.id)}
        <option value={v.id}>
          {v.label}{v.exeAvailable === false ? '（未安装 CLI）' : ''}
        </option>
      {/each}
    </select>
  </label>
</div>

<div class="bf-mf-grid">
  <label class="bf-mf-field">
    <span class="bf-mf-lbl-row"><BrandLogo brand={activeModelBrand} size={14} /><span>模型</span></span>
    <select
      class="bf-mf-in"
      data-testid="bot-model-input"
      disabled={!hasLiveModels && !model}
      value={model}
      onchange={(ev) => onModelChange(ev.currentTarget.value)}
    >
      {#if !hasLiveModels && !model}
        <option value="">未知/不可用</option>
      {:else}
        {#if model && !liveModels.includes(model)}
          <option value={model}>{optionLabelMap.get(model) ?? resolveCleanModelLabel({ modelId: model, vendorId: vendor, modelLabels: currentVendorMeta?.modelLabels })}</option>
        {/if}
        {#each liveModels as m (m)}
          <option value={m}>{optionLabelMap.get(m) ?? resolveCleanModelLabel({ modelId: m, vendorId: vendor, modelLabels: currentVendorMeta?.modelLabels })}</option>
        {/each}
      {/if}
    </select>
  </label>
  <label class="bf-mf-field">
    <span>推理强度</span>
    <select
      class="bf-mf-in"
      data-testid="bot-tier-select"
      disabled={tierLocked || (resolvedTier.tiers.length === 0 && !resolvedTier.effectiveTier)}
      title={tierLocked ? '当前模型档位由模型 ID 直接控制' : resolvedTier.effectiveTier}
      value={resolvedTier.effectiveTier}
      onchange={(ev) => onTierChange(ev.currentTarget.value)}
    >
      {#each resolvedTier.tiers.length > 0 ? resolvedTier.tiers : [resolvedTier.effectiveTier] as tier (tier)}
        <option value={tier}>{formatReasoningTierLabel(tier, t)}</option>
      {/each}
    </select>
  </label>
</div>

{#if vendor === 'codex'}
  <label class="bf-mf-field">
    <span>Codex 响应档位</span>
    <select class="bf-mf-in" data-testid="bot-service-tier-select" bind:value={serviceTier}>
      <option value="">标准</option>
      <option value="fast">Fast</option>
      <option value="flex">Flex</option>
    </select>
  </label>
{/if}

<style>
  .bf-mf-lbl-row {
    display: inline-flex;
    align-items: center;
    gap: 5px;
  }
</style>

<script lang="ts">
  import type { VendorId } from '@botflow/core/protocol';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { resolveModelFamilyBrand } from '../../lib/model_brand';
  import { BrandLogo, UiIcon } from '../common';
  import ComposerModelPopover from './ComposerModelPopover.svelte';
  import type * as cs from './composer_selection';

  interface Props {
    open: boolean;
    botId?: number;
    execDeviceId?: string;
    anchorEl?: HTMLDivElement;
    catalog: readonly cs.ComposerVendorCapability[];
    currentVendor: cs.ComposerVendorCapability | null;
    selectedVendor: VendorId;
    selectedModel: string;
    selectedTier: string;
    tiers: readonly string[];
    activeModelLabel: string;
    activeTierShort: string;
    supportsServiceTier: boolean;
    selectedServiceTier: cs.CodexServiceTier;
    onToggle: () => void;
    onPickModel: (vendorId: VendorId, modelId: string, tier: string) => void;
    onSelectTier: (tier: string) => void;
    onSelectServiceTier: (st: cs.CodexServiceTier) => void;
  }

  let {
    open,
    botId,
    execDeviceId,
    anchorEl = $bindable(),
    catalog,
    currentVendor,
    selectedVendor,
    selectedModel,
    selectedTier,
    tiers,
    activeModelLabel,
    activeTierShort,
    supportsServiceTier,
    selectedServiceTier,
    onToggle,
    onPickModel,
    onSelectTier,
    onSelectServiceTier,
  }: Props = $props();

  const activeBrand = $derived(
    resolveModelFamilyBrand(selectedModel || currentVendor?.defaultModel, activeModelLabel, selectedVendor),
  );
</script>

<div class="bf-cp-anchor" bind:this={anchorEl}>
  <button
    type="button"
    class="bf-cp-ghost"
    class:is-open={open}
    title={t('切换模型')}
    aria-expanded={open}
    data-testid="composer-model-trigger"
    onclick={onToggle}
  >
    <BrandLogo brand={activeBrand} size={14} />
    <span class="bf-cp-model-txt">{activeModelLabel}</span>
    {#if activeTierShort}
      <span class="bf-cp-model-tier" data-testid="composer-model-tier-tag">
        · {activeTierShort}
      </span>
    {/if}
    {#if supportsServiceTier && selectedServiceTier === 'fast'}
      <span class="bf-cp-fast" data-testid="composer-fast-badge" title={t('Fast 极速')}>
        <UiIcon name="zap" size={11} />
      </span>
    {:else if supportsServiceTier && selectedServiceTier === 'flex'}
      <span class="bf-cp-flex" data-testid="composer-flex-badge" title={isEn() ? 'Flex Eco' : 'Flex 弹性节能'}>
        <UiIcon name="leaf" size={11} strokeWidth={1.9} />
      </span>
    {/if}
    {#if currentVendor?.reserved}
      <span class="bf-cp-res" data-testid="composer-reserved-badge">{t('预留')}</span>
    {/if}
    <UiIcon name="chevron-down" size={13} />
  </button>
  <ComposerModelPopover
    {open}
    {botId}
    {execDeviceId}
    {catalog}
    {currentVendor}
    {selectedVendor}
    {selectedModel}
    {selectedTier}
    {tiers}
    {supportsServiceTier}
    {selectedServiceTier}
    {onPickModel}
    {onSelectTier}
    {onSelectServiceTier}
  />
</div>

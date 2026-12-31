<script lang="ts">
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { formatThinkingTierPill } from '../../lib/model_tiers';
  import { UiIcon } from '../common';
  import type { CodexServiceTier } from './composer_selection';

  interface Props {
    hasMultiTiers: boolean;
    tierChoices: readonly string[];
    selectedTier: string;
    hasServiceTier: boolean;
    selectedServiceTier: CodexServiceTier;
    onSelectTier?: (tier: string) => void;
    onSelectServiceTier?: (serviceTier: CodexServiceTier) => void;
  }

  let {
    hasMultiTiers,
    tierChoices,
    selectedTier,
    hasServiceTier,
    selectedServiceTier,
    onSelectTier,
    onSelectServiceTier,
  }: Props = $props();
</script>

{#if hasMultiTiers}
  <div class="bf-cmp-tier-row" data-testid="composer-tier-section">
    <span class="bf-cmp-tier-title">
      <UiIcon name="brain" size={13} />
      <span>{t('思考强度')}</span>
    </span>
    <div
      class="bf-cmp-tier-seg"
      role="radiogroup"
      aria-label={t('选择思考强度')}
      data-testid="composer-tier-group"
    >
      {#each tierChoices as tier (tier)}
        {@const active = selectedTier === tier}
        <button
          type="button"
          role="radio"
          class="bf-cmp-tier-btn"
          class:is-active={active}
          aria-checked={active}
          data-testid="composer-tier-btn-{tier}"
          data-tier={tier}
          onclick={() => onSelectTier?.(tier)}
        >
          {formatThinkingTierPill(tier, true)}
        </button>
      {/each}
    </div>
  </div>
{/if}

{#if hasServiceTier}
  <div class="bf-cmp-tier-row" data-testid="composer-service-tier-section">
    <span class="bf-cmp-tier-title">
      <UiIcon name="zap" size={13} />
      <span>{t('响应档位')}</span>
    </span>
    <div
      class="bf-cmp-tier-seg"
      role="radiogroup"
      aria-label={t('选择响应档位')}
      data-testid="composer-service-tier-group"
    >
      <button
        type="button"
        role="radio"
        class="bf-cmp-tier-btn"
        class:is-active={!selectedServiceTier || selectedServiceTier === 'default'}
        aria-checked={!selectedServiceTier || selectedServiceTier === 'default'}
        data-testid="composer-service-tier-standard"
        onclick={() => onSelectServiceTier?.('')}
      >
        {t('标准')}
      </button>
      <button
        type="button"
        role="radio"
        class="bf-cmp-tier-btn is-fast"
        class:is-active={selectedServiceTier === 'fast'}
        aria-checked={selectedServiceTier === 'fast'}
        data-testid="composer-service-tier-fast"
        onclick={() => onSelectServiceTier?.('fast')}
      >
        <UiIcon name="zap" size={11} />
        <span>Fast</span>
      </button>
      <button
        type="button"
        role="radio"
        class="bf-cmp-tier-btn is-flex"
        class:is-active={selectedServiceTier === 'flex'}
        aria-checked={selectedServiceTier === 'flex'}
        title={isEn() ? 'Flex Eco: low-priority elastic compute for non-urgent tasks' : 'Flex 弹性节能：低优先弹性算力，适合非紧急任务'}
        data-testid="composer-service-tier-flex"
        onclick={() => onSelectServiceTier?.('flex')}
      >
        <UiIcon name="leaf" size={11} strokeWidth={1.9} />
        <span>Flex</span>
      </button>
    </div>
  </div>
{/if}

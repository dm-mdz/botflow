<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import { UiIcon } from '../../common';
  import { computeTotalTokens, type VendorBreakdown } from './usage_wire';

  interface Props {
    byVendor: readonly VendorBreakdown[];
  }

  let { byVendor }: Props = $props();

  const vendorShares = $derived.by(() => {
    const mapped = byVendor.map((v) => ({ ...v, tokens: computeTotalTokens(v) }));
    const total = Math.max(1, mapped.reduce((sum, v) => sum + v.tokens, 0));
    return mapped.map((v) => ({
      ...v,
      pct: typeof v.pct === 'number' && v.pct > 0 ? v.pct : Math.max(4, Math.round((v.tokens / total) * 100)),
    }));
  });

  function formatVendorBreakdownTitle(
    item: VendorBreakdown & { tokens: number; pct: number },
    metaText: string,
  ): string {
    const parts = [
      `in ${item.inputTokens.toLocaleString()}`,
      `cache ${item.cacheReadTokens.toLocaleString()}`,
      `out ${item.outputTokens.toLocaleString()}`,
    ];
    if ((item.cacheCreationTokens ?? 0) > 0) parts.push(`cache_write ${(item.cacheCreationTokens ?? 0).toLocaleString()}`);
    if ((item.reasoningTokens ?? 0) > 0) parts.push(`reasoning ${(item.reasoningTokens ?? 0).toLocaleString()}`);
    return `${metaText} (${parts.join(' · ')})`;
  }
</script>

<section class="bf-uv-card" data-testid="usage-vendor-share-card">
  <header class="bf-uv-head">
    <UiIcon name="pie-chart" size={15} />
    <h3>{t('各模型平台消耗占比')}</h3>
    <span class="bf-uv-badge" data-testid="usage-share-cache-badge">{t('含缓存')}</span>
  </header>
  {#if vendorShares.length === 0}
    <p class="bf-uv-empty">{t('暂无平台消耗数据')}</p>
  {:else}
    <div class="bf-share-list">
      {#each vendorShares as item (item.vendor)}
        {@const metaText = `${item.tokens.toLocaleString()} tok · ${item.pct}% · $${item.costUsd.toFixed(4)}`}
        <div class="bf-share-row" data-testid="usage-share-row-{item.vendor}">
          <div class="bf-share-top">
            <span class="bf-share-name">{item.vendor}</span>
            <span class="bf-share-meta" title={formatVendorBreakdownTitle(item, metaText)}>{metaText}</span>
          </div>
          <div class="bf-share-track">
            <div class="bf-share-fill" style:width="{item.pct}%"></div>
          </div>
        </div>
      {/each}
    </div>
  {/if}
</section>

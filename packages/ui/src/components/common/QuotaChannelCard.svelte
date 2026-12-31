<script lang="ts">
  import './quota_panel_shared.css';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { getVendorDisplayName } from '../../lib/vendor_connection';
  import * as qh from '../../lib/quota_fetch_helper';
  import BrandLogo from './BrandLogo.svelte';
  import SegmentedBar from './SegmentedBar.svelte';
  import type { SegmentTone } from './segmented_bar_types';

  interface Props {
    prov: qh.QuotaDisplayChannel;
    vendorQuota: qh.QuotaInfo | undefined;
    usage: qh.VendorUsageSummary | undefined;
    probing: boolean;
    failed: boolean;
    budgetLimitUsd: number;
    controlOnly: boolean;
  }

  let { prov, vendorQuota, usage, probing, failed, budgetLimitUsd, controlOnly }: Props = $props();

  function toneForPct(pct: number): SegmentTone {
    return pct < 10 ? 'danger' : pct < 25 ? 'warn' : 'accent';
  }

  const card = $derived(
    qh.computeQuotaCardDisplay(vendorQuota, usage, budgetLimitUsd, prov.active, {
      probing,
      healthy: prov.healthy,
      controlOnly,
    }),
  );
  const bucketGroups = $derived(qh.groupQuotaBuckets(card.buckets, undefined, prov.vendor));
  const todayTok = $derived(usage?.todayTokens ?? 0);
  const vendorName = $derived(getVendorDisplayName(prov.vendor));
  const planLabel = $derived(vendorQuota?.plan?.trim() ?? '');
  const showPlanPill = $derived(
    Boolean(planLabel && planLabel.toLowerCase() !== vendorName.toLowerCase()),
  );
</script>

<div class="bf-qp-sec" data-testid="quota-channel-{prov.vendor}">
  <div class="bf-qp-top">
    <div class="bf-qp-id">
      <span class="bf-qp-dot" class:is-ok={prov.healthy} class:is-off={!prov.healthy}></span>
      <BrandLogo brand={prov.vendor} size={14} />
      <span class="bf-qp-name">{vendorName}</span>
      {#if showPlanPill}
        <span class="bf-qp-plan">{planLabel}</span>
      {/if}
    </div>
    {#if bucketGroups.length > 0}
      {#if todayTok > 0}
        <div class="bf-qp-right-meta">
          <span class="bf-qp-tok" data-testid="quota-channel-today-{prov.vendor}">
            {t('今日 {tokens} tok', { tokens: qh.formatCompactTokens(todayTok) })}
          </span>
        </div>
      {/if}
    {:else}
      {@const primaryBadge = qh.resolvePrimaryQuotaBadge(bucketGroups, card.badgeText)}
      <div class="bf-qp-right-meta">
        {#if todayTok > 0 && !primaryBadge.badgeText.includes('tok')}
          <span class="bf-qp-tok" data-testid="quota-channel-today-{prov.vendor}">
            {t('今日 {tokens} tok', { tokens: qh.formatCompactTokens(todayTok) })}
          </span>
        {/if}
        <span
          class="bf-qp-pct"
          class:is-warn={primaryBadge.tone === 'warn'}
          class:is-danger={primaryBadge.tone === 'danger'}
          data-testid="quota-channel-badge-{prov.vendor}"
          title={primaryBadge.badgeText}
        >
          {primaryBadge.badgeText}
        </span>
      </div>
    {/if}
  </div>

  {#if bucketGroups.length > 0}
    <div class="bf-qb-list" data-testid="quota-buckets-{prov.vendor}">
      {#each bucketGroups as grp (grp.groupLabel)}
        {@const shortPool = qh.formatShortQuotaPoolLabel(grp.groupLabel)}
        {#if grp.isCurrent || bucketGroups.length === 1}
          <div class="bf-qb-pool" data-testid="quota-pool-current">
            {#if bucketGroups.length > 1 && (shortPool || grp.groupLabel)}
              <span class="bf-qb-pool-name" title={grp.groupLabel}>{shortPool || grp.groupLabel}</span>
            {/if}
            {#each grp.buckets as b (b.key)}
              <div class="bf-qb-item" data-testid="quota-bucket-item">
                <span class="bf-qb-win">{b.windowLabel}</span>
                <div class="bf-qb-bar">
                  <SegmentedBar
                    percent={b.pct}
                    segments={4}
                    tone={toneForPct(b.pct)}
                    height={6}
                    gap={4}
                    ariaLabel="{grp.groupLabel} {b.windowLabel}"
                  />
                </div>
                <span
                  class="bf-qb-meta"
                  class:is-warn={b.barLow && !b.barDanger}
                  class:is-danger={b.barDanger}
                  title={b.resetText}
                >
                  {#if b.exhausted || b.pct <= 0}
                    {isEn() ? '0% · Exhausted' : '0% · 已耗尽'}{#if b.compactResetText && b.compactResetText !== '已耗尽' && b.compactResetText !== 'Exhausted'}{' · '}{b.compactResetText}{/if}
                  {:else}
                    {b.pct}%{#if b.compactResetText}{' · '}{b.compactResetText}{/if}
                  {/if}
                </span>
              </div>
            {/each}
          </div>
        {:else}
          <div class="bf-qb-dual" data-testid="quota-pool-secondary">
            <span class="bf-qb-dual-lbl" title={grp.groupLabel}>
              {shortPool || grp.groupLabel}
            </span>
            <div class="bf-qb-dual-pairs">
              {#each grp.buckets.slice(0, 2) as b (b.key)}
                <div
                  class="bf-qb-mini"
                  data-testid="quota-bucket-item"
                  title="{b.windowLabel} {b.pct}% · {b.resetText}"
                >
                  <span class="bf-qb-win">{b.windowLabel}</span>
                  <div class="bf-qb-mini-bar">
                    <SegmentedBar
                      percent={b.pct}
                      segments={2}
                      tone={toneForPct(b.pct)}
                      height={6}
                      gap={3}
                      ariaLabel="{grp.groupLabel} {b.windowLabel}"
                    />
                  </div>
                  <span
                    class="bf-qb-mini-pct"
                    class:is-warn={b.barLow && !b.barDanger}
                    class:is-danger={b.barDanger}
                  >
                    {b.pct}%
                  </span>
                </div>
              {/each}
            </div>
          </div>
        {/if}
      {/each}
    </div>
  {:else}
    <SegmentedBar
      percent={card.barPct}
      segments={4}
      tone={toneForPct(card.barPct)}
      height={6}
      gap={4}
      ariaLabel="{vendorName} 剩余额度"
    />
    {#if card.metaLeft || card.metaRight}
      <div class="bf-qp-subline">
        <span title={card.metaLeft}>{card.metaLeft}</span>
        {#if card.metaRight}
          <span class="bf-qp-sub-right" data-testid="quota-channel-reset-{prov.vendor}">
            {' · '}{card.metaRight}
          </span>
        {/if}
      </div>
    {/if}
  {/if}

  {#if failed}
    <div class="bf-qp-stale-row">
      <span class="bf-qp-stale" data-testid="quota-stale-badge-{prov.vendor}">
        {vendorQuota && vendorQuota.dataSource !== 'unavailable'
          ? t('上次快照（刷新失败）')
          : t('刷新失败')}
      </span>
    </div>
  {/if}
</div>

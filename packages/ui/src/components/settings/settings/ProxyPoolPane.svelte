<script lang="ts">
  import './settings_shared.css';
  import './proxy_pool.css';
  import { untrack } from 'svelte';
  import type { VendorId } from '@botflow/core/protocol';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { resolveModelFamilyBrand } from '../../../lib/model_brand';
  import { getVendorShortName } from '../../../lib/vendor_connection';
  import { BrandLogo } from '../../common';
  import {
    acctUsageStore,
    type ProxyCbState,
    type ProxyUpstreamItem,
  } from '../../../bindings/acct_usage.svelte';
  import ProxyConfigCard from './ProxyConfigCard.svelte';
  import ProxyUpstreamForm from './ProxyUpstreamForm.svelte';
  import {
    PROXY_ALL_VENDORS,
    formatProxyProtocolBadge,
    formatProxyTestSummary,
    getProxyTemplateById,
  } from './proxy_template_helpers';

  interface Props {
    activeVendor?: VendorId;
  }

  let { activeVendor = 'claude' }: Props = $props();

  let vendorFilter = $state<VendorId | 'all'>('all');
  let actionBusy = $state(false);
  let testingId = $state<number | null>(null);
  let testResultById = $state<Record<number, { ok: boolean; summary: string }>>({});
  let feedback = $state<string | null>(null);
  let actionErr = $state<string | null>(null);
  let formOpen = $state(false);
  let editingItem = $state<ProxyUpstreamItem | null>(null);
  let proxyEnabledUi = $state(acctUsageStore.proxyConfig.enabled);

  async function loadPool(): Promise<void> {
    actionErr = null;
    try {
      await acctUsageStore.refreshProxyPool();
    } catch (err) {
      // error already recorded in acctUsageStore.proxyError
      void err;
    }
  }

  $effect(() => {
    untrack(() => void loadPool());
  });

  const filteredUpstreams = $derived(
    vendorFilter === 'all'
      ? acctUsageStore.proxyUpstreams
      : acctUsageStore.proxyUpstreams.filter((u) => (u.vendor ?? 'claude') === vendorFilter),
  );

  async function handleResetHealth(id?: number): Promise<void> {
    if (actionBusy) return;
    actionBusy = true;
    feedback = null;
    actionErr = null;
    try {
      const count = await acctUsageStore.resetProxyHealth(id);
      feedback = t('已重置 {count} 个上游熔断状态', { count });
    } catch (err) {
      actionErr = err instanceof Error ? err.message : t('重置熔断失败');
    } finally {
      actionBusy = false;
    }
  }

  async function handleTestUpstream(item: ProxyUpstreamItem): Promise<void> {
    if (testingId !== null) return;
    testingId = item.id;
    feedback = null;
    actionErr = null;
    try {
      const res = await acctUsageStore.testProxyUpstream({ id: item.id });
      const formatted = formatProxyTestSummary(res, t);
      testResultById = { ...testResultById, [item.id]: { ok: formatted.ok, summary: formatted.text } };
    } catch (err) {
      const msg = err instanceof Error ? err.message : t('连通性失败');
      testResultById = { ...testResultById, [item.id]: { ok: false, summary: `${t('连通性失败')} · ${msg}` } };
    } finally {
      testingId = null;
    }
  }

  async function handleDelete(item: ProxyUpstreamItem): Promise<void> {
    if (actionBusy) return;
    actionBusy = true;
    feedback = null;
    actionErr = null;
    try {
      await acctUsageStore.deleteProxyUpstream(item.id);
      feedback = t('已删除上游「{name}」', { name: item.name });
    } catch (err) {
      actionErr = err instanceof Error ? err.message : t('删除上游失败');
    } finally {
      actionBusy = false;
    }
  }

  function cbBadgeClass(state?: ProxyCbState): string {
    if (state === 'open') return 'is-err';
    if (state === 'half_open') return 'is-warn';
    return 'is-ok';
  }

  function cbStateLabel(state?: ProxyCbState): string {
    if (state === 'open') return t('已熔断');
    if (state === 'half_open') return t('恢复探测中');
    return t('正常');
  }
</script>

<div class="bf-st-stack" data-testid="proxy-pool-pane">
  <ProxyConfigCard
    onReload={loadPool}
    onFeedback={(m) => (feedback = m)}
    onError={(m) => (actionErr = m)}
    onEnabledChange={(en) => (proxyEnabledUi = en)}
  />

  {#if !proxyEnabledUi}
    {#if acctUsageStore.proxyError}
      <div class="bf-st-err" role="alert" data-testid="proxy-error-banner">
        <span>{acctUsageStore.proxyError}</span>
        <button type="button" class="bf-st-sec" onclick={() => void loadPool()}>{t('重试')}</button>
      </div>
    {/if}
    {#if actionErr}
      <p class="bf-st-err" role="alert" data-testid="proxy-action-error">{actionErr}</p>
    {/if}
    {#if feedback}
      <p class="bf-st-fb" role="status" data-testid="proxy-feedback">{feedback}</p>
    {/if}
  {:else}
    <div class="bf-st-card" data-testid="proxy-upstreams-card">
    <div class="bf-st-row">
      <span class="bf-st-card-title">
        {t('上游通道列表 ({count})', { count: filteredUpstreams.length })}
      </span>
      <div class="bf-pp-acts">
        <button
          type="button"
          class="bf-st-sec"
          data-testid="proxy-health-reset-all-btn"
          disabled={actionBusy}
          onclick={() => void handleResetHealth()}
        >
          {t('一键重置熔断')}
        </button>
        <button
          type="button"
          class="bf-st-pri"
          data-testid="proxy-up-add-btn"
          onclick={() => {
            editingItem = null;
            formOpen = true;
          }}
        >
          {t('+ 新增上游')}
        </button>
      </div>
    </div>

    <div class="bf-pp-tabs" role="tablist" aria-label={t('按厂商筛选上游')}>
      {#each ['all', ...PROXY_ALL_VENDORS] as v (v)}
        <button
          type="button"
          class="bf-pp-tab"
          class:is-active={vendorFilter === v}
          data-testid="proxy-filter-{v}"
          onclick={() => (vendorFilter = v as VendorId | 'all')}
        >
          {#if v !== 'all'}<BrandLogo brand={v} size={13} />{/if}
          <span>{v === 'all' ? t('全部') : getVendorShortName(v)}</span>
        </button>
      {/each}
    </div>

    {#if acctUsageStore.proxyError}
      <div class="bf-st-err" role="alert" data-testid="proxy-error-banner">
        <span>{acctUsageStore.proxyError}</span>
        <button type="button" class="bf-st-sec" onclick={() => void loadPool()}>{t('重试')}</button>
      </div>
    {/if}
    {#if actionErr}
      <p class="bf-st-err" role="alert" data-testid="proxy-action-error">{actionErr}</p>
    {/if}
    {#if feedback}
      <p class="bf-st-fb" role="status" data-testid="proxy-feedback">{feedback}</p>
    {/if}

    {#if acctUsageStore.proxyLoading && !acctUsageStore.proxyLoaded}
      <p class="bf-pp-empty">{t('正在读取聚合代理上游…')}</p>
    {:else if acctUsageStore.proxyLoaded && filteredUpstreams.length === 0}
      <p class="bf-pp-empty" data-testid="proxy-empty-state">
        {t('暂无代理上游，点击「+ 新增上游」配置主备通道。')}
      </p>
    {:else}
      <div class="bf-pp-list" data-testid="proxy-upstream-list">
        {#each filteredUpstreams as item (item.id)}
          {@const cbState = item.cbState ?? (item.healthy ? 'closed' : 'open')}
          <div class="bf-pp-item" data-testid="proxy-up-row-{item.id}">
            <div class="bf-pp-item-top">
              <div class="bf-pp-meta">
                <BrandLogo brand={resolveModelFamilyBrand(item.templateId, item.name, item.vendor ?? item.protocol)} size={14} />
                <span class="bf-st-card-title">{item.name}</span>
                <span class="bf-pp-badge">
                  <BrandLogo brand={item.vendor ?? item.protocol} size={12} />
                  <span>{item.vendor ? getVendorShortName(item.vendor) : item.protocol}</span>
                </span>
                <span class="bf-pp-badge" data-testid="proxy-up-protocol-badge-{item.id}">
                  {formatProxyProtocolBadge(item.protocol, isEn())}
                </span>
                {#if item.templateId}
                  <span class="bf-pp-badge" data-testid="proxy-up-template-badge-{item.id}">
                    {getProxyTemplateById(item.templateId)?.label ?? item.templateId}
                  </span>
                {/if}
                <span class="bf-pp-badge {cbBadgeClass(cbState)}" data-cb-state={cbState}>
                  {cbStateLabel(cbState)}
                </span>
                {#if !item.enabled}<span class="bf-pp-badge">{t('已禁用')}</span>{/if}
                {#if item.hasSecret}<span class="bf-pp-badge">{t('已存密钥')}</span>{/if}
                {#if item.allowSelfSigned}
                  <span class="bf-pp-badge is-warn" data-testid="proxy-up-selfsigned-badge-{item.id}">
                    {t('允许自签证书（仅局域网）')}
                  </span>
                {/if}
              </div>
              <div class="bf-pp-acts">
                <button
                  type="button"
                  class="bf-st-sec"
                  data-testid="proxy-up-test-{item.id}"
                  disabled={testingId === item.id}
                  onclick={() => void handleTestUpstream(item)}
                >
                  {testingId === item.id ? t('连通性测试中…') : t('测试连通性')}
                </button>
                <button
                  type="button"
                  class="bf-st-sec"
                  data-testid="proxy-up-edit-{item.id}"
                  onclick={() => {
                    editingItem = item;
                    formOpen = true;
                  }}
                >
                  {t('编辑')}
                </button>
                <button
                  type="button"
                  class="bf-st-sec"
                  data-testid="proxy-up-reset-{item.id}"
                  disabled={actionBusy}
                  onclick={() => void handleResetHealth(item.id)}
                >
                  {t('重置熔断')}
                </button>
                <button
                  type="button"
                  class="bf-st-sec"
                  data-testid="proxy-up-delete-{item.id}"
                  disabled={actionBusy}
                  onclick={() => void handleDelete(item)}
                >
                  {t('删除')}
                </button>
              </div>
            </div>
            <div class="bf-pp-meta">
              <span class="bf-st-mono">{item.baseUrl}</span>
              <span>{t('认证 {mode}', { mode: item.authMode ?? 'bearer' })}</span>
              <span>
                {t('优先级 {priority} · 权重 {weight}', {
                  priority: item.priority ?? 100,
                  weight: item.weight ?? 100,
                })}
              </span>
              <span>
                {t('成功 {ok} / 失败 {fail} · 连败 {consec}', {
                  ok: item.okCount ?? 0,
                  fail: item.failCount ?? 0,
                  consec: item.consecFails ?? 0,
                })}
              </span>
              {#if item.modelMap && Object.keys(item.modelMap).length > 0}
                <span>{t('映射 {count} 项', { count: Object.keys(item.modelMap).length })}</span>
              {/if}
            </div>
            {#if testResultById[item.id]}
              <p
                class={testResultById[item.id].ok ? 'bf-st-fb' : 'bf-st-err'}
                role="status"
                data-testid="proxy-up-test-res-{item.id}"
              >
                {testResultById[item.id].summary}
              </p>
            {/if}
            {#if item.modelMapError}
              <p class="bf-st-err" role="alert" data-testid="proxy-up-map-err-{item.id}">
                {item.modelMapError}
              </p>
            {/if}
          </div>
        {/each}
      </div>
    {/if}
  </div>
  {/if}
</div>

<ProxyUpstreamForm
  open={formOpen}
  editing={editingItem}
  defaultVendor={activeVendor}
  onClose={() => (formOpen = false)}
  onSaved={() => (feedback = t('代理上游已保存'))}
/>

<style>
  .bf-pp-tab, .bf-pp-badge { display: inline-flex; align-items: center; gap: 5px; }
  .bf-pp-meta { align-items: center; }
</style>

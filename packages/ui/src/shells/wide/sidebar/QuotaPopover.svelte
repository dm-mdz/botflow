<script lang="ts">
  import { untrack } from 'svelte';
  import './quota_popover.css';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { overlayGate } from '../../../bindings/overlay_gate.svelte';
  import {
    attachPopoverDismiss,
    createQuotaPanelController,
    QuotaChannelCard,
    QuotaHostSwitcher,
    UiIcon,
  } from '../../../components/common';

  interface Props {
    open?: boolean;
    triggerEl?: HTMLElement | null;
    onClose?: () => void;
    onOpenUsage?: () => void;
    onOpenSettings?: () => void;
  }

  let {
    open = false,
    triggerEl = null,
    onClose = () => undefined,
    onOpenUsage = () => undefined,
    onOpenSettings = () => undefined,
  }: Props = $props();

  let popEl: HTMLDivElement | undefined = $state();
  let anchorLeft = $state<number | null>(null);
  let anchorBottom = $state<number | null>(null);

  const quota = createQuotaPanelController({ isOpen: () => open });

  function syncAnchorPosition(): void {
    if (!triggerEl || typeof window === 'undefined') {
      anchorLeft = null;
      anchorBottom = null;
      return;
    }
    const btnRect = triggerEl.getBoundingClientRect();
    if (btnRect.width === 0 && btnRect.height === 0) {
      anchorLeft = null;
      anchorBottom = null;
      return;
    }
    const railRect = triggerEl.closest('.bf-rail')?.getBoundingClientRect() ?? btnRect;
    const vw = window.innerWidth || 1280;
    const vh = window.innerHeight || 800;
    const popW = popEl?.getBoundingClientRect().width || 268;
    const pad = 8;
    const gap = 4;
    const isRightRail = railRect.left > vw / 2;
    const rawLeft = isRightRail ? railRect.left - popW - gap : railRect.right + gap;
    anchorLeft = Math.max(pad, Math.min(rawLeft, vw - popW - pad));
    anchorBottom = Math.max(pad, Math.min(vh - btnRect.bottom, vh - 120));
  }

  $effect(() => {
    if (!open) return;
    untrack(() => {
      syncAnchorPosition();
      queueMicrotask(syncAnchorPosition);
    });
    const scrollHost = triggerEl?.closest('.bf-rail-scroll') ?? null;
    window.addEventListener('resize', syncAnchorPosition);
    scrollHost?.addEventListener('scroll', syncAnchorPosition, { passive: true });
    const release = overlayGate.acquire('popover:quota');
    const detach = attachPopoverDismiss({
      id: 'quota-popover',
      getInsideElements: () => [popEl, triggerEl],
      onClose,
    });
    return () => {
      window.removeEventListener('resize', syncAnchorPosition);
      scrollHost?.removeEventListener('scroll', syncAnchorPosition);
      detach();
      release();
    };
  });
</script>

{#if open}
  <div
    bind:this={popEl}
    class="bf-pop"
    style:left={anchorLeft !== null ? `${anchorLeft}px` : undefined}
    style:bottom={anchorBottom !== null ? `${anchorBottom}px` : undefined}
    role="dialog"
    aria-label={t('账号额度状态')}
    data-testid="quota-popover"
  >
    <div class="bf-pop-head">
      <span class="bf-pop-title">{t('账号额度')}</span>
      <div class="bf-pop-right">
        {#if quota.refreshing}
          <span class="bf-pop-syncing" role="status" data-testid="quota-syncing-indicator">{t('更新中…')}</span>
        {/if}
        <button
          type="button"
          class="bf-pop-ref"
          class:is-refreshing={quota.refreshing}
          aria-label={quota.isNodeOffline
            ? (isEn() ? 'Target host offline, cannot refresh' : '目标主机离线，无法刷新')
            : t('刷新额度')}
          aria-busy={quota.refreshing ? 'true' : 'false'}
          data-testid="quota-refresh-btn"
          disabled={quota.refreshing || quota.isNodeOffline}
          onclick={() => void quota.refreshQuotas(true)}
        >
          <span class="bf-pop-ref-ico" class:is-spinning={quota.refreshing}>
            <UiIcon name="refresh" size={13.5} />
          </span>
        </button>
      </div>
    </div>

    <QuotaHostSwitcher
      desktopNodes={quota.desktopNodes}
      selectedNode={quota.selectedNode}
      activeDeviceId={quota.activeDeviceId}
      showHostSwitcher={quota.showHostSwitcher}
      localHostPill={quota.localHostPill}
      hostMenuOpen={quota.hostMenuOpen}
      onToggleMenu={quota.toggleHostMenu}
      onSelectHost={quota.selectHost}
    />

    {#if quota.refreshFeedback}
      <div
        class="bf-qp-refresh-feedback"
        class:is-warn={quota.refreshFeedback.kind === 'throttled' || quota.refreshFeedback.kind === 'offline'}
        class:is-ok={quota.refreshFeedback.kind === 'refreshed'}
        role="status"
        aria-live="polite"
        data-testid="quota-refresh-feedback"
        data-feedback-kind={quota.refreshFeedback.kind}
      >
        {quota.refreshFeedback.text}
      </div>
    {/if}

    {#if quota.isTargetOffline}
      <div class="bf-qp-offline-banner" role="status" data-testid="quota-host-offline-banner">
        {quota.visibleEntries.length > 0
          ? (isEn() ? 'Host offline · showing last cached snapshot' : '主机已离线 · 显示上次缓存快照')
          : (isEn() ? 'Target host offline, live quota unavailable' : '目标主机离线，暂无法获取实时额度')}
      </div>
    {/if}

    {#if quota.providers.length === 0}
      <div class="bf-pop-empty">
        <p>{t('暂未连接模型账号，登录工具或添加 Key 后可查看实时额度。')}</p>
        <button type="button" class="bf-cfg-btn" onclick={() => { onClose(); onOpenSettings(); }}>
          {t('前往配置账号')}
        </button>
      </div>
    {:else if quota.visibleEntries.length === 0}
      <div class="bf-pop-empty" data-testid="quota-idle-empty">
        <p>{t('已登录通道暂无配额数据或消耗，开始对话后自动展示。')}</p>
      </div>
    {:else}
      <div class="bf-qp-list">
        {#each quota.visibleEntries as entry (entry.prov.id)}
          <QuotaChannelCard
            prov={entry.prov}
            vendorQuota={entry.vendorQuota}
            usage={entry.usage}
            probing={entry.probing}
            failed={entry.failed}
            budgetLimitUsd={quota.budgetLimitUsd}
            controlOnly={quota.controlOnly}
          />
        {/each}
      </div>
    {/if}

    <div class="bf-pop-foot">
      <button type="button" class="bf-link-btn" data-testid="quota-manage-usage-btn" onclick={() => (onClose(), onOpenUsage())}>
        {t('用量')}
      </button>
      <button type="button" class="bf-link-btn" data-testid="quota-manage-accounts-btn" onclick={() => (onClose(), onOpenSettings())}>
        {t('管理账号 ›')}
      </button>
    </div>
  </div>
{/if}

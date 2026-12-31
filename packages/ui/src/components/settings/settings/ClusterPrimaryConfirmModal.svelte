<script lang="ts">
  import { untrack } from 'svelte';
  import { t } from '../../../lib/i18n/index.svelte';
  import {
    clusterStore,
    formatDeviceLabel,
    isCurrentPrimaryNodeOnline,
    type ClusterNode,
    type PrimarySwitchResult,
  } from '../../../bindings/cluster.svelte';
  import { ModalShell } from '../../common';

  interface Props {
    open: boolean;
    targetNode: ClusterNode | null;
    primaryUnreachableBannerVisible?: boolean;
    onClose: () => void;
    onCompleted?: (res: PrimarySwitchResult) => void;
  }

  let {
    open,
    targetNode,
    primaryUnreachableBannerVisible = false,
    onClose,
    onCompleted,
  }: Props = $props();

  let submitting = $state(false);
  let forceUpgrade = $state(false);
  let modalError = $state<string | null>(null);
  let modalNotice = $state<string | null>(null);

  const primaryOnline = $derived(
    !primaryUnreachableBannerVisible &&
      isCurrentPrimaryNodeOnline(clusterStore.nodes, clusterStore.status),
  );
  const useForceMode = $derived(forceUpgrade || !primaryOnline);
  const targetLabel = $derived(
    targetNode ? formatDeviceLabel(targetNode.deviceId, targetNode) : '',
  );

  $effect(() => {
    if (!open || !targetNode) {
      untrack(() => { submitting = false; });
      untrack(() => { forceUpgrade = false; });
      untrack(() => { modalError = null; });
      untrack(() => { modalNotice = null; });
    }
  });

  async function runSwitch(explicitForce?: boolean): Promise<void> {
    if (!targetNode || submitting) return;
    submitting = true;
    modalError = null;
    modalNotice = null;
    try {
      const res = await clusterStore.switchPrimaryDevice(targetNode.deviceId, {
        force: explicitForce ?? useForceMode,
        primaryUnreachableBannerVisible,
      });
      onCompleted?.(res);
      if (res.ok) {
        if (res.pending) {
          modalNotice = res.notice ?? t('已发起平滑切主，等待数据冲刷完成…');
        }
        onClose();
        return;
      }
      if (res.canUpgradeForce) {
        forceUpgrade = true;
      }
      modalError = res.error ?? t('切换主设备失败');
    } finally {
      submitting = false;
    }
  }
</script>

<ModalShell
  {open}
  title={useForceMode ? t('强制接管设为主设备') : t('确认切换主设备')}
  overlayId="cluster-primary-confirm"
  onClose={() => {
    if (!submitting) onClose();
  }}
>
  <div class="bf-pri-m" data-testid="cluster-primary-confirm-modal">
    <div class="bf-pri-m-head">
      <h3>{useForceMode ? t('强制接管设为主设备') : t('确认切换主设备')}</h3>
    </div>

    <p class="bf-pri-m-desc" data-testid="cluster-primary-confirm-desc">
      {#if useForceMode}
        {t(
          '当前主设备已离线，确认由「{target}」强制接管成为新的集群主设备？这会推进集群纪元并接管数据写入与跨机同步。',
          { target: targetLabel },
        )}
      {:else}
        {t(
          '确认将「{target}」设为集群主设备？这会切换全集群数据写入与同步主机，并通知手机端改连新主机（不影响各 Bot 已绑定的执行电脑）。',
          { target: targetLabel },
        )}
      {/if}
    </p>

    {#if modalError}
      <p class="bf-pri-m-err" role="alert" data-testid="cluster-primary-confirm-err">{modalError}</p>
    {/if}
    {#if modalNotice}
      <p class="bf-pri-m-note" role="status" data-testid="cluster-primary-confirm-note">{modalNotice}</p>
    {/if}

    <div class="bf-pri-m-foot">
      <button
        type="button"
        class="bf-pri-btn"
        disabled={submitting}
        data-testid="cluster-primary-cancel-btn"
        onclick={onClose}
      >
        {t('取消')}
      </button>
      {#if forceUpgrade}
        <button
          type="button"
          class="bf-pri-btn is-danger"
          disabled={submitting}
          data-testid="cluster-primary-upgrade-force-btn"
          onclick={() => void runSwitch(true)}
        >
          {submitting ? t('切主中…') : t('强制接管设为主设备')}
        </button>
      {:else}
        <button
          type="button"
          class="bf-pri-btn"
          class:is-danger={useForceMode}
          class:is-accent={!useForceMode}
          disabled={submitting}
          data-testid="cluster-primary-confirm-btn"
          onclick={() => void runSwitch(useForceMode)}
        >
          {submitting
            ? t('切主中…')
            : useForceMode
              ? t('强制接管设为主设备')
              : t('确认切换主设备')}
        </button>
      {/if}
    </div>
  </div>
</ModalShell>

<style>
  .bf-pri-m {
    padding: 18px 20px 16px;
    display: flex;
    flex-direction: column;
    gap: 12px;
  }
  .bf-pri-m-head h3 {
    margin: 0;
    font-size: var(--bf-st-fs-title, 0.94rem);
    font-weight: 600;
    color: var(--color-text-primary);
  }
  .bf-pri-m-desc {
    margin: 0;
    font-size: var(--bf-st-fs-body, 0.8125rem);
    line-height: 1.5;
    color: var(--color-text-secondary);
  }
  .bf-pri-m-err {
    margin: 0;
    padding: 7px 10px;
    border-radius: var(--radius-sm);
    background: color-mix(in srgb, var(--color-danger) 12%, transparent);
    color: var(--color-danger);
    font-size: var(--bf-st-fs-body, 0.8125rem);
  }
  .bf-pri-m-note {
    margin: 0;
    padding: 7px 10px;
    border-radius: var(--radius-sm);
    background: var(--color-accent-subtle);
    color: var(--color-accent);
    font-size: var(--bf-st-fs-body, 0.8125rem);
  }
  .bf-pri-m-foot {
    display: flex;
    justify-content: flex-end;
    gap: 8px;
    margin-top: 4px;
  }
  .bf-pri-btn {
    min-height: 32px;
    padding: 0 14px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
    color: var(--color-text-primary);
    font-size: var(--bf-st-fs-body, 0.8125rem);
    font-weight: 500;
    cursor: pointer;
  }
  .bf-pri-btn.is-accent {
    border-color: var(--color-accent);
    background: var(--color-accent);
    color: var(--color-text-inverse);
  }
  .bf-pri-btn.is-danger {
    border-color: var(--color-danger);
    background: var(--color-danger);
    color: var(--color-text-inverse);
  }
  .bf-pri-btn:disabled {
    opacity: 0.55;
    cursor: not-allowed;
  }
</style>

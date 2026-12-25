<script lang="ts">
  import { BF_ERRORS } from '../../gen/rpc.gen';
  import { t } from '../../lib/i18n/index.svelte';
  import { RpcError } from '../../rpc/client';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';

  interface Props {
    worker: BotItem;
    onWoken?: (bot: BotItem) => void;
  }

  let { worker, onWoken }: Props = $props();

  let waking = $state(false);
  let errorMsg = $state<string | null>(null);
  let lastWorkerId = 0;

  $effect(() => {
    if (worker.id !== lastWorkerId) {
      lastWorkerId = worker.id;
      errorMsg = null;
      waking = false;
    }
  });

  async function handleWake(): Promise<void> {
    if (waking) return;
    waking = true;
    errorMsg = null;
    try {
      const woken = await workspaceStore.wakeWorker(worker.id);
      onWoken?.(woken);
    } catch (err) {
      errorMsg =
        err instanceof RpcError && err.code === BF_ERRORS.BF_CHAT_E_WORKER_QUOTA
          ? t('当前项目活跃临时分身已达上限 7 个，请先收缩其他分身后再唤醒')
          : err instanceof Error && err.message
            ? err.message
            : t('重新唤醒失败');
    } finally {
      waking = false;
    }
  }
</script>

<div class="bf-retired-banner" role="status" data-testid="chat-retired-worker-banner">
  <div class="bf-retired-banner-row">
    <span class="bf-retired-banner-ico" aria-hidden="true">
      <UiIcon name="archive" size={15} />
    </span>
    <span class="bf-retired-banner-text">
      {t('该临时分身已归档收缩，当前为只读回看模式（完整聊天记录已保留）')}
    </span>
    <button
      type="button"
      class="bf-retired-wake-btn"
      disabled={waking}
      data-testid="chat-retired-worker-wake-btn"
      onclick={() => void handleWake()}
    >
      {waking ? t('处理中…') : t('重新唤醒')}
    </button>
  </div>
  {#if errorMsg}
    <div class="bf-retired-banner-err" role="alert" data-testid="chat-retired-worker-error">
      {errorMsg}
    </div>
  {/if}
</div>

<style>
  .bf-retired-banner {
    margin: var(--space-2) var(--space-6) var(--space-4);
    padding: 10px 14px;
    border-radius: var(--radius-md);
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    display: flex;
    flex-direction: column;
    gap: 6px;
  }
  .bf-retired-banner-row {
    display: flex;
    align-items: center;
    gap: 8px;
  }
  .bf-retired-banner-ico {
    color: var(--color-text-muted);
    display: inline-flex;
    align-items: center;
    flex-shrink: 0;
  }
  .bf-retired-banner-text {
    flex: 1;
    min-width: 0;
    font-size: 0.8rem;
    color: var(--color-text-secondary);
  }
  .bf-retired-wake-btn {
    flex-shrink: 0;
    padding: 4px 12px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-accent);
    background: var(--color-surface-card);
    color: var(--color-accent);
    font-size: 0.78rem;
    font-weight: 500;
    cursor: pointer;
  }
  .bf-retired-wake-btn:hover:not(:disabled) {
    background: var(--color-accent-subtle);
  }
  .bf-retired-wake-btn:disabled {
    opacity: 0.6;
    cursor: not-allowed;
  }
  .bf-retired-banner-err {
    font-size: 0.76rem;
    color: var(--color-danger);
    padding-left: 23px;
  }
</style>

<script lang="ts">
  import type { ExecDeviceBusyChoice } from '../../../bindings/cluster.svelte';
  import { isEn, t } from '../../../lib/i18n/index.svelte';

  interface Props {
    botName: string;
    targetName: string;
    busy?: boolean;
    onChoose: (choice: ExecDeviceBusyChoice) => void;
  }

  let { botName, targetName, busy = false, onChoose }: Props = $props();
</script>

<div
  class="bf-bm-busy-confirm"
  role="region"
  aria-label={isEn() ? 'Confirm busy bot execution device switch' : '运行中 Bot 切换工作设备确认'}
  data-testid="settings-exec-switch-busy-confirm"
>
  <p class="bf-bm-busy-text">
    {isEn()
      ? `"${botName}" is currently running. Choose how to switch to "${targetName}":`
      : `「${botName}」正在执行任务，切换至「${targetName}」前请选择处理方式：`}
  </p>
  <div class="bf-bm-busy-actions">
    <button
      type="button"
      class="bf-bm-busy-btn"
      data-testid="settings-exec-switch-choice-cancel"
      disabled={busy}
      onclick={() => onChoose('cancel')}
    >
      {t('取消')}
    </button>
    <button
      type="button"
      class="bf-bm-busy-btn"
      data-testid="settings-exec-switch-choice-reject"
      disabled={busy}
      onclick={() => onChoose('reject')}
    >
      {isEn() ? 'Idle Only (Reject)' : '仅空闲切换'}
    </button>
    <button
      type="button"
      class="bf-bm-busy-btn is-primary"
      data-testid="settings-exec-switch-choice-wait_idle"
      disabled={busy}
      onclick={() => onChoose('wait_idle')}
    >
      {isEn() ? 'Wait Until Idle' : '本轮后切换'}
    </button>
    <button
      type="button"
      class="bf-bm-busy-btn is-danger"
      data-testid="settings-exec-switch-choice-stop_now"
      disabled={busy}
      onclick={() => onChoose('stop_now')}
    >
      {isEn() ? 'Stop Now & Switch' : '立即中止并切换'}
    </button>
  </div>
</div>

<style>
  .bf-bm-busy-confirm {
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
    padding: 10px 12px;
    border-radius: var(--radius-md);
    background: var(--color-warning-subtle);
    border: 1px solid var(--color-warning);
  }

  .bf-bm-busy-text {
    margin: 0;
    font-size: var(--text-sm);
    color: var(--color-text-primary);
  }

  .bf-bm-busy-actions {
    display: flex;
    flex-wrap: wrap;
    gap: 8px;
  }

  .bf-bm-busy-btn {
    padding: 5px 10px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-strong);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-size: var(--text-xs);
    cursor: pointer;
  }

  .bf-bm-busy-btn.is-primary {
    border-color: var(--color-accent);
    background: var(--color-accent-subtle);
    color: var(--color-accent);
  }

  .bf-bm-busy-btn.is-danger {
    border-color: var(--color-danger);
    background: var(--color-danger-subtle);
    color: var(--color-danger);
  }

  .bf-bm-busy-btn:disabled {
    opacity: 0.6;
    cursor: not-allowed;
  }
</style>

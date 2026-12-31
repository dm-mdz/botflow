<script lang="ts">
  import { isEn } from '../../lib/i18n/index.svelte';
  import { controlPrimaryRedirector } from '../../bindings/control_primary_redirector.svelte';
  import UiIcon from './UiIcon.svelte';

  interface Props {
    notice?: string | null;
    onDismiss?: () => void;
  }

  let { notice, onDismiss }: Props = $props();

  const message = $derived(
    notice !== undefined ? notice : controlPrimaryRedirector.redirectNotice,
  );

  function handleDismiss(): void {
    if (onDismiss) {
      onDismiss();
      return;
    }
    controlPrimaryRedirector.clearNotice();
  }
</script>

{#if message}
  <div class="bf-xd-toast" role="status" aria-live="polite" data-testid="cross-device-toast">
    <span class="bf-xd-ico" aria-hidden="true">
      <UiIcon name="monitor" size={14} />
    </span>
    <span class="bf-xd-msg" data-testid="cross-device-toast-msg">{message}</span>
    <button
      type="button"
      class="bf-xd-x"
      aria-label={isEn() ? 'Dismiss device notice' : '关闭跨设备通知'}
      data-testid="cross-device-toast-dismiss"
      onclick={handleDismiss}
    >
      <UiIcon name="x" size={12} />
    </button>
  </div>
{/if}

<style>
  .bf-xd-toast {
    position: fixed;
    right: 16px;
    bottom: 16px;
    z-index: var(--z-toast);
    display: inline-flex;
    align-items: center;
    gap: 8px;
    max-width: min(420px, calc(100vw - 32px));
    padding: 8px 12px;
    border-radius: var(--radius-md);
    border: 1px solid var(--color-border-strong);
    background: var(--color-surface-elevated);
    color: var(--color-text-primary);
    box-shadow: var(--shadow-md);
    font-size: 0.78rem;
  }
  .bf-xd-ico {
    display: inline-flex;
    color: var(--color-accent);
    flex-shrink: 0;
  }
  .bf-xd-msg {
    flex: 1 1 auto;
    min-width: 0;
    line-height: 1.35;
  }
  .bf-xd-x {
    display: inline-flex;
    align-items: center;
    justify-content: center;
    width: 22px;
    height: 22px;
    border: none;
    border-radius: var(--radius-sm);
    background: transparent;
    color: var(--color-text-muted);
    cursor: pointer;
    flex-shrink: 0;
  }
  /* BF-899: Lift toast cleanly above 2+1+2 CompactBottomDock on portrait mobile */
  :global([data-shell-mode='phone_portrait']) .bf-xd-toast {
    left: 14px;
    right: 14px;
    bottom: calc(var(--ph-dock-h, 58px) + var(--bf-safe-bottom, 0px) + 16px);
    max-width: none;
  }
  @media (max-width: 640px) {
    .bf-xd-toast {
      left: 14px;
      right: 14px;
      bottom: calc(var(--ph-dock-h, 58px) + var(--bf-safe-bottom, 0px) + 16px);
      max-width: none;
    }
  }
</style>

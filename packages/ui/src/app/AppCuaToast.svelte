<script lang="ts">
  import './app_cua_toast.css';
  import { t } from '../lib/i18n/index.svelte';
  import { cuaSidecarStore } from '../bindings/cua_sidecar.svelte';
  import { UiIcon } from '../components/common';

  $effect(() => {
    const toast = cuaSidecarStore.lastPreemptToast;
    if (!toast) return;
    const timer = setTimeout(() => {
      if (cuaSidecarStore.lastPreemptToast === toast) cuaSidecarStore.dismissPreemptToast();
    }, 8000);
    return () => clearTimeout(timer);
  });
</script>

{#if cuaSidecarStore.lastPreemptToast}
  <div class="bf-cua-preempt-toast" role="status" aria-live="polite" data-testid="cua-preempt-toast">
    <UiIcon name="shield" size={14} />
    <span class="bf-cua-preempt-msg">{cuaSidecarStore.lastPreemptToast.message}</span>
    <button
      type="button"
      class="bf-cua-preempt-x"
      aria-label={t('关闭')}
      data-testid="cua-preempt-toast-close"
      onclick={() => cuaSidecarStore.dismissPreemptToast()}
    >
      <UiIcon name="x" size={12} />
    </button>
  </div>
{/if}

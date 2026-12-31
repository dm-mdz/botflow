<script lang="ts">
  import { untrack } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { prefsStore } from '../../bindings/prefs.svelte';

  let toast = $state<string | null>(null);
  let timer: ReturnType<typeof setTimeout> | null = null;
  let lastZoom = untrack(() => prefsStore.zoomFactor);

  $effect(() => {
    const cur = prefsStore.zoomFactor;
    if (cur === lastZoom) return;
    lastZoom = cur;
    untrack(() => { toast = `${t('缩放')} ${Math.round(cur * 100)}%`; });
    if (timer) clearTimeout(timer);
    timer = setTimeout(() => {
      toast = null;
      timer = null;
    }, 1200);
  });

  $effect(() => () => {
    if (timer) clearTimeout(timer);
  });
</script>

{#if toast}
  <div class="bf-font-toast" role="status" data-testid="font-size-toast">{toast}</div>
{/if}

<style>
  .bf-font-toast {
    position: fixed;
    right: 20px;
    bottom: 20px;
    z-index: var(--z-toast);
    padding: 6px 12px;
    border-radius: var(--radius-pill);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    box-shadow: var(--shadow-float);
    font-size: 0.78rem;
    color: var(--color-text-primary);
    pointer-events: none;
  }
</style>

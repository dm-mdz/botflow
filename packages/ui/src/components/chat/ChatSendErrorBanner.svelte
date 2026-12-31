<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../app/host_platform_adapter';
  import { clusterStore } from '../../bindings/cluster.svelte';
  import { controlPrimaryRedirector } from '../../bindings/control_primary_redirector.svelte';
  import { routerStore } from '../../bindings/router.svelte';

  interface Props {
    sendError: string | null;
    primaryUnreachable: boolean;
    onRecovered: () => void;
  }

  let { sendError, primaryUnreachable, onRecovered }: Props = $props();

  async function handleSwitchPrimaryAction(): Promise<void> {
    const ok = await controlPrimaryRedirector.triggerUrgentRedirect('manual_btn');
    if (ok) {
      onRecovered();
    } else if (isControlOnlyHost()) {
      routerStore.openPairGuide();
    }
  }
</script>

{#if sendError}
  <div class="bf-err" role="alert">
    <span>{sendError}</span>
    {#if primaryUnreachable}
      <span class="bf-err-acts">
        {#if isControlOnlyHost()}
          <button
            type="button"
            class="bf-err-btn"
            data-testid="composer-switch-primary-btn"
            onclick={() => void handleSwitchPrimaryAction()}
          >
            {t('切回主设备')}
          </button>
        {:else}
          <button
            type="button"
            class="bf-err-btn"
            data-testid="composer-resync-primary-btn"
            onclick={() => void clusterStore.refreshCluster()}
          >
            {t('重新同步')}
          </button>
        {/if}
        <button
          type="button"
          class="bf-err-btn"
          data-testid="composer-open-primary-settings-btn"
          onclick={() => routerStore.openSettings('devices')}
        >
          {t('主设备管理')}
        </button>
      </span>
    {/if}
  </div>
{:else if controlPrimaryRedirector.redirectNotice}
  <div class="bf-err is-info" role="status" data-testid="chat-primary-redirect-notice">
    {controlPrimaryRedirector.redirectNotice}
  </div>
{/if}

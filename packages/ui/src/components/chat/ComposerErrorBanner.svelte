<script lang="ts">
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { isControlOnlyUiHost } from '../../bindings/actions/chat_rpc_actions';
  import { clusterStore } from '../../bindings/cluster.svelte';
  import { routerStore } from '../../bindings/router.svelte';

  interface Props {
    composerError: string | null;
    composerPrimaryUnreachable: boolean;
    composerHint: string | null;
    isBotBusyOtherConv: boolean;
    onSwitchPrimary: () => void;
  }

  let {
    composerError,
    composerPrimaryUnreachable,
    composerHint,
    isBotBusyOtherConv,
    onSwitchPrimary,
  }: Props = $props();
</script>

{#if composerError}
  <div class="bf-cp-err" role="alert">
    <span>{composerError}</span>
    {#if composerPrimaryUnreachable}
      <span class="bf-cp-err-acts">
        {#if isControlOnlyUiHost()}
          <button
            type="button"
            class="bf-cp-err-btn"
            data-testid="composer-switch-primary-btn"
            onclick={onSwitchPrimary}
          >
            {t('切回主设备')}
          </button>
        {:else}
          <button
            type="button"
            class="bf-cp-err-btn"
            data-testid="composer-resync-primary-btn"
            onclick={() => void clusterStore.refreshCluster()}
          >
            {t('重新同步')}
          </button>
        {/if}
        <button
          type="button"
          class="bf-cp-err-btn"
          data-testid="composer-open-primary-settings-btn"
          onclick={() => routerStore.openSettings('devices')}
        >
          {t('主设备管理')}
        </button>
      </span>
    {/if}
  </div>
{:else if composerHint}
  <div class="bf-cp-hint" role="status">{composerHint}</div>
{:else if isBotBusyOtherConv}
  <div class="bf-cp-hint" role="status" data-testid="composer-busy-other-conv-hint">
    {isEn()
      ? 'Bot is busy in another conversation — queue or send to interrupt'
      : '当前 Bot 正在其他会话中执行，可排队等待或直接发送打断'}
  </div>
{/if}

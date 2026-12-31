<script lang="ts">
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { REMOTE_CONTROL_ENABLE_CMD, type RemotePhase } from './takeover_surface_helpers';

  interface Props {
    phase: RemotePhase;
    isLocalOrEmptyTarget: boolean;
    controlOnly: boolean;
    lastError: string | null;
    policyDisabled: boolean;
    cliCopied: boolean;
    targetDisplayName: string;
    onCopyEnableCommand: () => void;
    onReconnect: () => void;
  }

  let {
    phase,
    isLocalOrEmptyTarget,
    controlOnly,
    lastError,
    policyDisabled,
    cliCopied,
    targetDisplayName,
    onCopyEnableCommand,
    onReconnect,
  }: Props = $props();
</script>

<div class="bf-tk-overlay" data-testid="takeover-state-overlay">
  {#if isLocalOrEmptyTarget}
    <p class="bf-tk-local-empty" data-testid="takeover-local-empty-notice">
      {controlOnly
        ? t('当前暂无可远程连接的在线电脑')
        : t('当前暂无可远程连接的其他设备（本机无需远程控制自己）')}
    </p>
  {:else if phase === 'error'}
    <p class="bf-st-err" role="alert" data-testid="takeover-error-msg">
      {lastError ?? '远控建连失败'}
    </p>
    {#if policyDisabled}
      <code class="bf-tk-cli-cmd" data-testid="takeover-cli-cmd">{REMOTE_CONTROL_ENABLE_CMD}</code>
    {/if}
    <div class="bf-pp-acts">
      {#if policyDisabled}
        <button type="button" class="bf-st-pri" data-testid="takeover-copy-cli-btn" onclick={onCopyEnableCommand}>
          {cliCopied ? t('已复制') : isEn() ? 'Copy Command' : '复制命令'}
        </button>
      {/if}
      <button
        type="button"
        class={policyDisabled ? 'bf-st-sec' : 'bf-st-pri'}
        data-testid="takeover-overlay-reconnect-btn"
        onclick={onReconnect}
      >
        重新连接
      </button>
    </div>
  {:else if phase === 'disconnected'}
    <p data-testid="takeover-disconnected-banner">远控已断开</p>
    <button type="button" class="bf-st-pri" data-testid="takeover-overlay-reconnect-btn" onclick={onReconnect}>
      重新连接
    </button>
  {:else if phase === 'stopping'}
    <p>正在结束远程控制…</p>
  {:else}
    <p>正在连接 {targetDisplayName}…</p>
  {/if}
</div>

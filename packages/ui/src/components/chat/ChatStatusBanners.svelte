<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { mcpNoticeStore } from '../../bindings/mcp_notice.svelte';

  let {
    convId,
    actionNotice,
    vendorNotice,
    onRestartEngine,
    onDismissNotice,
  }: {
    convId: number;
    actionNotice: string | null;
    vendorNotice: string | null;
    onRestartEngine: () => void;
    onDismissNotice: () => void;
  } = $props();
</script>

{#if mcpNoticeStore.dirty && convId > 0}
  <div class="bf-notice" role="status" data-testid="chat-mcp-updated-notice">
    <span>{t('MCP 配置已更新，新会话或点击重启引擎生效')}</span>
    <button
      type="button"
      class="bf-x"
      data-testid="chat-mcp-restart-btn"
      onclick={() => {
        mcpNoticeStore.dismiss();
        onRestartEngine();
      }}
    >
      {t('重启引擎')}
    </button>
    <button type="button" class="bf-x" aria-label="关闭提示" onclick={() => mcpNoticeStore.dismiss()}>×</button>
  </div>
{/if}

{#if actionNotice || vendorNotice}
  <div class="bf-notice" role="status">
    <span>{actionNotice || vendorNotice}</span>
    <button type="button" class="bf-x" aria-label="关闭提示" onclick={onDismissNotice}>×</button>
  </div>
{/if}

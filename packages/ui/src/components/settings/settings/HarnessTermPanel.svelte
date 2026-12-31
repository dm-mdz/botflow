<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import { getVendorDisplayName } from '../../../lib/vendor_connection';
  import { BrandLogo } from '../../common';

  interface Props {
    activeTermId: number | null;
    activeTermVendor: string | null;
    activeTermMode: 'install' | 'login';
    termOutput: string;
    termErr: string | null;
    termBusy: boolean;
    onRefreshHistory: () => void;
    onCloseTerm: () => void;
  }

  let {
    activeTermId,
    activeTermVendor,
    activeTermMode,
    termOutput,
    termErr,
    termBusy,
    onRefreshHistory,
    onCloseTerm,
  }: Props = $props();
</script>

{#if activeTermId || termErr}
  <div class="bf-st-card" data-testid="harness-term-panel">
    <div class="bf-st-row">
      <strong class="bf-st-lbl bf-ht-term-title">
        {#if activeTermVendor}
          <BrandLogo brand={activeTermVendor} size={14} />
        {/if}
        <span>
          {activeTermMode === 'login' ? t('内置登录终端') : t('内置安装终端')}{activeTermVendor
            ? ` · ${getVendorDisplayName(activeTermVendor)}`
            : ''}
        </span>
      </strong>
      <div class="bf-pp-acts">
        {#if activeTermId}
          <button type="button" class="bf-st-sec" data-testid="harness-term-history-btn" disabled={termBusy} onclick={onRefreshHistory}>
            {t('刷新输出')}
          </button>
          <button type="button" class="bf-st-sec" data-testid="harness-term-close-btn" onclick={onCloseTerm}>
            {t('关闭终端')}
          </button>
        {/if}
      </div>
    </div>
    {#if termErr}
      <p class="bf-st-err" role="alert" data-testid="harness-term-error">{termErr}</p>
    {/if}
    {#if activeTermId}
      <pre class="bf-ht-out" data-testid="harness-term-output">{termOutput ||
          (activeTermMode === 'login'
            ? t('已发送登录命令，请按提示完成登录后点击上方「重新检测」…')
            : t('已发送安装命令，等待终端输出…（完成后请点击上方「重新检测」）'))}</pre>
    {/if}
  </div>
{/if}

<style>
  .bf-ht-term-title { display: inline-flex; align-items: center; gap: 6px; }
</style>

<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import { attachPopoverDismiss } from '../../common';

  interface Props {
    batchOpen: boolean;
    onToggleBatch: () => void;
    onImportFile: (ev: Event) => void;
    onDownloadTemplate: () => void;
  }

  let { batchOpen, onToggleBatch, onImportFile, onDownloadTemplate }: Props = $props();
  let moreMenuOpen = $state(false);
  let moreMenuEl: HTMLDivElement | undefined = $state();
  let importFileEl: HTMLInputElement | undefined = $state();

  $effect(() => {
    if (!moreMenuOpen) return;
    return attachPopoverDismiss({
      id: 'bot-model-more-menu',
      getInsideElements: () => [moreMenuEl],
      onClose: () => (moreMenuOpen = false),
    });
  });
</script>

<div class="bf-bm-top-actions" data-testid="bot-model-toolbar">
  <button
    type="button"
    class="bf-st-sec bf-bm-act-btn"
    data-testid="bot-model-batch-toggle"
    onclick={(ev) => {
      ev.stopPropagation();
      onToggleBatch();
    }}
  >
    {batchOpen ? t('收起批量修改') : t('批量修改')}
  </button>
  <input
    bind:this={importFileEl}
    type="file"
    accept=".json,application/json"
    class="bf-st-hidden"
    onchange={onImportFile}
  />
  <div class="bf-bm-more-wrap" bind:this={moreMenuEl}>
    <button
      type="button"
      class="bf-st-sec bf-bm-act-btn"
      aria-expanded={moreMenuOpen}
      data-testid="bot-model-more-btn"
      onclick={(ev) => {
        ev.stopPropagation();
        moreMenuOpen = !moreMenuOpen;
      }}
    >
      {t('导入 / 模板')}
    </button>
    {#if moreMenuOpen}
      <div class="bf-bm-more-menu" role="menu">
        <button
          type="button"
          role="menuitem"
          onclick={(ev) => {
            ev.stopPropagation();
            moreMenuOpen = false;
            importFileEl?.click();
          }}
        >
          {t('从 JSON 批量导入')}
        </button>
        <button
          type="button"
          role="menuitem"
          onclick={(ev) => {
            ev.stopPropagation();
            moreMenuOpen = false;
            onDownloadTemplate();
          }}
        >
          {t('下载 JSON 模板')}
        </button>
      </div>
    {/if}
  </div>
</div>

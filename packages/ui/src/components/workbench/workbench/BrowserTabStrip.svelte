<script lang="ts">
  import { isEn } from '../../../lib/i18n/index.svelte';
  import type { browserStore } from '../../../bindings/browser_store.svelte';
  import { UiIcon } from '../../common';

  type BrowserTabEntry = ReturnType<typeof browserStore.getTabs>[number];

  interface Props {
    tabs: readonly BrowserTabEntry[];
    activeTabId: string;
    onSwitchTab: (tabId: string) => void;
    onCloseTab: (tabId: string) => void;
    onCreateTab: () => void;
  }

  let { tabs, activeTabId, onSwitchTab, onCloseTab, onCreateTab }: Props = $props();
</script>

<div class="bf-browser-tabs" role="tablist" aria-label={isEn() ? 'Browser tabs' : '浏览器标签页'} data-testid="browser-tab-strip">
  {#each tabs as tab (tab.tabId)}
    <div class="bf-btab-item" class:is-active={tab.active || tab.tabId === activeTabId} data-testid="browser-tab-item-{tab.tabId}">
      <button
        type="button"
        role="tab"
        aria-selected={tab.active || tab.tabId === activeTabId}
        class="bf-btab-btn"
        onclick={() => onSwitchTab(tab.tabId)}
      >
        <span class="bf-btab-title">{tab.title || tab.url || (isEn() ? 'New Tab' : '新标签页')}</span>
      </button>
      {#if tabs.length > 1}
        <button
          type="button"
          class="bf-btab-close"
          aria-label={isEn() ? 'Close tab' : '关闭标签页'}
          data-testid="browser-tab-close-{tab.tabId}"
          onclick={() => onCloseTab(tab.tabId)}
        >
          <UiIcon name="x" size={10} />
        </button>
      {/if}
    </div>
  {/each}
  <button
    type="button"
    class="bf-btab-new"
    aria-label={isEn() ? 'New tab' : '新建标签页'}
    data-testid="browser-tab-new-btn"
    onclick={onCreateTab}
  >
    <UiIcon name="plus" size={12} />
  </button>
</div>

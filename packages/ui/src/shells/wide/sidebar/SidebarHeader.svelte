<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import { UiIcon } from '../../../components/common';

  interface Props {
    searchQuery?: string;
    searchInputEl?: HTMLInputElement;
    pendingNotifs: number;
    actionError: string | null;
    activeProjectCount: number;
    onOpenDrawer?: () => void;
    onOpenQuickAdd: (ev: MouseEvent) => void;
    onToggleNotifications: () => void;
    onDismissError: () => void;
    onCreateProject: () => void;
  }

  let {
    searchQuery = $bindable(''),
    searchInputEl = $bindable<HTMLInputElement | undefined>(undefined),
    pendingNotifs,
    actionError,
    activeProjectCount,
    onOpenDrawer,
    onOpenQuickAdd,
    onToggleNotifications,
    onDismissError,
    onCreateProject,
  }: Props = $props();
</script>

<div class="bf-side-head">
  {#if onOpenDrawer}
    <button
      type="button"
      class="bf-icon-btn bf-side-drawer-btn"
      aria-label={t('打开菜单')}
      data-testid="phone-drawer-open-btn"
      onclick={onOpenDrawer}
    >
      <UiIcon name="menu" size={16} />
    </button>
  {/if}
  <div class="bf-side-search-box">
    <span class="bf-side-search-ico" aria-hidden="true">
      <UiIcon name="search" size={13} />
    </span>
    <input
      bind:this={searchInputEl}
      type="search"
      class="bf-side-search-input"
      placeholder={t('搜索项目或 Bot…')}
      bind:value={searchQuery}
      aria-label={t('搜索项目或 Bot')}
      data-testid="sidebar-search-input"
    />
    {#if searchQuery}
      <button
        type="button"
        class="bf-side-search-clear"
        aria-label={t('清空搜索')}
        onclick={() => (searchQuery = '')}
      >
        <UiIcon name="x" size={12} />
      </button>
    {/if}
  </div>

  <button
    type="button"
    class="bf-icon-btn"
    title={t('新建项目 / Bot / 群聊')}
    aria-label={t('新建项目、Bot 或群聊')}
    data-testid="sidebar-quick-add-btn"
    onclick={onOpenQuickAdd}
  >
    <UiIcon name="plus" size={15} />
  </button>

  <button
    type="button"
    class="bf-icon-btn bf-bell-btn"
    title={t('待办与通知')}
    aria-label={t('待办与通知')}
    data-testid="sidebar-notif-btn"
    onclick={onToggleNotifications}
  >
    <UiIcon name="bell" size={15} />
    {#if pendingNotifs > 0}<span class="bf-bell-dot">{pendingNotifs}</span>{/if}
  </button>
</div>

{#if actionError}
  <div class="bf-side-err" role="alert" data-testid="sidebar-action-error">
    <span>{actionError}</span>
    <button type="button" onclick={onDismissError}>×</button>
  </div>
{/if}

<div class="bf-proj-cap-row">
  <div class="bf-proj-cap-left">
    <span class="bf-proj-cap">{t('项目')}</span>
    <span class="bf-proj-cap-cnt">{activeProjectCount}</span>
  </div>
  <div class="bf-proj-cap-acts">
    <button
      type="button"
      class="bf-mini-btn"
      title={t('新建项目')}
      aria-label={t('新建项目')}
      data-testid="sidebar-new-project-btn"
      onclick={onCreateProject}
    >
      <UiIcon name="folder-plus" size={13} />
    </button>
  </div>
</div>

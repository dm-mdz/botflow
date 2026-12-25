<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { attachPopoverDismiss } from '../common/popover-dismiss';
  import {
    FILE_CATEGORIES,
    SORT_DIR_OPTIONS,
    SORT_KEY_OPTIONS,
    VIEW_MODE_OPTIONS,
  } from './file-explorer-model';
  import type { FilesExplorerToolbarProps } from './file-selection-model';

  let props: FilesExplorerToolbarProps = $props();

  let openMenu = $state<'sort' | 'view' | null>(null);
  let sortAnchor: HTMLDivElement | undefined = $state();
  let viewAnchor: HTMLDivElement | undefined = $state();

  const activeCategoryMeta = $derived(
    FILE_CATEGORIES.find((c) => c.id === props.activeCategory) ?? FILE_CATEGORIES[0]!,
  );

  $effect(() => {
    if (!openMenu) return;
    const anchor = openMenu === 'sort' ? sortAnchor : viewAnchor;
    if (!anchor) return;
    return attachPopoverDismiss({
      id: `files-explorer-${openMenu}`,
      getInsideElements: () => [anchor],
      onClose: () => (openMenu = null),
    });
  });
</script>

<div class="bf-fe-top" data-testid="files-explorer-toolbar">
  <div class="bf-fe-pathbar">
    <div class="bf-fe-nav-btns">
      <button
        type="button"
        class="bf-fe-ico-btn"
        class:is-active={!props.prefs.navCollapsed}
        data-testid="files-nav-toggle-btn"
        aria-expanded={!props.prefs.navCollapsed}
        aria-controls="files-category-nav"
        title={props.prefs.navCollapsed ? t('展开分类栏') : t('收起分类栏')}
        aria-label={props.prefs.navCollapsed ? t('展开分类栏') : t('收起分类栏')}
        onclick={() => props.onUpdatePrefs({ navCollapsed: !props.prefs.navCollapsed })}
      >
        <UiIcon name="panel-left" size={14} />
      </button>
      <button
        type="button"
        class="bf-fe-ico-btn"
        data-testid="files-nav-up"
        disabled={props.activeCategory === 'home'}
        title={t('返回上一级')}
        aria-label={t('返回上一级')}
        onclick={() => props.onNavigateCategory('home')}
      >
        <UiIcon name="arrow-left" size={14} />
      </button>
      <button
        type="button"
        class="bf-fe-ico-btn"
        data-testid="files-refresh-btn"
        disabled={props.loading}
        title={t('刷新')}
        aria-label={t('刷新')}
        onclick={props.onRefresh}
      >
        <UiIcon name="refresh" size={14} />
      </button>
    </div>

    <nav class="bf-fe-crumb" aria-label={t('资料空间路径')} title={props.workdirLabel}>
      <button
        type="button"
        class="bf-fe-crumb-btn"
        data-testid="files-crumb-home"
        onclick={() => props.onNavigateCategory('home')}
      >
        <UiIcon name="folder" size={13} />
        <span>{t('资料空间')}</span>
      </button>
      {#if props.activeCategory !== 'home'}
        <span class="bf-fe-crumb-sep"><UiIcon name="chevron-right" size={12} /></span>
        <span class="bf-fe-crumb-cur" data-testid="files-crumb-current">
          {t(activeCategoryMeta.label)}
        </span>
      {/if}
    </nav>

    <div class="bf-fe-search">
      <UiIcon name="search" size={13} />
      <input
        type="text"
        class="bf-fe-search-in"
        data-testid="files-search-input"
        placeholder={t('在资料空间中搜索…')}
        value={props.searchQuery}
        oninput={(ev) => props.onSearchChange((ev.currentTarget as HTMLInputElement).value)}
      />
      {#if props.searchQuery}
        <button
          type="button"
          class="bf-fe-search-clr"
          aria-label={t('清空搜索')}
          onclick={() => props.onSearchChange('')}
        >
          <UiIcon name="x" size={12} />
        </button>
      {/if}
    </div>
  </div>

  <div class="bf-fe-cmdbar">
    <div class="bf-fe-cmd-left">
      <button
        type="button"
        class="bf-fe-cmd-btn is-primary"
        class:is-active={props.addOpen}
        data-testid="files-add-toggle-btn"
        onclick={props.onToggleAddOpen}
      >
        <UiIcon name="plus" size={13} />
        <span>{t('添加资料')}</span>
      </button>

      <div class="bf-fe-menu-wrap" bind:this={sortAnchor}>
        <button
          type="button"
          class="bf-fe-cmd-btn"
          class:is-active={openMenu === 'sort'}
          data-testid="files-sort-menu-btn"
          aria-expanded={openMenu === 'sort'}
          onclick={() => (openMenu = openMenu === 'sort' ? null : 'sort')}
        >
          <UiIcon name="sliders" size={13} />
          <span>{t('排序')}</span>
          <UiIcon name="chevron-down" size={12} />
        </button>
        {#if openMenu === 'sort'}
          <div class="bf-fe-menu" role="menu" data-testid="files-sort-menu">
            {#each SORT_KEY_OPTIONS as opt (opt.id)}
              <button
                type="button"
                role="menuitemradio"
                aria-checked={props.prefs.sortKey === opt.id}
                class="bf-fe-menu-item"
                data-testid="files-sort-key-{opt.id}"
                onclick={() => ((openMenu = null), props.onUpdatePrefs({ sortKey: opt.id }))}
              >
                <span class="bf-fe-dot" class:is-on={props.prefs.sortKey === opt.id}></span>
                <span>{t(opt.label)}</span>
              </button>
            {/each}
            <div class="bf-fe-menu-sep"></div>
            {#each SORT_DIR_OPTIONS as d (d.id)}
              <button
                type="button"
                role="menuitemradio"
                aria-checked={props.prefs.sortDir === d.id}
                class="bf-fe-menu-item"
                data-testid="files-sort-dir-{d.id}"
                onclick={() => ((openMenu = null), props.onUpdatePrefs({ sortDir: d.id }))}
              >
                <span class="bf-fe-dot" class:is-on={props.prefs.sortDir === d.id}></span>
                <span>{t(d.label)}</span>
              </button>
            {/each}
          </div>
        {/if}
      </div>

      <div class="bf-fe-menu-wrap" bind:this={viewAnchor}>
        <button
          type="button"
          class="bf-fe-cmd-btn"
          class:is-active={openMenu === 'view'}
          data-testid="files-view-menu-btn"
          aria-expanded={openMenu === 'view'}
          onclick={() => (openMenu = openMenu === 'view' ? null : 'view')}
        >
          <UiIcon name="overview" size={13} />
          <span>{t('查看')}</span>
          <UiIcon name="chevron-down" size={12} />
        </button>
        {#if openMenu === 'view'}
          <div class="bf-fe-menu" role="menu" data-testid="files-view-menu">
            {#each VIEW_MODE_OPTIONS as opt (opt.id)}
              <button
                type="button"
                role="menuitemradio"
                aria-checked={props.prefs.viewMode === opt.id}
                class="bf-fe-menu-item"
                data-testid="files-view-opt-{opt.id}"
                onclick={() => ((openMenu = null), props.onUpdatePrefs({ viewMode: opt.id }))}
              >
                <span class="bf-fe-dot" class:is-on={props.prefs.viewMode === opt.id}></span>
                <UiIcon name={opt.icon} size={13} />
                <span>{t(opt.label)}</span>
              </button>
            {/each}
          </div>
        {/if}
      </div>

      <span class="bf-fe-cmd-sep" aria-hidden="true"></span>
      <button
        type="button"
        class="bf-fe-cmd-btn"
        class:is-active={props.allSelected}
        data-testid="files-select-all-btn"
        disabled={!props.hasItems || props.cleaning}
        title={t('全选或取消全选当前列表 (Ctrl+A)')}
        onclick={props.onToggleSelectAll}
      >
        <UiIcon name="check" size={13} />
        <span>{props.allSelected ? t('取消全选') : t('全选')}</span>
      </button>
      <button
        type="button"
        class="bf-fe-cmd-btn is-danger"
        data-testid="files-delete-selected-btn"
        disabled={props.selectedCount === 0 || props.cleaning}
        title={t('清理选中项的附件缓存（不会删除项目原文件）')}
        onclick={props.onDeleteSelected}
      >
        <UiIcon name="trash" size={13} />
        <span>{props.selectedCount > 1 ? t('删除 ({count})', { count: props.selectedCount }) : t('删除')}</span>
      </button>
      <button
        type="button"
        class="bf-fe-cmd-btn is-danger"
        class:is-active={props.confirmClearOpen}
        data-testid="files-cleanup-cache-btn"
        disabled={!props.hasItems || props.cleaning}
        title={t('一键清理 .botflow/attachments 附件缓存（不删项目原文件）')}
        onclick={props.onRequestCleanupCache}
      >
        <UiIcon name="compress" size={13} />
        <span>{props.cleaning ? t('清理中…') : t('清理缓存')}</span>
      </button>
    </div>
  </div>

  {#if props.confirmClearOpen}
    <div class="bf-fl-confirm-bar" role="alertdialog" data-testid="files-cleanup-confirm">
      <span>{t('确认清理全部附件缓存？仅清理 .botflow/attachments 缓存，绝不删除项目原文件。')}</span>
      <div class="bf-fl-confirm-acts">
        <button
          type="button"
          class="bf-fl-btn bf-fl-danger"
          disabled={props.cleaning}
          data-testid="files-cleanup-confirm-btn"
          onclick={props.onConfirmCleanupCache}>{t('确认清理')}</button
        >
        <button
          type="button"
          class="bf-fl-btn"
          disabled={props.cleaning}
          data-testid="files-cleanup-cancel-btn"
          onclick={props.onCancelCleanupCache}>{t('取消')}</button
        >
      </div>
    </div>
  {/if}

  <form
    class="bf-fl-add"
    class:is-collapsed={!props.addOpen}
    onsubmit={props.onSubmitAdd}
    data-testid="file-attach-form"
  >
    <input
      type="text"
      class="bf-fl-in"
      placeholder={t('输入项目工作区内的文件路径…')}
      value={props.filePathInput}
      oninput={(ev) => props.onInputPath((ev.currentTarget as HTMLInputElement).value)}
      data-testid="file-path-input"
    />
    {#if props.canPickFile}
      <button
        type="button"
        class="bf-fl-btn"
        data-testid="file-pick-btn"
        onclick={props.onPickFile}
      >
        {t('选择文件')}
      </button>
    {/if}
    <button type="submit" class="bf-fl-btn bf-fl-primary" data-testid="file-add-btn">
      {t('+ 添加资料')}
    </button>
  </form>
</div>

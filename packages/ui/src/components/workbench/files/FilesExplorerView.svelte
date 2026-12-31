<script lang="ts">
  import { formatBytes } from '../../../lib/format';
  import { t } from '../../../lib/i18n/index.svelte';
  import { UiIcon } from '../../common';
  import { LARGE_FILE_PATH_REF_BYTES } from '../../chat';
  import { basename, type AttachItem } from './file_attach_helpers';
  import {
    classifyFileCategory,
    fileIconForItem,
    fileTypeLabel,
    formatExplorerDate,
    type ExplorerSortKey,
    type FileCategoryId,
  } from './file_explorer_model';
  import {
    startMarqueeDrag,
    type FilesExplorerViewProps,
    type MarqueeBox,
  } from './file_selection_model';
  import { createFilesThumbLoader } from './files_thumb_queue';

  let props: FilesExplorerViewProps = $props();

  const thumbLoader = createFilesThumbLoader({
    getProjId: () => props.projId,
    getWorkdir: () => props.workdir,
  });

  let selectedFolder = $state<FileCategoryId | null>(null);
  let mainEl: HTMLDivElement | undefined = $state();
  let marquee = $state<MarqueeBox | null>(null);

  const isIconGrid = $derived(
    props.viewMode === 'xl-icons' ||
      props.viewMode === 'lg-icons' ||
      props.viewMode === 'md-icons' ||
      props.viewMode === 'sm-icons',
  );

  $effect(() => () => thumbLoader.dispose());
  $effect(() => {
    thumbLoader.syncItems(props.items, props.workdir);
  });

  function sortIndicator(key: ExplorerSortKey): string {
    return props.sortKey !== key ? '' : props.sortDir === 'asc' ? ' ↑' : ' ↓';
  }
  function handleItemKeydown(ev: KeyboardEvent, item: AttachItem): void {
    if (ev.key === 'Enter') props.onOpenFile(item);
    else if (ev.key === 'Delete' || ev.key === 'Backspace') {
      ev.preventDefault();
      props.onDeleteSelected?.();
    }
  }
  function handleMainPointerDown(ev: PointerEvent): void {
    if (ev.shiftKey) {
      ev.preventDefault();
      window.getSelection?.()?.removeAllRanges();
    }
    if (mainEl && props.onMarqueeSelect) {
      startMarqueeDrag(mainEl, ev, (b) => (marquee = b), props.onMarqueeSelect);
    }
  }
</script>

{#snippet ownerTag(item: AttachItem)}
  {@const owner = props.resolveOwnerName?.(item) ?? ''}
  {#if classifyFileCategory(item) === 'video' || item.size_bytes > LARGE_FILE_PATH_REF_BYTES}
    <span class="bf-fe-owner-badge" data-testid="file-path-ref-badge-{item.id}">{t('路径引用')}</span>
  {/if}
  {#if owner}
    <span class="bf-fe-owner-badge" title={owner} data-testid="file-owner-{item.id}">{owner}</span>
  {/if}
{/snippet}

{#snippet chkBtn(item: AttachItem, inline: boolean)}
  <button
    type="button"
    class="bf-fe-chk"
    class:is-inline={inline}
    class:is-checked={props.selectedIds.has(item.id)}
    aria-label={t('勾选 {name}', { name: basename(item.file_path) })}
    data-testid="file-check-{item.id}"
    onclick={(ev) => (ev.stopPropagation(), props.onToggleCheck?.(item))}
    >{#if props.selectedIds.has(item.id)}<UiIcon name="check" size={11} />{/if}</button
  >
{/snippet}

<!-- svelte-ignore a11y_no_static_element_interactions -->
<div
  bind:this={mainEl}
  class="bf-fe-main"
  class:has-selection={props.selectedIds.size > 0}
  data-testid="files-explorer-view"
  data-view-mode={props.viewMode}
  onpointerdown={handleMainPointerDown}
>
  {#if marquee}
    <div
      class="bf-fe-marquee"
      data-testid="files-marquee-box"
      style:left="{marquee.left}px"
      style:top="{marquee.top}px"
      style:width="{marquee.width}px"
      style:height="{marquee.height}px"
    ></div>
  {/if}
  {#if props.showFolders}
    <section class="bf-fe-sec" aria-label={t('分类文件夹')}>
      <h3 class="bf-fe-sec-h">{t('文件夹')}</h3>
      <div class="bf-fe-folders">
        {#each props.folders as folder (folder.id)}
          <button
            type="button"
            class="bf-fe-folder-card"
            class:is-selected={selectedFolder === folder.id}
            data-testid="files-folder-{folder.id}"
            onclick={() => (selectedFolder = folder.id)}
            ondblclick={() => props.onOpenFolder(folder.id)}
          >
            <span class="bf-fe-folder-ico"><UiIcon name={folder.icon} size={22} /></span>
            <span class="bf-fe-folder-meta">
              <span class="bf-fe-folder-name">{t(folder.label)}</span>
              <span class="bf-fe-folder-sub">{t('{count} 个项目', { count: folder.count })}</span>
            </span>
          </button>
        {/each}
      </div>
    </section>
  {/if}

  {#if props.loading && props.items.length === 0}
    <div class="bf-fl-empty">{t('加载资料列表中…')}</div>
  {:else if props.items.length === 0}
    <div class="bf-fl-empty" data-testid="files-empty-state">
      {t('暂无匹配资料，点击「添加资料」或在对话中发送文件后会按分类展示。')}
    </div>
  {:else if props.viewMode === 'details'}
    <div class="bf-fe-table-wrap">
      <div class="bf-fe-thead" role="row">
        {#each [['name', '名称'], ['date', '修改日期'], ['type', '类型'], ['size', '大小']] as [k, lbl] (k)}
          <button type="button" class="bf-fe-th is-{k}" data-testid="files-col-{k}" onclick={() => props.onHeaderSort(k as ExplorerSortKey)}>
            {t(lbl)}{sortIndicator(k as ExplorerSortKey)}
          </button>
        {/each}
        <span class="bf-fe-th is-act" aria-hidden="true"></span>
      </div>

      <div class="bf-fe-tbody" role="listbox" aria-label={t('资料文件列表')}>
        {#each props.items as item (item.id)}
          {@const thumb = thumbLoader.thumbFor(item, props.workdir)}
          <div
            role="option"
            aria-selected={props.selectedIds.has(item.id)}
            tabindex="0"
            class="bf-fe-tr bf-fl-row"
            class:is-selected={props.selectedIds.has(item.id)}
            data-file-id={item.id}
            data-testid="file-item-{item.id}"
            onclick={(ev) => props.onSelectFile(item, ev)}
            ondblclick={() => props.onOpenFile(item)}
            onkeydown={(ev) => handleItemKeydown(ev, item)}
          >
            <span class="bf-fe-td is-name bf-fl-path" title={item.file_path}>
              {@render chkBtn(item, true)}
              {#if thumb}
                <img class="bf-fe-mini-thumb" src={thumb} alt="" loading="lazy" decoding="async" draggable="false" onerror={() => thumbLoader.handleThumbError(item, thumb)} />
              {:else}
                <span class="bf-fe-row-ico"><UiIcon name={fileIconForItem(item)} size={15} /></span>
              {/if}
              <span class="bf-fe-row-title">{basename(item.file_path)}</span>
              {@render ownerTag(item)}
            </span>
            <span class="bf-fe-td is-date">{formatExplorerDate(item.created_ms)}</span>
            <span class="bf-fe-td is-type">{t(fileTypeLabel(item))}</span>
            <span class="bf-fe-td is-size">{formatBytes(item.size_bytes)}</span>
            <span class="bf-fe-td is-act">
              <button
                type="button"
                class="bf-fe-row-act"
                title={t('签发受控预览链接')}
                aria-label={t('预览 {name}', { name: basename(item.file_path) })}
                data-testid="file-preview-btn-{item.id}"
                onclick={(ev) => {
                  ev.stopPropagation();
                  props.onSelectFile(item);
                  props.onPreviewToken(item);
                }}><UiIcon name="arrow-up-right" size={13} /></button
              >
            </span>
          </div>
        {/each}
      </div>
    </div>
  {:else if isIconGrid}
    <div class="bf-fe-grid is-{props.viewMode}" role="listbox" aria-label={t('资料文件图标视图')}>
      {#each props.items as item (item.id)}
        {@const thumb = thumbLoader.thumbFor(item, props.workdir)}
        <div
          role="option"
          aria-selected={props.selectedIds.has(item.id)}
          tabindex="0"
          class="bf-fe-card"
          class:is-selected={props.selectedIds.has(item.id)}
          data-file-id={item.id}
          data-testid="file-item-{item.id}"
          title={item.file_path}
          onclick={(ev) => props.onSelectFile(item, ev)}
          ondblclick={() => props.onOpenFile(item)}
          onkeydown={(ev) => handleItemKeydown(ev, item)}
        >
          {@render chkBtn(item, false)}
          <div class="bf-fe-card-visual">
            {#if thumb}
              <img class="bf-fe-card-thumb" src={thumb} alt={basename(item.file_path)} loading="lazy" decoding="async" draggable="false" onerror={() => thumbLoader.handleThumbError(item, thumb)} />
            {:else}
              <UiIcon name={fileIconForItem(item)} size={props.viewMode === 'sm-icons' ? 20 : 30} />
            {/if}
          </div>
          <span class="bf-fe-card-name">{basename(item.file_path)}</span>
          {@render ownerTag(item)}
        </div>
      {/each}
    </div>
  {:else if props.viewMode === 'list'}
    <div class="bf-fe-list-cols" role="listbox" aria-label={t('资料文件列表视图')}>
      {#each props.items as item (item.id)}
        {@const thumb = thumbLoader.thumbFor(item, props.workdir)}
        <div
          role="option"
          aria-selected={props.selectedIds.has(item.id)}
          tabindex="0"
          class="bf-fe-list-item"
          class:is-selected={props.selectedIds.has(item.id)}
          data-file-id={item.id}
          data-testid="file-item-{item.id}"
          title={item.file_path}
          onclick={(ev) => props.onSelectFile(item, ev)}
          ondblclick={() => props.onOpenFile(item)}
          onkeydown={(ev) => handleItemKeydown(ev, item)}
        >
          {@render chkBtn(item, true)}
          {#if thumb}
            <img class="bf-fe-mini-thumb" src={thumb} alt="" loading="lazy" decoding="async" draggable="false" onerror={() => thumbLoader.handleThumbError(item, thumb)} />
          {:else}
            <UiIcon name={fileIconForItem(item)} size={15} />
          {/if}
          <span class="bf-fe-row-title">{basename(item.file_path)}</span>
          {@render ownerTag(item)}
        </div>
      {/each}
    </div>
  {:else}
    <div class="bf-fe-tiles" role="listbox" aria-label={t('资料文件平铺视图')}>
      {#each props.items as item (item.id)}
        {@const thumb = thumbLoader.thumbFor(item, props.workdir)}
        <div
          role="option"
          aria-selected={props.selectedIds.has(item.id)}
          tabindex="0"
          class="bf-fe-tile"
          class:is-selected={props.selectedIds.has(item.id)}
          data-file-id={item.id}
          data-testid="file-item-{item.id}"
          title={item.file_path}
          onclick={(ev) => props.onSelectFile(item, ev)}
          ondblclick={() => props.onOpenFile(item)}
          onkeydown={(ev) => handleItemKeydown(ev, item)}
        >
          {@render chkBtn(item, false)}
          <div class="bf-fe-tile-ico">
            {#if thumb}
              <img class="bf-fe-tile-thumb" src={thumb} alt={basename(item.file_path)} loading="lazy" decoding="async" draggable="false" onerror={() => thumbLoader.handleThumbError(item, thumb)} />
            {:else}
              <UiIcon name={fileIconForItem(item)} size={24} />
            {/if}
          </div>
          <div class="bf-fe-tile-meta">
            <span class="bf-fe-row-title">{basename(item.file_path)}</span>
            {@render ownerTag(item)}
            <span class="bf-fe-tile-sub">{t(fileTypeLabel(item))}</span>
            <span class="bf-fe-tile-sub">{formatBytes(item.size_bytes)}</span>
          </div>
        </div>
      {/each}
    </div>
  {/if}
</div>

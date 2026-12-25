<script lang="ts">
  import { SvelteMap, SvelteSet } from 'svelte/reactivity';
  import { formatBytes } from '../../lib/format';
  import { t } from '../../lib/i18n/index.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import {
    basename,
    issueAttachPreviewToken,
    type AttachItem,
  } from './file-attach-helpers';
  import {
    buildCoreThumbUrl,
    classifyFileCategory,
    fetchThumbObjectUrl,
    fileIconForItem,
    fileTypeLabel,
    formatExplorerDate,
    isImageThumbCandidate,
    resolveFileThumbnailUrl,
    revokeThumbEntry,
    type ExplorerSortKey,
    type FileCategoryId,
  } from './file-explorer-model';
  import { LARGE_FILE_PATH_REF_BYTES } from '../chat/composer-attachments';
  import {
    startMarqueeDrag,
    type FilesExplorerViewProps,
    type MarqueeBox,
  } from './file-selection-model';

  const MAX_THUMB_CONCURRENCY = 6;
  const MAX_RESOLVED_THUMBS = 48;

  let props: FilesExplorerViewProps = $props();

  const resolvedThumbs = new SvelteMap<number, { path: string; url: string; isBlob: boolean }>();
  // Non-reactive read/write LRU order (zero Svelte reactivity mutation during thumbFor() template reads)
  const thumbAccessOrder = new Set<number>();
  const failedThumbs = new SvelteSet<string>();
  const requestedKeys = new Set<string>();
  const retriedTokenKeys = new Set<string>();
  const failedTokenKeys = new Set<string>();
  const pendingQueue: Array<{ item: AttachItem; reqKey: string }> = [];
  let activeRequests = 0;
  let mounted = true;
  let selectedFolder = $state<FileCategoryId | null>(null);
  let mainEl: HTMLDivElement | undefined = $state();
  let marquee = $state<MarqueeBox | null>(null);

  const isIconGrid = $derived(
    props.viewMode === 'xl-icons' ||
      props.viewMode === 'lg-icons' ||
      props.viewMode === 'md-icons' ||
      props.viewMode === 'sm-icons',
  );

  function touchThumbOrder(id: number): void {
    thumbAccessOrder.delete(id);
    thumbAccessOrder.add(id);
  }

  function rememberResolvedThumb(
    id: number,
    entry: { path: string; url: string; isBlob: boolean },
  ): void {
    const prev = resolvedThumbs.get(id);
    if (prev) {
      if (prev.url !== entry.url) revokeThumbEntry(prev);
      resolvedThumbs.delete(id);
    }
    resolvedThumbs.set(id, entry);
    touchThumbOrder(id);
    while (resolvedThumbs.size > MAX_RESOLVED_THUMBS) {
      let victimId: number | undefined;
      for (const candidateId of thumbAccessOrder) {
        if (candidateId !== id) {
          victimId = candidateId;
          break;
        }
      }
      if (victimId === undefined) break;
      thumbAccessOrder.delete(victimId);
      const evicted = resolvedThumbs.get(victimId);
      resolvedThumbs.delete(victimId);
      if (evicted) {
        revokeThumbEntry(evicted);
        requestedKeys.delete(`${victimId}:${evicted.path}`);
      }
    }
  }

  async function loadThumbToken(item: AttachItem, reqKey: string): Promise<void> {
    for (let attempt = 0; attempt < 2; attempt += 1) {
      try {
        const info = await issueAttachPreviewToken(
          item,
          props.projId ?? item.proj_id ?? 0,
          props.workdir,
        );
        if (!mounted || !info?.url) return;
        const thumbUrl = buildCoreThumbUrl(info.url, 320);
        if (!thumbUrl) return;
        const resolved = await fetchThumbObjectUrl(thumbUrl);
        if (!mounted) {
          if (resolved?.isBlob) revokeThumbEntry(resolved);
          return;
        }
        if (resolved?.retryable403) {
          if (attempt === 0 && !retriedTokenKeys.has(reqKey)) {
            retriedTokenKeys.add(reqKey);
            continue;
          }
          failedTokenKeys.add(reqKey);
          return;
        }
        if (!resolved || !resolved.url) {
          failedTokenKeys.add(reqKey);
          return;
        }
        rememberResolvedThumb(item.id, {
          path: item.file_path,
          url: resolved.url,
          isBlob: resolved.isBlob,
        });
        return;
      } catch {
        failedTokenKeys.add(reqKey);
        return;
      }
    }
  }

  function drainThumbQueue(): void {
    while (mounted && activeRequests < MAX_THUMB_CONCURRENCY && pendingQueue.length > 0) {
      const job = pendingQueue.shift()!;
      activeRequests += 1;
      void loadThumbToken(job.item, job.reqKey).finally(() => {
        activeRequests -= 1;
        drainThumbQueue();
      });
    }
  }

  function enqueueThumbFetch(item: AttachItem, reqKey: string): void {
    requestedKeys.add(reqKey);
    pendingQueue.push({ item, reqKey });
    drainThumbQueue();
  }

  $effect(() => () => {
    mounted = false;
    for (const entry of resolvedThumbs.values()) revokeThumbEntry(entry);
    resolvedThumbs.clear();
    thumbAccessOrder.clear();
  });

  $effect(() => {
    const workdir = props.workdir;
    let eagerCandidates = 0;
    for (const item of props.items) {
      const cached = resolvedThumbs.get(item.id);
      if (cached && cached.path !== item.file_path) {
        const oldKey = `${item.id}:${cached.path}`;
        revokeThumbEntry(cached);
        resolvedThumbs.delete(item.id);
        thumbAccessOrder.delete(item.id);
        requestedKeys.delete(oldKey);
        retriedTokenKeys.delete(oldKey);
      } else if (cached) {
        touchThumbOrder(item.id);
      }
      if (!isImageThumbCandidate(item)) continue;
      const direct = resolveFileThumbnailUrl(item, workdir);
      if (direct && !failedThumbs.has(`${item.id}:${direct}`)) continue;
      if (eagerCandidates >= MAX_RESOLVED_THUMBS) continue;
      eagerCandidates += 1;
      const reqKey = `${item.id}:${item.file_path}`;
      if (requestedKeys.has(reqKey)) continue;
      enqueueThumbFetch(item, reqKey);
    }
  });

  function thumbFor(item: AttachItem): string | null {
    const cached = resolvedThumbs.get(item.id);
    if (
      cached &&
      cached.path === item.file_path &&
      !failedThumbs.has(`${item.id}:${cached.url}`)
    ) {
      touchThumbOrder(item.id);
      return cached.url;
    }
    const direct = resolveFileThumbnailUrl(item, props.workdir);
    if (direct && !failedThumbs.has(`${item.id}:${direct}`)) {
      return direct;
    }
    return null;
  }

  function handleThumbError(item: AttachItem, url: string): void {
    failedThumbs.add(`${item.id}:${url}`);
    const reqKey = `${item.id}:${item.file_path}`;
    const cached = resolvedThumbs.get(item.id);
    if (cached && cached.url === url) {
      revokeThumbEntry(cached);
      resolvedThumbs.delete(item.id);
      thumbAccessOrder.delete(item.id);
      if (!cached.isBlob && !retriedTokenKeys.has(reqKey) && isImageThumbCandidate(item)) {
        retriedTokenKeys.add(reqKey);
        enqueueThumbFetch(item, reqKey);
      }
      return;
    }
    if (isImageThumbCandidate(item) && !requestedKeys.has(reqKey)) {
      enqueueThumbFetch(item, reqKey);
    }
  }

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
          <button
            type="button"
            class="bf-fe-th is-{k}"
            data-testid="files-col-{k}"
            onclick={() => props.onHeaderSort(k as ExplorerSortKey)}
            >{t(lbl)}{sortIndicator(k as ExplorerSortKey)}</button
          >
        {/each}
        <span class="bf-fe-th is-act" aria-hidden="true"></span>
      </div>

      <div class="bf-fe-tbody" role="listbox" aria-label={t('资料文件列表')}>
        {#each props.items as item (item.id)}
          {@const thumb = thumbFor(item)}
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
                <img
                  class="bf-fe-mini-thumb"
                  src={thumb}
                  alt=""
                  loading="lazy"
                  decoding="async"
                  draggable="false"
                  onerror={() => handleThumbError(item, thumb)}
                />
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
        {@const thumb = thumbFor(item)}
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
              <img
                class="bf-fe-card-thumb"
                src={thumb}
                alt={basename(item.file_path)}
                loading="lazy"
                decoding="async"
                draggable="false"
                onerror={() => handleThumbError(item, thumb)}
              />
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
        {@const thumb = thumbFor(item)}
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
            <img
              class="bf-fe-mini-thumb"
              src={thumb}
              alt=""
              loading="lazy"
              decoding="async"
              draggable="false"
              onerror={() => handleThumbError(item, thumb)}
            />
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
        {@const thumb = thumbFor(item)}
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
              <img
                class="bf-fe-tile-thumb"
                src={thumb}
                alt={basename(item.file_path)}
                loading="lazy"
                decoding="async"
                draggable="false"
                onerror={() => handleThumbError(item, thumb)}
              />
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

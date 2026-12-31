<script lang="ts">
  import { untrack } from 'svelte';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { filesStore, type FileAttachmentItem } from '../../bindings/files.svelte';
  import { mediaPreviewStore, type MediaPreviewTarget } from '../../bindings/media_preview.svelte';
  import { isImageFileOrMime } from '../../components/chat';
  import { attachTouchPullRefresh, classifyLocalFile, PullRefreshIndicator, UiIcon, type IconName, type PullRefreshPhase } from '../../components/common';
  import { createFilesThumbLoader, type AttachItem } from '../../components/workbench';
  import { formatFileSizeShort, formatShortDate } from './compact_types';

  interface Props { activeProjId: number; onOpenPreviewUrl?: (url: string, title?: string) => void; }
  let { activeProjId, onOpenPreviewUrl }: Props = $props();
  $effect(() => { void onOpenPreviewUrl; });

  type CatFilter = 'all' | 'doc' | 'code' | 'image' | 'other';
  const CATEGORIES: ReadonlyArray<{ id: CatFilter; label: string }> = [
    { id: 'all', label: '全部' }, { id: 'doc', label: '文档' }, { id: 'code', label: '代码' },
    { id: 'image', label: '图片' }, { id: 'other', label: '其他' },
  ];
  let scrollEl = $state<HTMLDivElement | null>(null), pullPhase = $state<PullRefreshPhase>('idle'), pullPx = $state(0);
  let activeCat = $state<CatFilter>('all'), searchKw = $state(''), loading = $state(false);
  let lastRefreshedProjId = 0, refreshSeq = 0, previewLoadingId = $state<number | null>(null);
  const thumbLoader = createFilesThumbLoader({ getProjId: () => activeProjId, getWorkdir: () => undefined });
  $effect(() => () => thumbLoader.dispose());

  const toAttach = (f: FileAttachmentItem): AttachItem => ({
    id: f.id, proj_id: f.projId || activeProjId, bot_id: f.botId ?? 0,
    file_path: f.filePath || f.name, mime_type: f.mime, size_bytes: f.sizeBytes,
    sha256: f.sha256 ?? '', created_ms: f.createdAtMs ?? 0,
  });
  const isVideoItem = (f: FileAttachmentItem): boolean =>
    f.mime.startsWith('video/') || /\.(?:mp4|mov|webm|m4v|mkv)$/i.test(f.name);

  async function refreshLibrary(pid: number): Promise<void> {
    if (pid <= 0) return;
    const seq = ++refreshSeq;
    loading = true;
    try {
      await filesStore.refresh(pid);
    } catch (err) {
      void err;
      if (lastRefreshedProjId === pid) lastRefreshedProjId = 0;
    } finally {
      if (seq === refreshSeq) loading = false;
    }
  }

  $effect(() => {
    const pid = activeProjId;
    if (pid <= 0 || pid === lastRefreshedProjId) return;
    lastRefreshedProjId = pid;
    untrack(() => { void refreshLibrary(pid); });
  });

  $effect(() => {
    const el = scrollEl;
    if (!el) return;
    return attachTouchPullRefresh(el, {
      enabled: () => activeProjId > 0,
      onRefresh: async () => {
        await refreshLibrary(activeProjId);
      },
      onStateChange: (phase, px) => { pullPhase = phase; pullPx = px; },
    });
  });

  const scopedFiles = $derived.by(() => {
    const base = activeProjId > 0 ? filesStore.forProject(activeProjId) : filesStore.items;
    const byCat = activeCat === 'all'
      ? base
      : activeCat === 'other'
        ? base.filter((f) => f.category === 'other' || f.category === 'audio')
        : base.filter((f) => f.category === activeCat);
    const kw = searchKw.trim().toLowerCase();
    if (!kw) return byCat;
    return byCat.filter((f) => `${f.name} ${f.filePath ?? ''}`.toLowerCase().includes(kw));
  });

  const isImgItem = (item: FileAttachmentItem): boolean =>
    item.category === 'image' || isImageFileOrMime({ name: item.name, mime: item.mime, kind: item.category });

  function toImageTarget(item: FileAttachmentItem): MediaPreviewTarget {
    return {
      path: item.filePath || item.name, name: item.name, kind: 'image', url: '',
      attachId: item.id, projId: item.projId || activeProjId, mimeType: item.mime,
      sizeBytes: item.sizeBytes, preferOriginal: true,
    };
  }

  function iconForItem(item: FileAttachmentItem): IconName {
    if (item.category === 'image') return 'image';
    if (item.mime.startsWith('video/')) return 'video';
    if (item.category === 'code') return 'file-code';
    if (item.category === 'doc') return 'file-text';
    if (item.category === 'audio') return 'music';
    return 'file';
  }

  async function handlePreview(item: FileAttachmentItem): Promise<void> {
    if (previewLoadingId !== null) return;
    previewLoadingId = item.id;
    if (isImgItem(item)) {
      const imgItems = scopedFiles.filter(isImgItem);
      const gallery = imgItems.map(toImageTarget);
      const idx = Math.max(0, imgItems.findIndex((f) => f.id === item.id));
      const primary = gallery[idx] ?? toImageTarget(item);
      mediaPreviewStore.openLightbox({
        ...primary,
        ...(gallery.length > 1 ? { gallery, galleryIndex: idx } : {}),
      });
      previewLoadingId = null;
      return;
    }
    try {
      const url = (await filesStore.getPreviewUrl(item.id).catch(() => '')) ?? '';
      const pathOrName = item.filePath || item.name;
      mediaPreviewStore.openWorkbenchFile({
        path: pathOrName, name: item.name, kind: classifyLocalFile(pathOrName), url,
        attachId: item.id, projId: item.projId || activeProjId, botId: item.botId,
        sha256: item.sha256, mimeType: item.mime, sizeBytes: item.sizeBytes,
      });
    } finally {
      if (previewLoadingId === item.id) previewLoadingId = null;
    }
  }
</script>

<div bind:this={scrollEl} class="ph-scroll ph-lib-scroll" data-testid="phone-library-tab">
  <PullRefreshIndicator phase={pullPhase} {pullPx} testId="phone-library-ptr" />
  <div class="ph-lib-head">
    <span class="ph-lib-title">{t('项目资料（只读）')}</span>
    <span class="ph-count-chip" data-testid="phone-library-count">{scopedFiles.length}</span>
  </div>
  <div class="ph-lib-search">
    <UiIcon name="search" size={14} />
    <input type="text" class="ph-lib-search-in" placeholder={isEn() ? 'Filter files by name…' : '按文件名搜索资料…'} aria-label={isEn() ? 'Search project files' : '搜索项目资料'} data-testid="phone-library-search-input" bind:value={searchKw} />
    {#if searchKw.length > 0}
      <button type="button" class="ph-lib-search-clear" aria-label={isEn() ? 'Clear search' : '清空搜索'} data-testid="phone-library-search-clear" onclick={() => (searchKw = '')}><UiIcon name="x" size={14} /></button>
    {/if}
  </div>
  <div class="ph-lib-chips" role="tablist" aria-label={t('资料分类')}>
    {#each CATEGORIES as cat (cat.id)}
      <button type="button" role="tab" class="ph-lib-chip" class:is-active={activeCat === cat.id} aria-selected={activeCat === cat.id} data-testid="phone-lib-cat-{cat.id}" onclick={() => (activeCat = cat.id)}>{t(cat.label)}</button>
    {/each}
  </div>
  {#if loading && scopedFiles.length === 0}
    <div class="ph-card ph-lib-list ph-skel-card" role="status" aria-busy="true" data-testid="phone-library-skeleton">
      <div class="ph-skel-line is-wide"></div>
      <div class="ph-skel-line is-mid"></div>
      <div class="ph-skel-line is-short"></div>
    </div>
  {:else if scopedFiles.length === 0}
    <div class="ph-empty" data-testid="phone-library-empty"><UiIcon name="folder" size={28} /><span>{searchKw.trim() ? (isEn() ? 'No matching files' : '未找到匹配资料') : t('当前项目暂无资料附件')}</span></div>
  {:else}
    <div class="ph-card ph-lib-list">
      {#each scopedFiles as item, idx (`${item.id}:${idx}`)}
        {@const att = toAttach(item)}
        {@const thumbUrl = thumbLoader.thumbFor(att)}
        {@const isVid = isVideoItem(item)}
        <button type="button" class="ph-lib-row" disabled={previewLoadingId === item.id} data-testid="phone-lib-file-{item.id}" use:thumbLoader.observeNode={att} onclick={() => void handlePreview(item)}>
          <span class="ph-lib-ico" class:has-thumb={Boolean(thumbUrl)} aria-hidden="true">
            {#if thumbUrl && isVid}
              <video class="ph-lib-thumb-img" src={thumbUrl} preload="metadata" muted playsinline tabindex="-1" data-testid="phone-lib-thumb-video-{item.id}" onerror={() => thumbLoader.handleThumbError(att, thumbUrl)}></video>
              <span class="ph-lib-play-badge"><UiIcon name="play" size={10} /></span>
            {:else if thumbUrl}
              <img class="ph-lib-thumb-img" src={thumbUrl} alt="" loading="lazy" decoding="async" data-testid="phone-lib-thumb-img-{item.id}" onerror={() => thumbLoader.handleThumbError(att, thumbUrl)} />
            {:else}
              <UiIcon name={iconForItem(item)} size={18} />
            {/if}
          </span>
          <div class="ph-lib-meta">
            <span class="ph-lib-name">{item.name}</span>
            <span class="ph-lib-sub">{formatFileSizeShort(item.sizeBytes)}{item.createdAtMs ? ` · ${formatShortDate(item.createdAtMs)}` : ''}</span>
          </div>
          <span class="ph-lib-ext" aria-hidden="true"><UiIcon name={previewLoadingId === item.id ? 'refresh' : 'external-link'} size={15} /></span>
        </button>
      {/each}
    </div>
  {/if}
</div>

<style>
  .ph-lib-scroll { display: flex; flex-direction: column; gap: 10px; }
  .ph-lib-head { display: flex; align-items: center; justify-content: space-between; gap: 8px; min-width: 0; padding: 0 2px; flex-shrink: 0; }
  .ph-lib-title { margin: 0; font-size: 13px; font-weight: 500; color: var(--ph-text-muted); min-width: 0; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .ph-count-chip { min-width: 24px; height: 22px; padding: 0 7px; border-radius: 999px; flex-shrink: 0; background: var(--ph-surface); border: 1px solid var(--ph-border); font-size: 12px; color: var(--ph-text-muted); display: inline-flex; align-items: center; justify-content: center; }
  .ph-lib-search { display: flex; align-items: center; gap: 8px; flex-shrink: 0; min-height: 40px; padding: 0 6px 0 12px; border-radius: 12px; border: 1px solid var(--ph-border); background: var(--ph-surface); color: var(--ph-text-muted); box-sizing: border-box; }
  .ph-lib-search-in { flex: 1 1 auto; min-width: 0; height: 38px; border: none; background: transparent; color: var(--ph-text); font-size: 14px; outline: none; }
  .ph-lib-search-clear { width: 32px; height: 32px; flex-shrink: 0; border: none; border-radius: 999px; background: transparent; color: var(--ph-text-muted); display: inline-flex; align-items: center; justify-content: center; cursor: pointer; }
  .ph-lib-chips { display: flex; gap: 8px; flex-shrink: 0; min-height: 34px; overflow-x: auto; padding-bottom: 2px; scrollbar-width: none; -webkit-overflow-scrolling: touch; }
  .ph-lib-chips::-webkit-scrollbar { display: none; }
  .ph-lib-chip { min-height: 36px; padding: 6px 13px; border-radius: 999px; border: 1px solid var(--ph-border); flex-shrink: 0; background: var(--ph-surface); color: var(--ph-text-2); font-size: 13px; cursor: pointer; white-space: nowrap; }
  .ph-lib-chip.is-active { background: var(--ph-blue-bg); border-color: var(--ph-blue); color: var(--ph-blue); font-weight: 600; }
  .ph-lib-list { flex-shrink: 0; overflow: hidden; }
  .ph-lib-row { width: 100%; min-width: 0; min-height: 52px; display: flex; align-items: center; gap: 11px; padding: 10px 14px; border: none; border-bottom: 1px solid var(--ph-border); background: transparent; color: var(--ph-text); text-align: left; cursor: pointer; box-sizing: border-box; }
  .ph-lib-row:last-child { border-bottom: none; }
  .ph-lib-ico { position: relative; width: 38px; height: 38px; border-radius: 10px; overflow: hidden; background: var(--ph-surface-2); color: var(--ph-text-2); display: inline-flex; align-items: center; justify-content: center; flex-shrink: 0; }
  .ph-lib-ico.has-thumb { border: 1px solid var(--ph-border); }
  .ph-lib-thumb-img { width: 100%; height: 100%; object-fit: cover; display: block; }
  .ph-lib-play-badge { position: absolute; inset: 0; display: flex; align-items: center; justify-content: center; background: color-mix(in srgb, var(--color-backdrop) 38%, transparent); color: var(--color-text-inverse); }
  .ph-lib-meta { flex: 1 1 auto; min-width: 0; display: flex; flex-direction: column; gap: 3px; }
  .ph-lib-name { min-width: 0; font-size: 14px; font-weight: 600; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .ph-lib-sub { min-width: 0; font-size: 12px; color: var(--ph-text-muted); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .ph-lib-ext { flex-shrink: 0; display: inline-flex; color: var(--ph-text-muted); }
</style>

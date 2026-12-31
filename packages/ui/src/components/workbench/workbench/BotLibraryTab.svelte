<script lang="ts">
  import { untrack } from 'svelte';
  import './bot_library_tab.css';
  import { copyTextToClipboard } from '../../../lib/clipboard';
  import { resolveFileSemanticIcon } from '../../../lib/file_types';
  import { formatBytes } from '../../../lib/format';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { getCoreEndpoints } from '../../../app/host_platform_adapter';
  import { shareNativeSystem } from '../../../bindings/actions/mobile_bridge_actions';
  import { connStore } from '../../../bindings/conn.svelte';
  import { workspaceStore, type BotItem } from '../../../bindings/workspace.svelte';
  import {
    attachTouchPullRefresh,
    isCrossDeviceOrAmbiguousOrigin,
    PullRefreshIndicator,
    UiIcon,
    type PullRefreshPhase,
  } from '../../common';
  import { openPreviewLink, resolvePreviewUrl, type AttachItem, type PreviewTokenInfo } from '../files/file_attach_helpers';
  import { createFilesThumbLoader } from '../files/files_thumb_queue';
  import * as blm from './bot_library_model';

  interface Props {
    projId?: number | null;
    bot?: BotItem | null;
    enablePtr?: boolean;
  }

  let { projId = null, bot = null, enablePtr }: Props = $props();
  let libEl: HTMLDivElement | undefined = $state();
  let ptrPhase = $state<PullRefreshPhase>('idle');
  let ptrPullPx = $state(0);
  let filter = $state<'all' | 'media' | 'file'>('all');
  let selectedId = $state('');
  let rawItems = $state<AttachItem[]>([]);
  let loading = $state(false);
  let loadErr = $state<string | null>(null);
  let importing = $state(false);
  let uploadEl: HTMLInputElement | undefined = $state();
  let previews = $state<Record<string, PreviewTokenInfo>>({});
  let previewBusyId = $state<string | null>(null);
  let previewErr = $state<string | null>(null);
  let sharingItem = $state(false);
  let shareNotice = $state<string | null>(null);
  let autoTriedIds = $state<Record<string, true>>({});
  let heroImgFailed = $state(false);

  const isLive = $derived(connStore.status === 'connected');
  const activeProj = $derived(projId ? (workspaceStore.getProject(projId) ?? null) : null);
  const httpBase = $derived(getCoreEndpoints().apiBaseUrl);
  const items = $derived<blm.LibraryArtifact[]>(blm.buildLibraryArtifacts(rawItems));
  const filtered = $derived(filter === 'all' ? items : items.filter((i) => i.kind === filter));
  const sections = $derived(blm.groupLibrarySections(filtered));
  const activeItem = $derived(filtered.find((i) => i.id === selectedId) ?? filtered[0] ?? null);
  const workdirOf = (it: blm.LibraryArtifact | null) =>
    blm.resolveLibraryWorkdir(
      it,
      activeProj?.workspacePath,
      workspaceStore.projects[0]?.workspacePath,
    );
  const activeAbsPath = $derived(blm.resolveLibraryAbsPath(activeItem, workdirOf(activeItem)));
  const activePreviewUrl = $derived(
    blm.resolveLibraryPreviewUrl(activeItem, previews, httpBase, activeAbsPath, previewErr),
  );
  let fetchSeq = 0;
  const activeOwnerLabel = $derived(blm.resolveLibraryOwnerLabel(activeItem, workspaceStore.bots));
  const thumbLoader = createFilesThumbLoader({
    getProjId: () => projId,
    getWorkdir: () => activeProj?.workspacePath ?? workspaceStore.projects[0]?.workspacePath,
  });
  $effect(() => () => thumbLoader.dispose());

  async function refreshList(): Promise<void> {
    const seq = ++fetchSeq;
    const targetBotId = bot?.id ?? null;
    [loading, loadErr, previewErr, autoTriedIds] = [true, null, null, {}];
    try {
      const next = await blm.fetchLibraryItems(projId, targetBotId);
      if (seq !== fetchSeq) return;
      rawItems = next;
    } catch (err) {
      if (seq !== fetchSeq) return;
      if (blm.isNotFoundLibraryError(err)) [rawItems, loadErr] = [[], null];
      else [rawItems, loadErr] = [[], blm.formatLibraryError(err, isEn() ? 'Failed to load library.' : '加载资料库失败，请稍后重试', isEn())];
    } finally {
      if (seq === fetchSeq) loading = false;
    }
  }

  async function handleImportFile(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const file = input.files?.[0];
    input.value = '';
    if (!file || importing) return;
    [importing, previewErr] = [true, null];
    try {
      await blm.importLibraryFile(projId, file, bot?.id ?? null);
      await refreshList();
    } catch (err) {
      previewErr = blm.formatLibraryError(err, isEn() ? 'Failed to import attachment.' : '导入附件失败，请稍后重试', isEn());
    } finally {
      importing = false;
    }
  }

  $effect(() => {
    void projId;
    void bot?.id;
    untrack(() => { [selectedId, previews, autoTriedIds] = ['', {}, {}]; });
    if (isLive) void refreshList();
    else untrack(() => { rawItems = []; });
  });

  $effect(() => {
    void activePreviewUrl;
    untrack(() => { heroImgFailed = false; });
  });

  $effect(() => {
    const item = activeItem;
    if (!isLive || !item || item.previewKind === 'other' || item.previewKind === 'video') return;
    if (previews[item.id] || autoTriedIds[item.id] || previewBusyId === item.id) return;
    untrack(() => {
      autoTriedIds = { ...autoTriedIds, [item.id]: true };
    });
    void requestPreview(item, false);
  });

  $effect(() => {
    const el = libEl;
    if (!el) return;
    return attachTouchPullRefresh(el, {
      onRefresh: refreshList,
      onStateChange: (phase, px) => {
        ptrPhase = phase;
        ptrPullPx = px;
      },
      ...(enablePtr !== undefined ? { enabled: () => enablePtr } : {}),
    });
  });

  const openHeroLightbox = (): void =>
    blm.openLibraryLightbox(activeItem, activePreviewUrl, activeAbsPath);

  const isActiveVideoCrossOrigin = $derived.by(() => {
    if (!activeItem || activeItem.previewKind !== 'video') return false;
    const targetPath = activeAbsPath ?? activeItem.raw.file_path;
    return isCrossDeviceOrAmbiguousOrigin(targetPath, {
      ...(activeItem.raw.proj_id > 0 ? { projId: activeItem.raw.proj_id } : {}),
      ...(activeItem.raw.conv_id && activeItem.raw.conv_id > 0 ? { convId: activeItem.raw.conv_id } : {}),
      ...(activeItem.raw.bot_id && activeItem.raw.bot_id > 0 ? { botId: activeItem.raw.bot_id } : {}),
      ...(activeItem.raw.id > 0 ? { attachId: activeItem.raw.id } : {}),
      ...(activeItem.raw.sha256 ? { sha256: activeItem.raw.sha256 } : {}),
      ...(activeItem.raw.deviceId ? { deviceId: activeItem.raw.deviceId } : {}),
      ...(activeItem.mime ? { mimeType: activeItem.mime } : {}),
    });
  });

  const handlePreviewClick = (item: blm.LibraryArtifact): void => {
    previewErr = null;
    blm.triggerLibraryPreviewClick({
      item,
      activeItem,
      activePreviewUrl,
      activeAbsPath,
      workdir: workdirOf(item),
      onRequestToken: () => void requestPreview(item, false),
    });
  };

  async function handleShareLibraryItem(item: blm.LibraryArtifact): Promise<void> {
    if (sharingItem) return;
    sharingItem = true;
    shareNotice = null;
    try {
      const targetUrl = activePreviewUrl || undefined;
      const targetPath = activeAbsPath ?? item.raw.file_path;
      const res = await shareNativeSystem({ kind: 'file', title: item.title, ...(targetUrl ? { url: targetUrl } : {}), ...(targetPath ? { filePath: targetPath } : {}) });
      if (res.ok) shareNotice = isEn() ? 'Shared via system sheet' : '已调用系统分享';
      else if (res.errorCode === 'unsupported_on_host') {
        const copied = await copyTextToClipboard(targetUrl || targetPath || item.title).catch(() => false);
        shareNotice = isEn() ? (copied ? 'System share unsupported — copied link/path.' : 'System share unsupported — use Open/Save.') : (copied ? '当前宿主不支持系统分享，已复制文件路径/链接。' : '当前宿主不支持系统分享，请点击「打开」。');
      } else shareNotice = res.errorCode === 'permission_denied' ? (isEn() ? 'Share permission denied.' : '系统分享权限被拒绝。') : res.message;
    } finally { sharingItem = false; }
  }

  async function requestPreview(item: blm.LibraryArtifact, openAfter = false): Promise<void> {
    if (item.previewKind === 'video') {
      if (openAfter) handlePreviewClick(item);
      return;
    }
    previewErr = null;
    const existing = previews[item.id];
    if (openAfter && existing?.url) {
      await openPreviewLink(resolvePreviewUrl(httpBase, existing.url));
      return;
    }
    previewBusyId = item.id;
    try {
      const res = await blm.issueLibraryPreviewToken(item, projId, workdirOf(item));
      if (res) {
        previews = { ...previews, [item.id]: res };
        if (openAfter) await openPreviewLink(resolvePreviewUrl(httpBase, res.url));
      }
    } catch (err) {
      if (!openAfter && blm.isNotFoundLibraryError(err)) return;
      previewErr = blm.formatLibraryError(err, isEn() ? 'Unable to prepare file preview.' : '暂无法生成文件预览，请稍后重试', isEn());
    } finally {
      if (previewBusyId === item.id) previewBusyId = null;
    }
  }
</script>

<div bind:this={libEl} class="bf-lib" data-testid="bot-library-tab">
  <PullRefreshIndicator phase={ptrPhase} pullPx={ptrPullPx} />
  <div class="bf-lib-bar">
    <div class="bf-lib-pills" role="tablist" aria-label="资料库筛选">
      {#each blm.LIBRARY_FILTER_PILLS as pill (pill.key)}
        <button
          type="button"
          role="tab"
          class="bf-lib-pill"
          class:is-active={filter === pill.key}
          aria-selected={filter === pill.key}
          onclick={() => (filter = pill.key)}
        >
          {t(pill.label)}
        </button>
      {/each}
    </div>
    <div class="bf-lib-acts">
      <input
        bind:this={uploadEl}
        type="file"
        hidden
        data-testid="bot-library-file-input"
        onchange={(ev) => void handleImportFile(ev)}
      />
      <button
        type="button"
        class="bf-lib-ref"
        data-testid="bot-library-import-btn"
        disabled={importing}
        onclick={() => uploadEl?.click()}
        ><span>{importing ? '导入中…' : t('导入附件')}</span></button
      >
      <button
        type="button"
        class="bf-lib-ref"
        data-testid="bot-library-refresh"
        disabled={loading}
        onclick={() => void refreshList()}
        ><UiIcon name="refresh" size={12} /><span>{t('刷新')}</span></button
      >
    </div>
  </div>

  {#if shareNotice}
    <div class="bf-lib-sub" role="status" data-testid="bot-library-share-notice">{shareNotice}</div>
  {/if}
  {#if previewErr}
    <div class="bf-lib-err" role="alert" data-testid="bot-library-error">{previewErr}</div>
  {/if}
  {#if loadErr}
    <div class="bf-lib-err" role="alert" data-testid="bot-library-load-error">{loadErr}</div>
  {:else if loading && items.length === 0}
    <div class="bf-lib-empty">正在加载资料库…</div>
  {:else if items.length === 0}
    <div class="bf-lib-empty" data-testid="bot-library-empty">
      暂无资料文件，在对话发送或添加文件后会显示在这里
    </div>
  {:else if filtered.length === 0}
    <div class="bf-lib-empty">当前分类下暂无资料文件</div>
  {:else}
    {#if activeItem}
      <div class="bf-lib-hero">
        <div class="bf-lib-thumb">
          {#if activePreviewUrl && !heroImgFailed && activeItem.previewKind === 'image'}
            <button
              type="button"
              class="bf-lib-media-btn"
              aria-label="放大预览 {activeItem.title}"
              data-testid="bot-library-hero-lightbox"
              onclick={openHeroLightbox}
            >
              <img
                class="bf-lib-media"
                src={activePreviewUrl}
                alt={activeItem.title}
                onerror={() => (heroImgFailed = true)}
              />
            </button>
          {:else if activeItem.previewKind === 'video'}
            <div class="bf-lib-video-card" data-testid="bot-library-video-card">
              <UiIcon name="film" size={24} />
              <span class="bf-lib-ext">{activeItem.title}</span>
              <span class="bf-lib-sub"
                >路径引用 · {formatBytes(activeItem.raw.size_bytes)}</span
              >
              <button
                type="button"
                class="bf-lib-act"
                data-testid="bot-library-video-open-btn"
                onclick={() => handlePreviewClick(activeItem)}
              >
                {isActiveVideoCrossOrigin ? '预览视频' : '使用系统播放器打开'}
              </button>
            </div>
          {:else if activePreviewUrl && activeItem.previewKind === 'audio'}
            <audio class="bf-lib-audio" src={activePreviewUrl} controls></audio>
          {:else}
            <UiIcon
              name={resolveFileSemanticIcon(activeItem.raw.mime_type, activeItem.raw.file_path)}
              size={22}
            />
            <span class="bf-lib-ext"
              >{previewBusyId === activeItem.id ? '正在加载预览…' : activeItem.ext}</span
            >
          {/if}
        </div>
        <div class="bf-lib-hero-meta">
          <div class="bf-lib-hero-top">
            <span class="bf-lib-kind"
              >{activeItem.kind === 'media' ? '图片 / 媒体' : '文档 / 文件'} · {formatBytes(
                activeItem.raw.size_bytes,
              )}</span
            >
            <div class="bf-lib-acts">
              <button
                type="button"
                class="bf-lib-act"
                data-testid="bot-library-preview-btn"
                disabled={previewBusyId === activeItem.id}
                onclick={() => handlePreviewClick(activeItem)}
                >{previewBusyId === activeItem.id ? '生成中…' : '预览'}</button
              >
              <button
                type="button"
                class="bf-lib-act"
                data-testid="bot-library-share-btn"
                disabled={sharingItem}
                onclick={() => void handleShareLibraryItem(activeItem)}
                >{sharingItem ? (isEn() ? 'Sharing...' : '分享中…') : (isEn() ? 'Share' : '分享')}</button
              >
              <button
                type="button"
                class="bf-lib-act"
                data-testid="bot-library-open-btn"
                disabled={previewBusyId === activeItem.id}
                onclick={() => void requestPreview(activeItem, true)}>打开</button
              >
            </div>
          </div>
          <div class="bf-lib-title" title={activeItem.raw.file_path}>{activeItem.title}</div>
          <div class="bf-lib-sub" data-testid="bot-library-hero-owner">
            {activeOwnerLabel} · {activeItem.timeLabel}
          </div>
        </div>
      </div>
    {/if}

    {#each sections as sec (sec.heading)}
      {#if sec.list.length > 0}
        <section class="bf-lib-sec">
          <h4 class="bf-lib-h">{sec.heading}</h4>
          <div class="bf-lib-card">
            {#each sec.list as item, idx (`${item.id}:${idx}`)}
              {@const rowThumb = thumbLoader.thumbFor(item.raw, workdirOf(item))}
              <button type="button" class="bf-lib-row" class:is-active={activeItem?.id === item.id} data-testid="bot-library-item-{item.id}" use:thumbLoader.observeNode={item.raw} onclick={() => ((selectedId = item.id), (previewErr = null))}>
                <span class="bf-lib-ico" class:has-thumb={Boolean(rowThumb)}>
                  {#if rowThumb && item.previewKind === 'video'}
                    <video class="bf-lib-row-thumb" src={rowThumb} preload="metadata" muted playsinline tabindex="-1" data-testid="bot-library-thumb-video-{item.id}" onerror={() => thumbLoader.handleThumbError(item.raw, rowThumb)}></video>
                    <span class="bf-lib-play-badge"><UiIcon name="play" size={10} /></span>
                  {:else if rowThumb && item.previewKind === 'image'}
                    <img class="bf-lib-row-thumb" src={rowThumb} alt="" loading="lazy" decoding="async" data-testid="bot-library-thumb-img-{item.id}" onerror={() => thumbLoader.handleThumbError(item.raw, rowThumb)} />
                  {:else}
                    <UiIcon name={item.previewKind === 'video' ? 'video' : item.previewKind === 'audio' ? 'music' : item.kind === 'media' ? 'image' : 'file-text'} size={14} />
                  {/if}
                </span>
                <span class="bf-lib-name">{item.title}</span>
                <span class="bf-lib-time">{item.timeLabel}</span>
              </button>
            {/each}
          </div>
        </section>
      {/if}
    {/each}
  {/if}
</div>

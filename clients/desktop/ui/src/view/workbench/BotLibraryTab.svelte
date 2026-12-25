<script lang="ts">
  import './bot-library-tab.css';
  import { resolveFileSemanticIcon } from '../../lib/file-types';
  import { formatBytes } from '../../lib/format';
  import { t } from '../../lib/i18n/index.svelte';
  import { getCoreEndpoints } from '../../rpc/host_bridge';
  import { connStore } from '../../stores/conn.svelte';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { isCrossDeviceOrAmbiguousOrigin } from '../common/local-media';
  import {
    openPreviewLink,
    resolvePreviewUrl,
    type AttachItem,
    type PreviewTokenInfo,
  } from '../files/file-attach-helpers';
  import * as blm from './bot-library-model';

  interface Props {
    projId?: number | null;
    bot?: BotItem | null;
  }

  let { projId = null, bot = null }: Props = $props();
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
      [rawItems, loadErr] = [[], err instanceof Error ? err.message : '加载资料库失败'];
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
      previewErr = err instanceof Error ? err.message : '导入附件失败';
    } finally {
      importing = false;
    }
  }

  $effect(() => {
    void projId;
    void bot?.id;
    [selectedId, previews, autoTriedIds] = ['', {}, {}];
    if (isLive) void refreshList();
    else rawItems = [];
  });

  $effect(() => {
    void activePreviewUrl;
    heroImgFailed = false;
  });

  $effect(() => {
    const item = activeItem;
    if (!isLive || !item || item.previewKind === 'other' || item.previewKind === 'video') return;
    if (previews[item.id] || autoTriedIds[item.id] || previewBusyId === item.id) return;
    autoTriedIds = { ...autoTriedIds, [item.id]: true };
    void requestPreview(item, false);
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
      previewErr = err instanceof Error ? err.message : '签发预览令牌失败';
    } finally {
      if (previewBusyId === item.id) previewBusyId = null;
    }
  }
</script>

<div class="bf-lib" data-testid="bot-library-tab">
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
            {#each sec.list as item (item.id)}
              <button
                type="button"
                class="bf-lib-row"
                class:is-active={activeItem?.id === item.id}
                data-testid="bot-library-item-{item.id}"
                onclick={() => ((selectedId = item.id), (previewErr = null))}
              >
                <span class="bf-lib-ico"
                  ><UiIcon
                    name={item.previewKind === 'video'
                      ? 'video'
                      : item.previewKind === 'audio'
                        ? 'music'
                        : item.kind === 'media'
                          ? 'image'
                          : 'file-text'}
                    size={14}
                  /></span
                >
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

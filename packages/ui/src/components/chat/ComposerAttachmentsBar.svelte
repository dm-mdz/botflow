<script lang="ts">
  import './composer_attachments_bar.css';
  import { SvelteMap, SvelteSet } from 'svelte/reactivity';
  import { classifyLocalPreviewKind, isArchiveFile } from '../../lib/file_types';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { hostBridge } from '../../app/host_platform_adapter';
  import { chatStore } from '../../bindings/chat.svelte';
  import { connStore } from '../../bindings/conn.svelte';
  import { mediaPreviewStore } from '../../bindings/media_preview.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { workspaceStore } from '../../bindings/workspace.svelte';
  import { UiIcon, buildMediaPreviewTarget, isCrossDeviceOrAmbiguousOrigin, resolveAttachmentLocalPath, routeLocalFileClick, savePreviewFileToHost, toCoreImageOriginalUrl } from '../common';
  import { attachmentKindIcon, attachmentKindLabel, LARGE_FILE_PATH_REF_BYTES, type MsgAttachmentView } from './composer_attachments';
  import ChatFileCard from './ChatFileCard.svelte';
  import { appendImageCacheBuster, buildAttachmentMediaContext, buildBubbleImageLightboxItem, buildBubbleVideoLightboxItem, coreAttachmentCacheKey, hasMintableAttachmentSource, isImageAttachmentView, isLocalPreviewUrl, isPathRefAttachmentView, isVideoAttachmentView, mintAttachmentPreviewUrlViaAction, openUnifiedMediaLightbox, partitionBubbleAttachments, resolveAttachmentOriginalUrl, resolveAttachmentThumbUrl, resolveExistingDownloadTokenUrl, resolveVideoCardViewModel, resolveVideoStreamUrl, shouldAutoMintImageThumb, videoPosterCacheKey, type AttachmentPreviewScope, type ImageLightboxRequest } from './composer_attachments_preview';
  import { clearFailedVideoPosterCache, getCachedVideoPoster, observeVideoPosterElement, probeVideoPoster, seedVideoPosterCache, type VideoPosterMeta } from './video_poster_cache';
  interface Props {
    items: readonly MsgAttachmentView[];
    variant?: 'composer' | 'bubble';
    projId?: number; convId?: number; botId?: number; deviceId?: string;
    projectWorkdir?: string | null; testId?: string;
    onRemove?: (id: string) => void;
    onOpenImageLightbox?: (img: ImageLightboxRequest) => void;
    onOpenNonImageUrl?: (url: string, title?: string) => void;
  }
  let { items, variant = 'composer', projId, convId, botId, deviceId, projectWorkdir = null, testId, onRemove, onOpenImageLightbox, onOpenNonImageUrl }: Props = $props();
  const MAX_CORE_PREVIEW_CACHE = 48, MAX_REMINT_ATTEMPTS = 2, REMINT_BACKOFF_MS = [300, 900] as const;
  const failedThumbKeys = new SvelteSet<string>(), failedMintKeys = new SvelteSet<string>(), thumbOrigFallbackKeys = new SvelteSet<string>();
  const remintingKeys = new SvelteSet<string>(), skipStaticThumbKeys = new SvelteSet<string>();
  const coreResolvedUrls = new SvelteMap<string, string>(), videoPosterByKey = new SvelteMap<string, VideoPosterMeta>();
  const coreRequestedKeys = new Set<string>(), remintAttempts = new Map<string, number>(), inFlightRemints = new Set<string>();
  const remintTimers = new Set<ReturnType<typeof setTimeout>>(), videoProbedKeys = new Set<string>();
  let remintBustSeq = 0, destroyed = false, downloadingId = $state<string | null>(null), downloadErr = $state<string | null>(null), lastConnStatus = connStore.status;

  $effect(() => () => {
    destroyed = true;
    for (const timer of remintTimers) clearTimeout(timer);
    remintTimers.clear();
  });
  const clearFailedThumbsForAtt = (attId: string): void => {
    const prefix = `${attId}:`;
    for (const k of Array.from(failedThumbKeys)) if (k.startsWith(prefix)) failedThumbKeys.delete(k);
  };
  function handleThumbLoad(attId: string, reqKey: string, loadedUrl: string): void {
    if (!isLocalPreviewUrl(loadedUrl)) { remintAttempts.delete(reqKey); failedMintKeys.delete(reqKey); clearFailedThumbsForAtt(attId); }
  }
  function scheduleImageRemint(att: MsgAttachmentView, reqKey: string, failedUrl: string, nextAttempt: number, immediate = false): void {
    if (destroyed || inFlightRemints.has(reqKey)) return;
    remintAttempts.set(reqKey, nextAttempt); inFlightRemints.add(reqKey); skipStaticThumbKeys.add(reqKey);
    coreRequestedKeys.add(reqKey); failedMintKeys.delete(reqKey); remintingKeys.add(reqKey);
    const execute = (): void => {
      if (destroyed) {
        inFlightRemints.delete(reqKey);
        remintingKeys.delete(reqKey);
        return;
      }
      void mintAttachmentPreviewUrl(att, failedUrl).catch(() => null).then((url) => {
        inFlightRemints.delete(reqKey);
        if (destroyed) return;
        if (url) {
          remintingKeys.delete(reqKey);
          clearFailedThumbsForAtt(att.id);
          return;
        }
        if (nextAttempt < MAX_REMINT_ATTEMPTS) scheduleImageRemint(att, reqKey, failedUrl, nextAttempt + 1);
        else { remintingKeys.delete(reqKey); failedMintKeys.add(reqKey); }
      });
    };
    const delayMs = immediate ? 0 : (REMINT_BACKOFF_MS[nextAttempt - 1] ?? 900);
    if (delayMs <= 0) return execute();
    const timer = setTimeout(() => { remintTimers.delete(timer); execute(); }, delayMs);
    remintTimers.add(timer);
  }
  function resolveEffectiveThumbUrl(att: MsgAttachmentView, reqKey: string): string | null {
    return resolveAttachmentThumbUrl(att, previewScope, coreResolvedUrls, { preferOriginal: thumbOrigFallbackKeys.has(reqKey), allowLocalFallback: failedMintKeys.has(reqKey) && hostBridge.formFactor === 'desktop', skipStaticUrls: skipStaticThumbKeys.has(reqKey) });
  }
  function handleThumbError(att: MsgAttachmentView, reqKey: string, thumbKey: string, failedUrl: string): void {
    failedThumbKeys.add(thumbKey);
    if (variant !== 'bubble' || att.size > LARGE_FILE_PATH_REF_BYTES) return;
    if (/[?&]thumb=1\b/i.test(failedUrl) && !thumbOrigFallbackKeys.has(reqKey)) {
      thumbOrigFallbackKeys.add(reqKey);
      return;
    }
    const cachedCore = coreResolvedUrls.get(reqKey);
    if (cachedCore && (cachedCore === failedUrl || toCoreImageOriginalUrl(cachedCore) === toCoreImageOriginalUrl(failedUrl) || /\/file\//i.test(failedUrl))) coreResolvedUrls.delete(reqKey);
    if (!hasMintableAttachmentSource(att, effectiveWorkdir)) return;
    skipStaticThumbKeys.add(reqKey);
    if (inFlightRemints.has(reqKey)) return;
    const attempts = remintAttempts.get(reqKey) ?? 0;
    if (attempts >= MAX_REMINT_ATTEMPTS) {
      failedMintKeys.add(reqKey);
      return;
    }
    scheduleImageRemint(att, reqKey, failedUrl, attempts + 1);
  }
  function handleManualRetry(att: MsgAttachmentView, reqKey: string, ev: MouseEvent): void {
    ev.stopPropagation();
    remintAttempts.delete(reqKey); failedMintKeys.delete(reqKey); clearFailedThumbsForAtt(att.id);
    coreResolvedUrls.delete(reqKey); inFlightRemints.delete(reqKey); skipStaticThumbKeys.add(reqKey);
    scheduleImageRemint(att, reqKey, '', 1, true);
  }

  function rememberCoreResolvedUrl(key: string, url: string): void {
    failedMintKeys.delete(key);
    coreResolvedUrls.delete(key);
    coreResolvedUrls.set(key, url);
    while (coreResolvedUrls.size > MAX_CORE_PREVIEW_CACHE) {
      const oldest = coreResolvedUrls.keys().next().value;
      if (oldest === undefined) break;
      coreResolvedUrls.delete(oldest);
      coreRequestedKeys.delete(oldest);
    }
  }

  const effectiveProjId = $derived.by(() => {
    if (projId && projId > 0) return projId;
    const pid = convId && convId > 0 ? chatStore.getConversation(convId)?.projId : 0;
    if (pid && pid > 0) return pid;
    return routerStore.projId > 0 ? routerStore.projId : (workspaceStore.projects[0]?.id ?? 0);
  });
  const effectiveWorkdir = $derived(projectWorkdir || (effectiveProjId > 0 ? workspaceStore.getProject(effectiveProjId)?.workspacePath : workspaceStore.projects[0]?.workspacePath) || null);
  const previewScope = $derived<AttachmentPreviewScope>({ effectiveProjId, convId, botId, deviceId, effectiveWorkdir });
  const partitioned = $derived(variant === 'bubble' ? partitionBubbleAttachments(items) : null);

  async function mintAttachmentPreviewUrl(att: MsgAttachmentView, failedUrl?: string): Promise<string | null> {
    const minted = await mintAttachmentPreviewUrlViaAction(att, previewScope);
    if (!minted) return null;
    const sameUrl = Boolean(failedUrl && (minted.url === failedUrl || toCoreImageOriginalUrl(minted.url) === toCoreImageOriginalUrl(failedUrl)));
    const finalUrl = sameUrl ? appendImageCacheBuster(minted.url, ++remintBustSeq) : minted.url;
    rememberCoreResolvedUrl(minted.cacheKey, finalUrl);
    return finalUrl;
  }
  const mintOriginalImageUrl = async (att: MsgAttachmentView): Promise<string | null> => {
    const url = await mintAttachmentPreviewUrl(att);
    return url ? toCoreImageOriginalUrl(url) : null;
  };

  async function ensureVideoPoster(att: MsgAttachmentView): Promise<void> {
    const pKey = videoPosterCacheKey(att, resolveAttachmentLocalPath(att.path, effectiveWorkdir));
    const cached = getCachedVideoPoster(pKey);
    if (cached) {
      videoPosterByKey.set(pKey, cached);
      return;
    }
    if (videoProbedKeys.has(pKey)) return;
    videoProbedKeys.add(pKey);
    let streamUrl = resolveVideoStreamUrl(att, previewScope, coreResolvedUrls);
    if (!streamUrl && hasMintableAttachmentSource(att, effectiveWorkdir)) streamUrl = await mintAttachmentPreviewUrl(att).catch(() => null);
    if (!streamUrl) {
      const failed: VideoPosterMeta = { status: 'failed' };
      seedVideoPosterCache(pKey, failed); videoPosterByKey.set(pKey, failed); videoProbedKeys.delete(pKey);
      return;
    }
    videoPosterByKey.set(pKey, await probeVideoPoster(pKey, streamUrl));
  }
  function observeVideoTile(el: HTMLElement, att: MsgAttachmentView): { destroy: () => void } {
    const pKey = videoPosterCacheKey(att, resolveAttachmentLocalPath(att.path, effectiveWorkdir));
    const cached = getCachedVideoPoster(pKey);
    if (cached) {
      videoPosterByKey.set(pKey, cached);
      return { destroy: () => {} };
    }
    return { destroy: observeVideoPosterElement(el, () => { void ensureVideoPoster(att); }) };
  }
  $effect(() => {
    const status = connStore.status;
    if (status === 'connected' && lastConnStatus !== 'connected') {
      for (const k of failedMintKeys) coreRequestedKeys.delete(k);
      failedMintKeys.clear(); failedThumbKeys.clear(); thumbOrigFallbackKeys.clear(); skipStaticThumbKeys.clear();
      remintAttempts.clear(); inFlightRemints.clear(); remintingKeys.clear();
      for (const timer of remintTimers) clearTimeout(timer);
      remintTimers.clear(); clearFailedVideoPosterCache();
      for (const [k, meta] of Array.from(videoPosterByKey.entries())) if (meta.status === 'failed') { videoPosterByKey.delete(k); videoProbedKeys.delete(k); }
      for (const att of partitioned?.videoItems ?? []) {
        const pKey = videoPosterCacheKey(att, resolveAttachmentLocalPath(att.path, effectiveWorkdir));
        if (videoPosterByKey.get(pKey)?.status !== 'ready') { videoProbedKeys.delete(pKey); void ensureVideoPoster(att); }
      }
    }
    lastConnStatus = status;
  });
  $effect(() => {
    void effectiveProjId; void connStore.status;
    for (const att of items) {
      const reqKey = shouldAutoMintImageThumb(att, previewScope);
      if (!reqKey || coreRequestedKeys.has(reqKey)) continue;
      coreRequestedKeys.add(reqKey);
      if (coreRequestedKeys.size > MAX_CORE_PREVIEW_CACHE * 2) {
        const oldestReq = coreRequestedKeys.values().next().value;
        if (oldestReq !== undefined) coreRequestedKeys.delete(oldestReq);
      }
      void mintAttachmentPreviewUrl(att).then((url) => { if (!url) failedMintKeys.add(reqKey); }).catch(() => { failedMintKeys.add(reqKey); });
    }
  });

  async function previewAttachment(att: MsgAttachmentView, itemIdx?: number): Promise<void> {
    const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir);
    const ctx = buildAttachmentMediaContext(att, previewScope);
    const targetPath = absPath ?? att.path ?? '';
    if (isImageAttachmentView(att)) {
      const group = variant === 'bubble' && partitioned ? partitioned.imageItems : [att];
      const idx = itemIdx !== undefined && itemIdx >= 0 && itemIdx < group.length ? itemIdx : Math.max(0, group.findIndex((item) => item.id === att.id));
      if (onOpenImageLightbox && !resolveAttachmentOriginalUrl(att, previewScope, coreResolvedUrls) && hasMintableAttachmentSource(att, effectiveWorkdir)) await mintOriginalImageUrl(att).catch(() => null);
      const galleryItems = group.map((item) => buildBubbleImageLightboxItem(item, previewScope, coreResolvedUrls, mintOriginalImageUrl, { allowLocalFallback: failedMintKeys.has(coreAttachmentCacheKey(item, resolveAttachmentLocalPath(item.path, effectiveWorkdir))) && hostBridge.formFactor === 'desktop' }));
      const primary = galleryItems[idx] ?? galleryItems[0];
      if (primary && (primary.src || primary.fallbackSrc || hasMintableAttachmentSource(att, effectiveWorkdir))) {
        openUnifiedMediaLightbox({ ...primary, ...(galleryItems.length > 1 ? { items: galleryItems, initialIndex: idx } : {}) }, onOpenImageLightbox);
        return;
      }
    }
    if (isVideoAttachmentView(att)) {
      const pKey = videoPosterCacheKey(att, absPath);
      const meta = videoPosterByKey.get(pKey) ?? getCachedVideoPoster(pKey);
      if (meta?.status === 'failed') {
        clearFailedVideoPosterCache();
        videoPosterByKey.delete(pKey);
        videoProbedKeys.delete(pKey);
      }
      openUnifiedMediaLightbox(buildBubbleVideoLightboxItem(att, previewScope, coreResolvedUrls, meta, mintAttachmentPreviewUrl), onOpenImageLightbox);
      return;
    }
    const previewKind = classifyLocalPreviewKind(targetPath || att.name);
    const isTextLikeAtt = previewKind === 'markdown' || previewKind === 'text' || previewKind === 'code' || /^(text\/(?!html\b)|application\/(json|xml))/i.test(att.mime ?? '');
    if (!targetPath && !att.sha256 && /^https?:\/\//i.test(att.previewUrl ?? '') && !isTextLikeAtt && onOpenNonImageUrl && att.previewUrl) {
      onOpenNonImageUrl(att.previewUrl, att.name);
      return;
    }
    if (!isArchiveFile(targetPath || att.name, att.mime) && targetPath && routeLocalFileClick(targetPath, effectiveWorkdir, ctx)) return;
    if (targetPath || att.sha256 || att.previewUrl) {
      const target = buildMediaPreviewTarget(targetPath || att.name, ctx);
      const kind = target.kind === 'external' && /^text\/(x-)?markdown/i.test(att.mime ?? '') ? 'markdown' : target.kind === 'external' && isTextLikeAtt ? 'text' : target.kind;
      mediaPreviewStore.openWorkbenchFile({ ...target, kind, name: att.name, ...(att.mime ? { mimeType: att.mime } : {}), ...(att.size > 0 ? { sizeBytes: att.size } : {}), url: target.url || att.previewUrl || '' });
      routerStore.openWorkbenchTab('preview');
      return;
    }
    if (targetPath) void hostBridge.openExternalPath(targetPath);
  }

  function openFileInOs(att: MsgAttachmentView, ev: MouseEvent): void {
    ev.stopPropagation();
    const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir) ?? att.path ?? '';
    if (absPath) void hostBridge.openExternalPath(absPath);
  }

  async function downloadAttachment(att: MsgAttachmentView, ev: MouseEvent, dlKey = att.id): Promise<void> {
    ev.stopPropagation();
    if (downloadingId) return;
    downloadingId = dlKey;
    downloadErr = null;
    try {
      const tokenUrl = resolveExistingDownloadTokenUrl(att, effectiveWorkdir, coreResolvedUrls) || ((await mintAttachmentPreviewUrl(att)) ?? '');
      const res = await savePreviewFileToHost({ tokenUrl, fileName: att.name, mimeType: att.mime, ...(att.size > 0 ? { sizeBytes: att.size } : {}), reissueToken: () => mintAttachmentPreviewUrl(att) });
      if (!res.ok) downloadErr = res.error ?? '保存文件失败';
    } catch (err) {
      downloadErr = err instanceof Error ? err.message : '保存文件失败';
    } finally {
      downloadingId = null;
    }
  }
</script>

{#if items.length > 0 && variant === 'composer'}
  <div class="bf-cp-atts" data-testid={testId ?? 'composer-attachments'}>
    {#each items as att, idx (`${att.id}:${idx}`)}
      {@const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir)}
      {@const reqKey = coreAttachmentCacheKey(att, absPath)}
      {@const thumbUrl = resolveEffectiveThumbUrl(att, reqKey)}
      {@const thumbKey = `${att.id}:${idx}:${thumbUrl ?? ''}`}
      {@const showThumb = thumbUrl !== null && !failedThumbKeys.has(thumbKey)}
      {#if showThumb && thumbUrl}
        <div class="bf-cp-att is-image-thumb" title={att.path ?? att.name} data-testid="composer-att-thumb-{att.id}">
          <button type="button" class="bf-cp-att-main is-thumb-hit" aria-label="预览 {att.name}" data-testid="composer-att-preview-{att.id}" onclick={() => void previewAttachment(att)}>
            <img src={thumbUrl} alt={att.name} class="bf-cp-att-thumb" onerror={() => handleThumbError(att, reqKey, thumbKey, thumbUrl)} />
          </button>
          {#if onRemove}
            <button type="button" class="bf-cp-att-rm is-thumb-rm" aria-label="移除附件 {att.name}" data-testid="composer-att-remove-{att.id}" onclick={() => onRemove(att.id)}><UiIcon name="x" size={10} /></button>
          {/if}
        </div>
      {:else}
        <div class="bf-cp-att" title={att.path ?? att.name}>
          <button type="button" class="bf-cp-att-main" aria-label="预览 {att.name}" data-testid="composer-att-preview-{att.id}" onclick={() => void previewAttachment(att)}>
            <span class="bf-cp-att-ico"><UiIcon name={attachmentKindIcon(att.kind, att.mime, att.name)} size={14} /></span>
            <span class="bf-cp-att-kind">{attachmentKindLabel(att.kind, att.mime, att.name)}</span>
            {#if isPathRefAttachmentView(att)}<span class="bf-att-pathref" data-testid="att-path-ref-badge-{att.id}">路径引用</span>{/if}
            <span class="bf-cp-att-name">{att.name}</span>
          </button>
          {#if onRemove}
            <button type="button" class="bf-cp-att-rm" aria-label="移除附件 {att.name}" data-testid="composer-att-remove-{att.id}" onclick={() => onRemove(att.id)}><UiIcon name="x" size={12} /></button>
          {/if}
        </div>
      {/if}
    {/each}
  </div>
{:else if items.length > 0 && partitioned}
  <div class="bf-msg-att-group" data-testid={testId}>
    {#if partitioned.imageItems.length > 0}
      <div class="bf-msg-img-grid" data-layout={partitioned.gridLayout} data-unified-feishu-gallery="true" data-testid="msg-image-gallery">
        {#each partitioned.imageItems as att, idx (`${att.id}:${idx}`)}
          {@const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir)}
          {@const reqKey = coreAttachmentCacheKey(att, absPath)}
          {@const thumbUrl = resolveEffectiveThumbUrl(att, reqKey)}
          {@const thumbKey = `${att.id}:${idx}:${thumbUrl ?? ''}`}
          {@const thumbFailed = thumbUrl !== null && failedThumbKeys.has(thumbKey)}
          {@const showThumb = thumbUrl !== null && !thumbFailed}
          {@const isReminting = remintingKeys.has(reqKey)}
          {@const canRetry = hasMintableAttachmentSource(att, effectiveWorkdir) && att.size <= LARGE_FILE_PATH_REF_BYTES}
          {@const isFallback = !isReminting && (thumbFailed || failedMintKeys.has(reqKey) || (!thumbUrl && !hasMintableAttachmentSource(att, effectiveWorkdir)))}
          {#if !showThumb && isFallback && canRetry}
            <div class="bf-msg-img-tile is-fallback" class:is-grid-tile={partitioned.imageItems.length >= 2} data-testid="msg-att-preview-{att.id}">
              <span class="bf-msg-img-placeholder" data-testid="msg-img-fallback-{att.id}"><UiIcon name="image" size={20} /><button type="button" class="bf-msg-img-retry-btn" data-testid="chat-att-retry-btn" onclick={(ev) => handleManualRetry(att, reqKey, ev)}><UiIcon name="refresh" size={12} /><span>{t('重试')}</span></button></span>
            </div>
          {:else}
            <button type="button" class="bf-msg-img-tile" class:is-grid-tile={partitioned.imageItems.length >= 2} class:is-loading={!showThumb && !isFallback} class:is-fallback={!showThumb && isFallback} aria-label={isEn() ? 'View full image' : '查看原图'} data-testid="msg-att-preview-{att.id}" onclick={() => void previewAttachment(att, idx)}>
              {#if showThumb && thumbUrl}
                <img src={thumbUrl} alt={att.name} loading="lazy" decoding="async" class="bf-msg-img-thumb bf-msg-att-thumb" data-testid="msg-img-thumb-{att.id}" onload={() => handleThumbLoad(att.id, reqKey, thumbUrl)} onerror={() => handleThumbError(att, reqKey, thumbKey, thumbUrl)} />
              {:else if isFallback}
                <span class="bf-msg-img-placeholder" data-testid="msg-img-fallback-{att.id}"><UiIcon name="image" size={20} /><span>{isEn() ? 'Tap to view' : '点击查看原图'}</span></span>
              {:else}
                <span class="bf-msg-img-placeholder" data-testid="msg-img-loading-{att.id}"><UiIcon name="image" size={20} /></span>
              {/if}
            </button>
          {/if}
        {/each}
      </div>
    {/if}
    {#if partitioned.videoItems.length > 0}
      <div class="bf-msg-vid-list" data-testid="msg-video-gallery">
        {#each partitioned.videoItems as att, idx (`${att.id}:${idx}`)}
          {@const vc = resolveVideoCardViewModel(att, effectiveWorkdir, videoPosterByKey)}
          <button type="button" class="bf-msg-vid-card" class:is-fallback={vc.isFallback} data-testid="msg-att-preview-{att.id}" data-orientation={vc.orient} style:--bf-vid-ar={vc.aspectCss} aria-label={isEn() ? 'Play video' : '播放视频'} use:observeVideoTile={att} onclick={() => void previewAttachment(att)}>
            {#if vc.posterSrc}<img src={vc.posterSrc} alt="" loading="lazy" decoding="async" class="bf-msg-vid-poster" data-testid="msg-vid-poster-{att.id}" />{/if}
            <span class="bf-msg-vid-play" aria-hidden="true" data-testid="msg-vid-play-overlay-{att.id}"><UiIcon name="play" size={20} /></span>
            <span class="bf-msg-vid-badge" data-testid="msg-vid-duration-{att.id}"><UiIcon name="video" size={12} />{#if vc.durText}<span>{vc.durText}</span>{/if}</span>
          </button>
        {/each}
      </div>
    {/if}
    {#if partitioned.fileItems.length > 0}
      <div class="bf-msg-atts">
        {#each partitioned.fileItems as att, idx (`${att.id}:${idx}`)}
          {@const dlKey = `${att.id}:${idx}`}
          {@const hasSource = Boolean(att.path || att.sha256 || att.previewUrl)}
          {@const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir) ?? att.path ?? ''}
          {@const canOpenLocal = Boolean(absPath && hostBridge.formFactor !== 'phone' && !isCrossDeviceOrAmbiguousOrigin(absPath, buildAttachmentMediaContext(att, previewScope)))}
          <ChatFileCard {att} downloading={downloadingId === dlKey} canPreview={hasSource} canDownload={hasSource} {canOpenLocal} onPreview={(a) => void previewAttachment(a)} onDownload={(a, ev) => void downloadAttachment(a, ev, dlKey)} onOpenLocal={openFileInOs} />
        {/each}
        {#if downloadErr}<span class="bf-msg-att-err" role="alert" data-testid="attachment-download-error">{downloadErr}</span>{/if}
      </div>
    {/if}
  </div>
{/if}

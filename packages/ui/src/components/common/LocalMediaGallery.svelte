<script lang="ts">
  import { untrack } from 'svelte';
  import './local_media_gallery.css';
  import { isEn } from '../../lib/i18n/index.svelte';
  import { hostBridge, isControlOnlyHost } from '../../app/host_platform_adapter';
  import { clusterStore } from '../../bindings/cluster.svelte';
  import { filesStore, type FileAttachmentItem } from '../../bindings/files.svelte';
  import { mediaPreviewStore, type MediaPreviewTarget } from '../../bindings/media_preview.svelte';
  import { overlayGate } from '../../bindings/overlay_gate.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { isCoreFilePreviewUrl, isCrossDeviceOrAmbiguousOrigin } from './local_media';
  import { executeLightboxSaveOriginal, releaseVideoElement, type LightboxSaveErrorBanner } from './lightbox_media_ops';
  import {
    buildFileItemPreviewTarget, clampGalleryIndex, createLightboxGestureController, formatLightboxDismissStyle,
    formatLightboxTokenError, formatLightboxTransform, formatOriginalSizeLabel, formatVideoPlaybackError,
    hasMintableRemoteIdentifier, isMobileTouchLightboxHost, readLightboxCompactViewport, registerLightboxPhoneBack, requestLightboxTokenUrl,
    resolveLightboxDownloadBaseUrl, resolveLightboxUrls, shareLightboxTarget, shouldAutoMintFullResToken, stepGalleryZoom,
  } from './local_media_gallery_helpers';
  import UiIcon from './UiIcon.svelte';

  interface Props { image?: MediaPreviewTarget | null; items?: FileAttachmentItem[]; initialIndex?: number; layout?: 'desktop' | 'compact'; onClose?: () => void; }
  let { image, items, initialIndex = 0, layout, onClose }: Props = $props();
  let dialogEl: HTMLDialogElement | undefined = $state(), stageEl: HTMLDivElement | undefined = $state(), imgEl: HTMLImageElement | undefined = $state(), videoEl: HTMLVideoElement | undefined = $state();
  let narrowViewport = $state(readLightboxCompactViewport(hostBridge.formFactor)), currentIndex = $state(0), retryTick = $state(0), filePreviewUrl = $state(''), mintedTokenUrl = $state('');
  let ui = $state({
    zoom: 1, fitMode: 'fit' as 'fit' | 'actual', rotation: 0, hudVisible: true,
    panX: 0, panY: 0, dragX: 0, dragY: 0, dragging: false,
    loadFailed: false, originalLoadFailed: false, thumbLoadFailed: false, originalLoaded: false, viewingOriginal: true,
    forceRemint: false, autoRemintAttempted: false, tokenLoading: false, tokenError: null as string | null,
    downloading: false, downloadSaved: false, downloadErr: null as LightboxSaveErrorBanner | null,
    toast: null as { text: string; tone: 'ok' | 'err' } | null,
  });
  const rt = { reqSeq: 0, routeKey: '', lastTapAt: 0, tapTimer: null as ReturnType<typeof setTimeout> | null, toastTimer: null as ReturnType<typeof setTimeout> | null };
  const isCompactLayout = $derived(layout !== undefined ? layout === 'compact' : (isMobileTouchLightboxHost() || narrowViewport));
  const rootTarget = $derived<MediaPreviewTarget | null>(image !== undefined ? image : mediaPreviewStore.lightbox);
  const mediaGallerySlides = $derived<readonly MediaPreviewTarget[] | null>(!items?.length && rootTarget?.gallery && rootTarget.gallery.length > 0 ? rootTarget.gallery : null);
  const slideCount = $derived(items?.length || mediaGallerySlides?.length || 0);
  const activeFileItem = $derived(items && items.length > 0 ? (items[currentIndex] ?? null) : null);
  $effect(() => {
    if (typeof window === 'undefined') return;
    const mq = typeof window.matchMedia === 'function' ? window.matchMedia('(max-width: 640px)') : null;
    const onChange = (): void => { narrowViewport = readLightboxCompactViewport(hostBridge.formFactor); };
    mq?.addEventListener?.('change', onChange);
    window.addEventListener('resize', onChange);
    return () => {
      mq?.removeEventListener?.('change', onChange);
      window.removeEventListener('resize', onChange);
    };
  });
  $effect(() => {
    if (items && items.length > 0) untrack(() => { currentIndex = clampGalleryIndex(initialIndex, items.length); });
    else if (mediaGallerySlides?.length) untrack(() => { currentIndex = clampGalleryIndex(rootTarget?.galleryIndex ?? 0, mediaGallerySlides.length); });
  });
  $effect(() => {
    const item = activeFileItem;
    if (!item) return untrack(() => { filePreviewUrl = ''; });
    let alive = true;
    void filesStore.getPreviewUrl(item.id).then((u) => { if (alive) filePreviewUrl = u; }).catch(() => { if (alive) filePreviewUrl = ''; });
    return () => { alive = false; };
  });
  const activeImage = $derived.by<MediaPreviewTarget | null>(() => {
    const base = activeFileItem ? buildFileItemPreviewTarget(activeFileItem, filePreviewUrl)
      : mediaGallerySlides?.length ? (mediaGallerySlides[clampGalleryIndex(currentIndex, mediaGallerySlides.length)] ?? rootTarget) : rootTarget;
    if (!base || base.deviceId || !isControlOnlyHost()) return base;
    const primaryDev = String(clusterStore.status?.primaryDeviceId ?? '').trim();
    return primaryDev ? { ...base, deviceId: primaryDev } : base;
  });
  const isCrossOriginTarget = $derived(activeImage ? isCrossDeviceOrAmbiguousOrigin(activeImage.path, activeImage) : false);
  const isVideoTarget = $derived(activeImage?.kind === 'video');
  $effect(() => {
    const target = activeImage;
    void retryTick;
    const force = untrack(() => ui.forceRemint);
    const seq = ++rt.reqSeq;
    untrack(() => {
      mintedTokenUrl = '';
      Object.assign(ui, { tokenError: null, downloadErr: null, downloadSaved: false, loadFailed: false });
    });
    const staleCoreImg = Boolean(target && target.kind === 'image' && hasMintableRemoteIdentifier(target) && (isCoreFilePreviewUrl(target.originalUrl) || isCoreFilePreviewUrl(target.url)));
    const shouldMint = Boolean(target && (force || staleCoreImg ? hasMintableRemoteIdentifier(target) : shouldAutoMintFullResToken(target, isCrossDeviceOrAmbiguousOrigin(target.path, target))));
    if (!target || !shouldMint) return untrack(() => { Object.assign(ui, { tokenLoading: false, forceRemint: false }); });
    const controller = new AbortController();
    untrack(() => { ui.tokenLoading = true; });
    void requestLightboxTokenUrl(target, controller.signal)
      .then((url) => {
        if (seq !== rt.reqSeq || controller.signal.aborted) return;
        if (url) {
          Object.assign(ui, { originalLoadFailed: false, thumbLoadFailed: false, loadFailed: false, viewingOriginal: true, forceRemint: false });
          mintedTokenUrl = url;
        } else {
          ui.forceRemint = false;
          const hasUsableThumb = Boolean(resolveLightboxUrls(target, '', isCrossOriginTarget).thumbUrl && !ui.thumbLoadFailed);
          if (!hasUsableThumb) ui.tokenError = target.kind === 'video' ? (isEn() ? 'Unable to load video link' : '无法获取视频播放链接') : (isEn() ? 'Unable to load image link' : '无法获取图片预览链接');
        }
      })
      .catch((err: unknown) => {
        if (seq !== rt.reqSeq || controller.signal.aborted) return;
        ui.forceRemint = false;
        const hasUsableThumb = Boolean(resolveLightboxUrls(target, '', isCrossOriginTarget).thumbUrl && !ui.thumbLoadFailed);
        if (!hasUsableThumb) ui.tokenError = formatLightboxTokenError(err, target.kind === 'video');
      })
      .finally(() => { if (seq === rt.reqSeq) ui.tokenLoading = false; });
    return () => {
      controller.abort();
      if (seq === rt.reqSeq) rt.reqSeq += 1;
    };
  });
  const resolvedUrls = $derived(resolveLightboxUrls(activeImage, mintedTokenUrl, isCrossOriginTarget));
  const thumbImageUrl = $derived(resolvedUrls.thumbUrl);
  const originalImageUrl = $derived(resolvedUrls.originalUrl);
  const videoStreamUrl = $derived(isVideoTarget ? (originalImageUrl || thumbImageUrl) : '');
  const hasDistinctOriginal = $derived(Boolean(activeImage?.kind === 'image' && originalImageUrl && thumbImageUrl && originalImageUrl !== thumbImageUrl));
  const displayedImageUrl = $derived(ui.viewingOriginal && originalImageUrl && !ui.originalLoadFailed ? originalImageUrl : thumbImageUrl);
  const showViewOriginalPill = $derived(Boolean(activeImage?.kind === 'image' && hasDistinctOriginal && (!ui.viewingOriginal || ui.originalLoadFailed || !ui.originalLoaded)));
  const originalSizeSuffix = $derived(formatOriginalSizeLabel(activeImage?.sizeBytes));
  const imgTransformStyle = $derived(formatLightboxTransform(ui));
  const dialogDismissStyle = $derived(formatLightboxDismissStyle(ui.dragY));
  const activeKey = $derived(activeFileItem ? `file:${activeFileItem.id}` : activeImage ? `img:${currentIndex}:${activeImage.path}:${activeImage.url}` : '');
  function clearTimers(): void {
    if (rt.tapTimer !== null) clearTimeout(rt.tapTimer);
    if (rt.toastTimer !== null) clearTimeout(rt.toastTimer);
    Object.assign(rt, { tapTimer: null, toastTimer: null });
  }
  function showToast(text: string, tone: 'ok' | 'err' = 'ok'): void {
    if (rt.toastTimer !== null) clearTimeout(rt.toastTimer);
    ui.toast = { text, tone };
    rt.toastTimer = setTimeout(() => {
      rt.toastTimer = null;
      ui.toast = null;
    }, 1800);
  }
  function stepSlide(delta: -1 | 1): void {
    if (slideCount <= 1) return;
    currentIndex = clampGalleryIndex(currentIndex + delta, slideCount);
    Object.assign(ui, { zoom: 1, panX: 0, panY: 0, dragX: 0, dragY: 0, dragging: false });
  }
  const gesture = createLightboxGestureController({
    isDisabled: () => isVideoTarget,
    getState: () => ({ zoom: ui.zoom, panX: ui.panX, panY: ui.panY, dragX: ui.dragX, dragY: ui.dragY, dragging: ui.dragging, index: currentIndex, count: slideCount }),
    getBounds: (zoom) => ({
      maxX: Math.max(0, Math.round(((imgEl?.clientWidth || stageEl?.clientWidth || 390) * (zoom - 1)) / 2)),
      maxY: Math.max(0, Math.round(((imgEl?.clientHeight || stageEl?.clientHeight || 600) * (zoom - 1)) / 2)),
    }),
    patch: (next) => { Object.assign(ui, next); },
    onStepSlide: stepSlide,
    onDismiss: () => closeLightbox(),
  });
  function resetViewState(preferOriginal = true): void {
    clearTimers();
    rt.lastTapAt = 0;
    gesture.reset();
    Object.assign(ui, {
      zoom: 1, fitMode: 'fit' as const, rotation: 0, hudVisible: true, panX: 0, panY: 0, dragX: 0, dragY: 0, dragging: false,
      loadFailed: false, originalLoadFailed: false, thumbLoadFailed: false, originalLoaded: false, viewingOriginal: preferOriginal, forceRemint: false, autoRemintAttempted: false, downloadErr: null, downloadSaved: false, toast: null,
    });
  }
  $effect(() => { if (activeImage) return overlayGate.acquire('modal:media-gallery'); });
  $effect(() => {
    const el = videoEl;
    void activeKey;
    return () => { releaseVideoElement(el); };
  });
  $effect(() => {
    const key = activeKey;
    const el = dialogEl;
    if (!el) return;
    if (key) {
      const target = untrack(() => activeImage);
      untrack(() => { resetViewState(target?.preferOriginal !== false); });
      if (!el.open && typeof el.showModal === 'function') el.showModal();
    } else if (el.open) el.close();
  });
  $effect(() => {
    const routeKey = `${routerStore.activePane}|${routerStore.settingsOpen ? 1 : 0}`;
    if (!rt.routeKey) return void (rt.routeKey = routeKey);
    if (routeKey !== rt.routeKey) {
      rt.routeKey = routeKey;
      if (activeKey) closeLightbox();
    }
  });
  $effect(() => {
    if (!activeKey || typeof window === 'undefined') return;
    const onKey = (ev: KeyboardEvent): void => {
      if (ev.key === 'Escape') {
        ev.preventDefault();
        ev.stopPropagation();
        closeLightbox();
      } else if (ev.key === 'ArrowLeft' && slideCount > 1 && currentIndex > 0) {
        ev.preventDefault();
        stepSlide(-1);
      } else if (ev.key === 'ArrowRight' && slideCount > 1 && currentIndex < slideCount - 1) {
        ev.preventDefault();
        stepSlide(1);
      }
    };
    window.addEventListener('keydown', onKey, true);
    const unsubBack = registerLightboxPhoneBack(() => Boolean(activeKey), closeLightbox);
    return () => {
      window.removeEventListener('keydown', onKey, true);
      unsubBack();
      clearTimers();
    };
  });
  const toggleFitOrActual = (): void => { Object.assign(ui, { fitMode: ui.fitMode === 'fit' && ui.zoom === 1 ? 'actual' : 'fit', zoom: 1, panX: 0, panY: 0 }); };
  function handleViewOriginal(): void {
    Object.assign(ui, { loadFailed: false, originalLoadFailed: false, viewingOriginal: true });
    if ((!originalImageUrl || !mintedTokenUrl) && activeImage && hasMintableRemoteIdentifier(activeImage)) {
      ui.forceRemint = true;
      retryTick += 1;
    }
  }
  function handleStageTap(ev: MouseEvent): void {
    if (!isCompactLayout || isVideoTarget || (ev.target as HTMLElement | null)?.closest('button') || gesture.shouldSuppressClick()) return;
    const now = Date.now();
    if (rt.lastTapAt > 0 && now - rt.lastTapAt <= 320) {
      if (rt.tapTimer !== null) clearTimeout(rt.tapTimer);
      Object.assign(rt, { tapTimer: null, lastTapAt: 0 });
      Object.assign(ui, { zoom: ui.zoom > 1 ? 1 : 2, panX: 0, panY: 0 });
      return;
    }
    rt.lastTapAt = now;
    if (rt.tapTimer !== null) clearTimeout(rt.tapTimer);
    rt.tapTimer = setTimeout(() => {
      Object.assign(rt, { tapTimer: null, lastTapAt: 0 });
      ui.hudVisible = !ui.hudVisible;
    }, 320);
  }
  async function handleDownloadOriginal(): Promise<void> {
    if (!activeImage || ui.downloading) return;
    Object.assign(ui, { downloading: true, downloadSaved: false, downloadErr: null });
    const res = await executeLightboxSaveOriginal({
      tokenUrl: resolveLightboxDownloadBaseUrl(originalImageUrl, mintedTokenUrl), resolveTokenUrl: async () => (await requestLightboxTokenUrl(activeImage)) ?? '',
      fileName: activeImage.name, mimeType: activeImage.mimeType, sizeBytes: activeImage.sizeBytes, reissueToken: () => requestLightboxTokenUrl(activeImage),
      canOpenLocalExternal: !isCrossOriginTarget && Boolean(activeImage.path), isVideo: isVideoTarget, isEn: isEn(),
    });
    Object.assign(ui, { downloadSaved: res.ok, downloadErr: res.ok ? null : res.errorBanner, downloading: false });
    if (res.ok) showToast(isEn() ? (isVideoTarget ? 'Video saved' : 'Saved') : (isVideoTarget ? '视频已保存' : '已保存到本地'), 'ok');
  }
  async function handleShare(): Promise<void> {
    if (!activeImage) return;
    const res = await shareLightboxTarget(activeImage, originalImageUrl || thumbImageUrl, isCrossOriginTarget);
    showToast(res.ok ? (isEn() ? 'Shared' : '已调起分享') : (res.error || (isEn() ? 'Share failed' : '分享失败，请重试')), res.ok ? 'ok' : 'err');
  }
  const openPathInOs = (filePath: string): void => void (isCrossOriginTarget ? handleDownloadOriginal() : hostBridge.openExternalPath(filePath));
  const handleImgLoad = (): void => { if (ui.viewingOriginal && originalImageUrl && displayedImageUrl === originalImageUrl) ui.originalLoaded = true; };
  function handleImgError(): void {
    const failedOriginal = Boolean(ui.viewingOriginal && originalImageUrl && displayedImageUrl === originalImageUrl);
    const hasDistinctThumb = Boolean(thumbImageUrl && thumbImageUrl !== originalImageUrl && !ui.thumbLoadFailed);
    if (failedOriginal) Object.assign(ui, { originalLoadFailed: true, originalLoaded: false, ...(hasDistinctThumb ? { viewingOriginal: false } : {}) });
    else ui.thumbLoadFailed = true;
    if (!ui.autoRemintAttempted && activeImage && hasMintableRemoteIdentifier(activeImage)) {
      Object.assign(ui, { autoRemintAttempted: true, forceRemint: true });
      retryTick += 1;
      return;
    }
    if (!failedOriginal || !hasDistinctThumb) ui.loadFailed = true;
  }
  function handleVideoError(): void {
    releaseVideoElement(videoEl);
    ui.loadFailed = true;
  }
  function handleRetryMedia(): void {
    releaseVideoElement(videoEl);
    Object.assign(ui, { loadFailed: false, forceRemint: true });
    retryTick += 1;
  }
  function handleDismiss(): void {
    releaseVideoElement(videoEl);
    rt.reqSeq += 1;
    resetViewState(true);
    filePreviewUrl = mintedTokenUrl = '';
    ui.tokenError = null;
    (onClose ?? (() => mediaPreviewStore.closeLightbox()))();
  }
  function closeLightbox(): void {
    releaseVideoElement(videoEl);
    if (dialogEl?.open) dialogEl.close();
    else handleDismiss();
  }
</script>
<dialog bind:this={dialogEl} class="bf-lm-dialog" style={dialogDismissStyle} data-layout={isCompactLayout ? 'compact' : 'desktop'} aria-label={activeImage ? `${isVideoTarget ? '视频播放' : '图片预览'}：${activeImage.name}` : '媒体预览'} data-testid="local-media-lightbox" {...{ closedby: 'any' } as Record<string, string>} oncancel={(ev) => { ev.preventDefault(); closeLightbox(); }} onclose={handleDismiss}>
  {#if activeImage}
    <div class="bf-lm-modal" data-testid="local-media-gallery" data-layout={isCompactLayout ? 'compact' : 'desktop'}>
      {#if !isCompactLayout}
        <header class="bf-lm-top-bar" data-testid="lightbox-desktop-topbar">
          <div class="bf-lm-top-groups">
            <div class="bf-lm-group">
              <button type="button" class="bf-lm-ico-btn" data-testid="lightbox-prev-btn" disabled={slideCount <= 1 || currentIndex <= 0} onclick={() => stepSlide(-1)} aria-label={isEn() ? 'Previous' : '上一项'} title={isEn() ? 'Previous' : '上一项'}><UiIcon name="chevron-left" size={17} /></button>
              <button type="button" class="bf-lm-ico-btn" data-testid="lightbox-next-btn" disabled={slideCount <= 1 || currentIndex >= slideCount - 1} onclick={() => stepSlide(1)} aria-label={isEn() ? 'Next' : '下一项'} title={isEn() ? 'Next' : '下一项'}><UiIcon name="chevron-right" size={17} /></button>
              {#if slideCount > 1}<span class="bf-lm-counter" data-testid="lightbox-gallery-counter">{currentIndex + 1} / {slideCount}</span>{/if}
            </div>
            {#if !isVideoTarget}
              <span class="bf-lm-sep" aria-hidden="true"></span>
              <div class="bf-lm-group">
                <button type="button" class="bf-lm-ico-btn" data-testid="lightbox-zoom-out-btn" disabled={ui.zoom <= 0.5} onclick={() => Object.assign(ui, { zoom: stepGalleryZoom(ui.zoom, -1), panX: 0, panY: 0 })} aria-label={isEn() ? 'Zoom out' : '缩小'} title={isEn() ? 'Zoom out' : '缩小'}><UiIcon name="zoom-out" size={16} /></button>
                <span class="bf-lm-zoom-pct" data-testid="gallery-zoom-pct">{Math.round(ui.zoom * 100)}%</span>
                <button type="button" class="bf-lm-ico-btn" data-testid="lightbox-zoom-in-btn" disabled={ui.zoom >= 3} onclick={() => (ui.zoom = stepGalleryZoom(ui.zoom, 1))} aria-label={isEn() ? 'Zoom in' : '放大'} title={isEn() ? 'Zoom in' : '放大'}><UiIcon name="zoom-in" size={16} /></button>
                <button type="button" class="bf-lm-ico-btn" data-testid="lightbox-zoom-btn" onclick={toggleFitOrActual} aria-label={ui.fitMode === 'fit' && ui.zoom === 1 ? (isEn() ? 'Actual size 1:1' : '原始尺寸 1:1') : (isEn() ? 'Fit to window' : '适应窗口')} title={ui.fitMode === 'fit' && ui.zoom === 1 ? '1:1' : (isEn() ? 'Fit' : '适应窗口')}>{#if ui.fitMode === 'fit' && ui.zoom === 1}<span class="bf-lm-fit-badge">1:1</span>{:else}<UiIcon name="scan" size={16} />{/if}</button>
              </div>
            {/if}
            <span class="bf-lm-sep" aria-hidden="true"></span>
            <div class="bf-lm-group">
              {#if !isVideoTarget}<button type="button" class="bf-lm-ico-btn" data-testid="lightbox-rotate-btn" onclick={() => (ui.rotation = (ui.rotation + 90) % 360)} aria-label={isEn() ? 'Rotate 90°' : '顺时针旋转'} title={isEn() ? 'Rotate 90°' : '顺时针旋转'}><UiIcon name="rotate-cw" size={16} /></button>{/if}
              <button type="button" class="bf-lm-ico-btn" data-testid="lightbox-download-btn" disabled={ui.downloading} onclick={() => void handleDownloadOriginal()} aria-label={isVideoTarget ? (isEn() ? 'Save video' : '保存视频') : (isEn() ? 'Download' : '下载原图')} title={ui.downloadSaved ? (isEn() ? 'Saved' : '已保存') : (isEn() ? 'Download' : '下载 / 保存')}><UiIcon name={ui.downloadSaved ? 'check' : 'download'} size={16} /></button>
              {#if !isCrossOriginTarget && activeImage.path}<button type="button" class="bf-lm-ico-btn" data-testid="lightbox-open-os-btn" onclick={() => activeImage && openPathInOs(activeImage.path)} aria-label={isEn() ? 'Open in OS' : '用系统程序打开'} title={isEn() ? 'Open in OS' : '用系统程序打开'}><UiIcon name="arrow-up-right" size={16} /></button>{/if}
            </div>
          </div>
          <button type="button" class="bf-lm-ico-btn bf-lm-close-desk" data-testid="lightbox-close-btn" onclick={closeLightbox} aria-label={isEn() ? 'Close preview' : '关闭预览'} title={isEn() ? 'Close' : '关闭'}><UiIcon name="x" size={17} /></button>
        </header>
      {:else}
        <div class="bf-lm-m-top bf-lm-m-hud" class:is-hud-hidden={!ui.hudVisible} data-testid="lightbox-mobile-hud-top">
          <button type="button" class="bf-lm-circle-btn bf-lm-m-close" data-testid="lightbox-close-btn" onclick={closeLightbox} aria-label={isEn() ? 'Close preview' : '关闭预览'}><UiIcon name="x" size={18} /></button>
          {#if slideCount > 1}<span class="bf-lm-m-counter" data-testid="lightbox-gallery-counter">{currentIndex + 1} / {slideCount}</span>{/if}
        </div>
      {/if}
      {#if ui.downloadErr}
        <div class="bf-lm-err-toast" role="alert" data-testid="lightbox-download-error"><span>{ui.downloadErr.message}</span>{#if ui.downloadErr.showLocalOpenAction}<button type="button" class="bf-lm-toast-act" data-testid="lightbox-download-open-local-btn" onclick={() => activeImage && void hostBridge.openExternalPath(activeImage.path)}>{isEn() ? 'Open locally' : '用系统程序打开'}</button>{/if}</div>
      {:else if ui.toast}
        <div class="bf-lm-toast" class:is-err={ui.toast.tone === 'err'} role="status" data-testid="lightbox-action-toast">{ui.toast.text}</div>
      {/if}
      <div bind:this={stageEl} class="bf-lm-stage" role="presentation" data-testid="lightbox-stage" onclick={handleStageTap} ontouchstart={gesture.onTouchStart} ontouchmove={gesture.onTouchMove} ontouchend={gesture.onTouchEnd} ontouchcancel={gesture.onTouchEnd}>
        {#if isCompactLayout && slideCount > 1}
          <button type="button" class="bf-lm-circle-btn bf-lm-m-nav is-prev bf-lm-m-hud" class:is-hud-hidden={!ui.hudVisible} data-testid="lightbox-prev-btn" disabled={currentIndex <= 0} onclick={() => stepSlide(-1)} aria-label={isEn() ? 'Previous' : '上一张'}><UiIcon name="chevron-left" size={18} /></button>
          <button type="button" class="bf-lm-circle-btn bf-lm-m-nav is-next bf-lm-m-hud" class:is-hud-hidden={!ui.hudVisible} data-testid="lightbox-next-btn" disabled={currentIndex >= slideCount - 1} onclick={() => stepSlide(1)} aria-label={isEn() ? 'Next' : '下一张'}><UiIcon name="chevron-right" size={18} /></button>
        {/if}
        {#if isVideoTarget}
          {#if ui.tokenLoading && (!videoStreamUrl || ui.forceRemint)}
            <div class="bf-lm-err" role="status" data-testid="lightbox-loading">{isEn() ? 'Preparing video…' : '正在准备视频播放…'}</div>
          {:else if ui.tokenError && (!videoStreamUrl || ui.forceRemint)}
            <div class="bf-lm-err" role="status" data-testid="lightbox-video-error"><span>{ui.tokenError}</span><button type="button" class="bf-lm-err-btn" data-testid="lightbox-retry-btn" onclick={handleRetryMedia}>{isEn() ? 'Retry' : '重试'}</button></div>
          {:else if ui.loadFailed || !videoStreamUrl}
            <div class="bf-lm-err" role="status" data-testid="lightbox-video-error"><span>{formatVideoPlaybackError(isCrossOriginTarget)}</span><div class="bf-lm-err-acts"><button type="button" class="bf-lm-err-btn" data-testid="lightbox-retry-btn" onclick={handleRetryMedia}>{isEn() ? 'Retry' : '重试'}</button>{#if !isCrossOriginTarget && activeImage.path}<button type="button" class="bf-lm-err-btn" data-testid="lightbox-video-open-local-btn" onclick={() => activeImage && openPathInOs(activeImage.path)}>{isEn() ? 'Open in OS' : '用系统程序打开'}</button>{/if}</div></div>
          {:else}
            <video bind:this={videoEl} src={videoStreamUrl} poster={activeImage.posterUrl} controls playsinline preload="metadata" class="bf-lm-video" data-testid="lightbox-video-player" onerror={handleVideoError}><track kind="captions" /></video>
          {/if}
        {:else if ui.tokenLoading && !displayedImageUrl}
          <div class="bf-lm-err" role="status" data-testid="lightbox-loading">{isEn() ? 'Loading image…' : '正在准备图片预览…'}</div>
        {:else if ui.tokenError && !displayedImageUrl}
          <div class="bf-lm-err" role="status" data-testid="lightbox-load-error"><span>{ui.tokenError}</span><button type="button" class="bf-lm-err-btn" data-testid="lightbox-retry-btn" onclick={() => (retryTick += 1)}>{isEn() ? 'Retry' : '重试'}</button></div>
        {:else if ui.loadFailed || !displayedImageUrl}
          <div class="bf-lm-err" role="status" data-testid="lightbox-load-error"><span>{isEn() ? 'Image unavailable. Use Download to view original.' : '图片无法加载，可点击下载查看原文件'}</span></div>
        {:else}
          <img bind:this={imgEl} src={displayedImageUrl} alt={activeImage.name} data-testid="lightbox-preview-img" data-zoom={String(ui.zoom)} data-rotation={String(ui.rotation)} data-pan-x={String(ui.panX)} data-pan-y={String(ui.panY)} class="bf-lm-full" class:is-actual-size={ui.fitMode === 'actual'} class:is-dragging={ui.dragging} style={imgTransformStyle} onload={handleImgLoad} onerror={handleImgError} />
        {/if}
      </div>
      {#if !isCompactLayout && showViewOriginalPill}<div class="bf-lm-desk-orig-wrap"><button type="button" class="bf-lm-orig-pill" data-testid="lightbox-original-btn" onclick={handleViewOriginal}>{isEn() ? 'View Original' : '查看原图'}{originalSizeSuffix ? ` · ${originalSizeSuffix}` : ''}</button></div>{/if}
      {#if isCompactLayout}
        <div class="bf-lm-m-bottom bf-lm-m-hud" class:is-hud-hidden={!ui.hudVisible} data-testid="lightbox-mobile-hud-bottom">
          {#if showViewOriginalPill}<button type="button" class="bf-lm-orig-pill" data-testid="lightbox-original-btn" onclick={handleViewOriginal}>{isEn() ? 'View Original' : '查看原图'}{originalSizeSuffix ? ` · ${originalSizeSuffix}` : ''}</button>{/if}
          <div class="bf-lm-m-acts">
            {#if !isVideoTarget}<button type="button" class="bf-lm-circle-btn" data-testid="lightbox-rotate-btn" onclick={() => (ui.rotation = (ui.rotation + 90) % 360)} aria-label={isEn() ? 'Rotate' : '旋转'}><UiIcon name="rotate-cw" size={18} /></button>{/if}
            <button type="button" class="bf-lm-circle-btn" data-testid="lightbox-share-btn" onclick={() => void handleShare()} aria-label={isEn() ? 'Share' : '分享'}><UiIcon name="share" size={18} /></button>
            <button type="button" class="bf-lm-circle-btn" data-testid="lightbox-download-btn" disabled={ui.downloading} onclick={() => void handleDownloadOriginal()} aria-label={isEn() ? 'Save original' : '保存原文件'}><UiIcon name={ui.downloadSaved ? 'check' : 'download'} size={18} /></button>
          </div>
        </div>
      {/if}
    </div>
  {/if}
</dialog>

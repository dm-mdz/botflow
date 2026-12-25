<script lang="ts">
  import { rpcClient, RpcError } from '../../rpc/client';
  import { getCoreEndpoints, hostBridge } from '../../rpc/host_bridge';
  import { filesStore, type FileAttachmentItem } from '../../stores/files.svelte';
  import { mediaPreviewStore, type MediaPreviewTarget } from '../../stores/media_preview.svelte';
  import { overlayGate } from '../../stores/overlay_gate.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { resolvePreviewUrl } from '../files/file-attach-helpers';
  import {
    isCoreFilePreviewUrl,
    isCrossDeviceOrAmbiguousOrigin,
    normalizeDisplayMediaUrl,
    savePreviewFileToHost,
    toCoreImageOriginalUrl,
    toCoreImageThumbUrl,
  } from './local-media';
  import UiIcon from './UiIcon.svelte';

  interface Props {
    image?: MediaPreviewTarget | null;
    items?: FileAttachmentItem[];
    initialIndex?: number;
    onClose?: () => void;
  }

  type ZoomLevel = 1 | 1.5 | 2;
  const ZOOM_STEPS: readonly ZoomLevel[] = [1, 1.5, 2] as const;

  let { image, items, initialIndex = 0, onClose }: Props = $props();
  let dialogEl: HTMLDialogElement | undefined = $state();
  let zoomLevel = $state<ZoomLevel>(1);
  let loadFailed = $state(false);
  let viewingOriginal = $state(false);
  let currentIndex = $state(0);
  let filePreviewUrl = $state('');
  let mintedTokenUrl = $state('');
  let tokenLoading = $state(false);
  let tokenError = $state<string | null>(null);
  let retryTick = $state(0);
  let downloading = $state(false);
  let downloadErr = $state<string | null>(null);
  let previewReqSeq = 0;
  let lastRouteKey = '';

  $effect(() => {
    if (items && items.length > 0) {
      currentIndex = Math.max(0, Math.min(initialIndex, items.length - 1));
    }
  });

  const activeFileItem = $derived(items && items.length > 0 ? (items[currentIndex] ?? null) : null);

  $effect(() => {
    const item = activeFileItem;
    if (!item) {
      filePreviewUrl = '';
      return;
    }
    let alive = true;
    void filesStore
      .getPreviewUrl(item.id)
      .then((u) => {
        if (alive) filePreviewUrl = u;
      })
      .catch(() => {
        if (alive) filePreviewUrl = '';
      });
    return () => {
      alive = false;
    };
  });

  const activeImage = $derived.by<MediaPreviewTarget | null>(() => {
    if (activeFileItem) {
      const isImg = activeFileItem.category === 'image';
      const origUrl = filePreviewUrl;
      const thumbUrl = isImg && origUrl ? toCoreImageThumbUrl(origUrl, 640) : origUrl;
      return {
        path: activeFileItem.filePath || activeFileItem.name,
        name: activeFileItem.name,
        kind: isImg ? 'image' : 'external',
        url: thumbUrl,
        ...(isImg && origUrl ? { originalUrl: origUrl } : {}),
        attachId: activeFileItem.id,
        projId: activeFileItem.projId,
      };
    }
    return image !== undefined ? image : mediaPreviewStore.lightbox;
  });

  const isCrossOriginTarget = $derived(
    activeImage ? isCrossDeviceOrAmbiguousOrigin(activeImage.path, activeImage) : false,
  );

  async function requestLightboxTokenUrl(
    target: MediaPreviewTarget,
    signal?: AbortSignal,
  ): Promise<string | null> {
    if (!target.path && !target.sha256 && !target.attachId) return null;
    const params: Record<string, unknown> = {
      ...(target.projId && target.projId > 0 ? { proj_id: target.projId } : {}),
      ...(target.convId && target.convId > 0 ? { conv_id: target.convId } : {}),
      ...(target.botId && target.botId > 0 ? { bot_id: target.botId } : {}),
      ...(target.attachId && target.attachId > 0 ? { attach_id: target.attachId } : {}),
      ...(target.sha256 ? { sha256: target.sha256 } : {}),
      ...(target.deviceId ? { device_id: target.deviceId } : {}),
      ...(target.path ? { file_path: target.path } : {}),
      ...(target.mimeType ? { mime_type: target.mimeType } : {}),
      ttl_ms: 120000,
      max_uses: 6,
    };
    const res = await rpcClient.call<{ token?: string; url?: string }>(
      'tool.file.preview_token',
      params,
      signal ? { signal } : undefined,
    );
    const rel = res?.url || (res?.token ? `/file/${encodeURIComponent(res.token)}` : '');
    return rel ? resolvePreviewUrl(getCoreEndpoints().apiBaseUrl, rel) : null;
  }

  function isInlineReadyMediaUrl(raw?: string): boolean {
    const s = (raw ?? '').trim().toLowerCase();
    return s.startsWith('data:') || s.startsWith('blob:') || isCoreFilePreviewUrl(s);
  }

  $effect(() => {
    const target = activeImage;
    void retryTick;
    const seq = ++previewReqSeq;
    mintedTokenUrl = '';
    tokenError = null;
    downloadErr = null;
    if (!target) {
      tokenLoading = false;
      return;
    }
    const hasReadyUrl =
      isInlineReadyMediaUrl(target.url) || isInlineReadyMediaUrl(target.originalUrl);
    const needsToken =
      !hasReadyUrl &&
      (isCrossDeviceOrAmbiguousOrigin(target.path, target) || !target.url);
    if (!needsToken) {
      tokenLoading = false;
      return;
    }
    const controller = new AbortController();
    tokenLoading = true;
    void requestLightboxTokenUrl(target, controller.signal)
      .then((url) => {
        if (seq !== previewReqSeq || controller.signal.aborted) return;
        if (url) mintedTokenUrl = url;
        else tokenError = '无法获取图片预览链接';
      })
      .catch((err: unknown) => {
        if (seq !== previewReqSeq || controller.signal.aborted) return;
        const isTimeout =
          (err instanceof RpcError && (err.code === -1001 || err.errorName === 'RPC_TIMEOUT')) ||
          (err instanceof Error && /timeout|超时/i.test(err.message));
        tokenError = isTimeout ? '预览准备超时，请重试' : '图片预览加载失败，请重试';
      })
      .finally(() => {
        if (seq === previewReqSeq) tokenLoading = false;
      });
    return () => {
      controller.abort();
      if (seq === previewReqSeq) previewReqSeq += 1;
    };
  });

  const thumbImageUrl = $derived.by(() => {
    if (!activeImage) return '';
    if (mintedTokenUrl) {
      return activeImage.kind === 'image' ? toCoreImageThumbUrl(mintedTokenUrl, 640) : mintedTokenUrl;
    }
    if (isCrossOriginTarget && !isInlineReadyMediaUrl(activeImage.url)) return '';
    const displayUrl = normalizeDisplayMediaUrl(activeImage.url);
    return activeImage.kind === 'image' ? toCoreImageThumbUrl(displayUrl, 640) : displayUrl;
  });

  const originalImageUrl = $derived.by(() => {
    if (!activeImage) return '';
    if (mintedTokenUrl) return toCoreImageOriginalUrl(mintedTokenUrl);
    const rawOrig = activeImage.originalUrl || toCoreImageOriginalUrl(activeImage.url);
    if (isCrossOriginTarget && !isInlineReadyMediaUrl(rawOrig)) return '';
    return normalizeDisplayMediaUrl(rawOrig);
  });

  const canToggleOriginal = $derived(
    Boolean(
      activeImage &&
        activeImage.kind === 'image' &&
        originalImageUrl &&
        originalImageUrl !== thumbImageUrl,
    ),
  );

  const displayedImageUrl = $derived(viewingOriginal && originalImageUrl ? originalImageUrl : thumbImageUrl);

  $effect(() => {
    const current = activeImage;
    if (!current) return;
    return overlayGate.acquire('modal:media-gallery');
  });

  const activeKey = $derived(
    activeFileItem
      ? `file:${activeFileItem.id}`
      : activeImage
        ? `img:${activeImage.path}`
        : '',
  );

  $effect(() => {
    const key = activeKey;
    const el = dialogEl;
    if (!el) return;
    if (key) {
      zoomLevel = 1;
      loadFailed = false;
      viewingOriginal = false;
      if (!el.open && typeof el.showModal === 'function') {
        el.showModal();
      }
    } else if (el.open) {
      el.close();
    }
  });

  $effect(() => {
    const routeKey = `${routerStore.activePane}|${routerStore.settingsOpen ? 1 : 0}`;
    if (!lastRouteKey) {
      lastRouteKey = routeKey;
      return;
    }
    if (routeKey !== lastRouteKey) {
      lastRouteKey = routeKey;
      if (activeKey) closeLightbox();
    }
  });

  $effect(() => {
    if (!activeKey || typeof window === 'undefined') return;
    const onEsc = (ev: KeyboardEvent): void => {
      if (ev.key !== 'Escape') return;
      ev.preventDefault();
      ev.stopPropagation();
      closeLightbox();
    };
    window.addEventListener('keydown', onEsc, true);
    return () => window.removeEventListener('keydown', onEsc, true);
  });

  async function handleDownloadOriginal(): Promise<void> {
    if (!activeImage || downloading) return;
    downloading = true;
    downloadErr = null;
    try {
      const baseUrl =
        (isCoreFilePreviewUrl(originalImageUrl) ? originalImageUrl : '') ||
        (isCoreFilePreviewUrl(mintedTokenUrl) ? toCoreImageOriginalUrl(mintedTokenUrl) : '');
      const tokenUrl = baseUrl || ((await requestLightboxTokenUrl(activeImage)) ?? '');
      const res = await savePreviewFileToHost({
        tokenUrl,
        fileName: activeImage.name,
        mimeType: activeImage.mimeType,
        reissueToken: () => requestLightboxTokenUrl(activeImage),
      });
      if (!res.ok) downloadErr = res.error ?? '保存图片失败';
    } catch (err) {
      downloadErr = err instanceof Error ? err.message : '保存图片失败';
    } finally {
      downloading = false;
    }
  }

  function openPathInOs(filePath: string): void {
    if (isCrossOriginTarget) {
      void handleDownloadOriginal();
      return;
    }
    void hostBridge.openExternalPath(filePath);
  }

  function handleDismiss(): void {
    previewReqSeq += 1;
    zoomLevel = 1;
    viewingOriginal = false;
    filePreviewUrl = '';
    mintedTokenUrl = '';
    tokenError = null;
    downloadErr = null;
    if (onClose) onClose();
    else mediaPreviewStore.closeLightbox();
  }

  function toggleOriginalImage(): void {
    loadFailed = false;
    viewingOriginal = !viewingOriginal;
  }

  function closeLightbox(): void {
    if (dialogEl?.open) dialogEl.close();
    else handleDismiss();
  }

  function cycleZoom(): void {
    const idx = ZOOM_STEPS.indexOf(zoomLevel);
    zoomLevel = ZOOM_STEPS[(idx + 1) % ZOOM_STEPS.length] ?? 1;
  }

  function handleDialogClick(ev: MouseEvent): void {
    if (!dialogEl || 'closedBy' in HTMLDialogElement.prototype) return;
    if (ev.target !== dialogEl) return;
    const rect = dialogEl.getBoundingClientRect();
    const inside =
      rect.top <= ev.clientY &&
      ev.clientY <= rect.top + rect.height &&
      rect.left <= ev.clientX &&
      ev.clientX <= rect.left + rect.width;
    if (!inside) dialogEl.close();
  }
</script>

<dialog
  bind:this={dialogEl}
  class="bf-lm-dialog"
  aria-label={activeImage ? `图片预览：${activeImage.name}` : '图片预览'}
  data-testid="local-media-lightbox"
  {...{ closedby: 'any' } as Record<string, string>}
  onclick={handleDialogClick}
  oncancel={(ev) => { ev.preventDefault(); closeLightbox(); }}
  onclose={handleDismiss}
>
  {#if activeImage}
    <div class="bf-lm-modal" data-testid="local-media-gallery">
      <div class="bf-lm-modal-head">
        <span class="bf-lm-modal-title" title={activeImage.path}>{activeImage.name}</span>
        <div class="bf-lm-modal-acts">
          {#if items && items.length > 1}
            <button
              type="button"
              class="bf-lm-modal-btn"
              disabled={currentIndex <= 0}
              onclick={() => (currentIndex = Math.max(0, currentIndex - 1))}
              aria-label="上一项"
            >
              ‹
            </button>
            <button
              type="button"
              class="bf-lm-modal-btn"
              disabled={currentIndex >= items.length - 1}
              onclick={() => (currentIndex = Math.min(items.length - 1, currentIndex + 1))}
              aria-label="下一项"
            >
              ›
            </button>
          {/if}
          {#if canToggleOriginal}
            <button
              type="button"
              class="bf-lm-modal-btn"
              data-testid="lightbox-original-btn"
              onclick={toggleOriginalImage}
            >
              <span>{viewingOriginal ? '查看压缩图' : '查看原图'}</span>
            </button>
          {/if}
          <button
            type="button"
            class="bf-lm-modal-btn"
            data-testid="lightbox-zoom-btn"
            onclick={cycleZoom}
            title="切换缩放比例"
          >
            <span data-testid="gallery-zoom-pct">{Math.round(zoomLevel * 100)}%</span>
          </button>
          <button
            type="button"
            class="bf-lm-modal-btn"
            data-testid="lightbox-download-btn"
            disabled={downloading}
            onclick={() => void handleDownloadOriginal()}
          >
            <UiIcon name="download" size={13} />
            <span>{downloading ? '保存中…' : '下载 / 保存'}</span>
          </button>
          <button
            type="button"
            class="bf-lm-modal-btn"
            data-testid="lightbox-open-os-btn"
            onclick={() => activeImage && openPathInOs(activeImage.path)}
          >
            <UiIcon name="arrow-up-right" size={13} />
            <span>用系统程序打开</span>
          </button>
          <button
            type="button"
            class="bf-lm-modal-btn"
            data-testid="lightbox-close-btn"
            onclick={closeLightbox}
            aria-label="关闭预览"
          >
            <UiIcon name="x" size={14} />
          </button>
        </div>
      </div>
      {#if downloadErr}
        <div class="bf-lm-err" role="alert" data-testid="lightbox-download-error">{downloadErr}</div>
      {/if}
      <div class="bf-lm-stage">
        {#if tokenLoading}
          <div class="bf-lm-err" role="status" data-testid="lightbox-loading">正在准备图片预览…</div>
        {:else if tokenError}
          <div class="bf-lm-err" role="status" data-testid="lightbox-load-error">
            <span>{tokenError}</span>
            <button type="button" class="bf-lm-modal-btn" data-testid="lightbox-retry-btn" onclick={() => (retryTick += 1)}>重试</button>
          </div>
        {:else if loadFailed || !displayedImageUrl}
          <div class="bf-lm-err" role="status" data-testid="lightbox-load-error">
            <span>图片无法加载，可点击右上角「下载 / 保存」查看原文件</span>
            <code>{activeImage.path}</code>
          </div>
        {:else}
          <img
            src={displayedImageUrl}
            alt={activeImage.name}
            data-testid="lightbox-preview-img"
            class="bf-lm-full"
            class:is-zoom-150={zoomLevel === 1.5}
            class:is-zoom-200={zoomLevel === 2}
            onerror={() => (loadFailed = true)}
          />
        {/if}
      </div>
    </div>
  {/if}
</dialog>

<style>
  .bf-lm-dialog {
    padding: 0;
    border: 1px solid var(--color-border-strong);
    border-radius: var(--radius-lg);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    max-width: min(94vw, 1200px);
    max-height: 92vh;
    box-shadow: var(--shadow-modal);
    overflow: hidden;
  }

  .bf-lm-dialog::backdrop {
    background: var(--color-backdrop);
    backdrop-filter: blur(2px);
  }

  .bf-lm-modal {
    display: flex;
    flex-direction: column;
    max-height: 92vh;
  }

  .bf-lm-modal-head {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 12px;
    padding: 10px 14px;
    border-bottom: 1px solid var(--color-border-subtle);
    flex-shrink: 0;
  }

  .bf-lm-modal-title {
    font-size: 0.84rem;
    font-weight: 500;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }

  .bf-lm-modal-acts {
    display: flex;
    align-items: center;
    gap: 6px;
    flex-shrink: 0;
  }

  .bf-lm-modal-btn {
    display: inline-flex;
    align-items: center;
    gap: 5px;
    padding: 4px 10px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
    color: var(--color-text-primary);
    font-size: 0.76rem;
    cursor: pointer;
  }

  .bf-lm-modal-btn:hover {
    background: var(--color-surface-hover);
  }

  .bf-lm-stage {
    overflow: auto;
    display: flex;
    align-items: center;
    justify-content: center;
    padding: var(--space-3);
    background: var(--color-bg-canvas);
    max-height: calc(92vh - 52px);
  }

  .bf-lm-full {
    display: block;
    max-width: min(90vw, 1140px);
    max-height: calc(92vh - 76px);
    object-fit: contain;
    transition: transform 0.15s ease;
    transform-origin: center center;
  }

  .bf-lm-full.is-zoom-150 {
    transform: scale(1.5);
  }

  .bf-lm-full.is-zoom-200 {
    transform: scale(2);
  }

  .bf-lm-err {
    display: flex;
    flex-direction: column;
    align-items: center;
    gap: 8px;
    padding: 24px 20px;
    max-width: 560px;
    text-align: center;
    color: var(--color-text-secondary);
    font-size: 0.84rem;
  }

  .bf-lm-err code {
    max-width: 100%;
    overflow-wrap: anywhere;
    padding: 4px 8px;
    border-radius: var(--radius-sm);
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    color: var(--color-text-muted);
    font-size: 0.75rem;
  }
</style>

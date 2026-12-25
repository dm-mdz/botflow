<script lang="ts">
  import { SvelteMap, SvelteSet } from 'svelte/reactivity';
  import { hostBridge } from '../../rpc/host_bridge';
  import { rpcClient } from '../../rpc/client';
  import { chatStore } from '../../stores/chat.svelte';
  import { mediaPreviewStore } from '../../stores/media_preview.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import {
    buildMediaPreviewTarget,
    isCrossDeviceOrAmbiguousOrigin,
    isPreviewableImagePath,
    resolveAttachmentLocalPath,
    routeLocalFileClick,
    savePreviewFileToHost,
    toCoreImageOriginalUrl,
    toCoreImageThumbUrl,
    toSafeLocalMediaPreviewUrl,
    type MediaPreviewContext,
  } from '../common/local-media';
  import { resolvePreviewUrl } from '../files/file-attach-helpers';
  import {
    attachmentKindIcon,
    attachmentKindLabel,
    formatAttachmentSize,
    getAttachmentPreviewUrl,
    LARGE_FILE_PATH_REF_BYTES,
    type MsgAttachmentView,
  } from './composer-attachments';

  interface Props {
    items: readonly MsgAttachmentView[];
    variant?: 'composer' | 'bubble';
    projId?: number;
    convId?: number;
    botId?: number;
    deviceId?: string;
    projectWorkdir?: string | null;
    testId?: string;
    onRemove?: (id: string) => void;
  }

  let {
    items,
    variant = 'composer',
    projId,
    convId,
    botId,
    deviceId,
    projectWorkdir = null,
    testId,
    onRemove,
  }: Props = $props();
  const MAX_CORE_PREVIEW_CACHE = 48;
  const failedThumbKeys = new SvelteSet<string>();
  const coreResolvedUrls = new SvelteMap<string, string>();
  const coreRequestedKeys = new Set<string>();
  let downloadingId = $state<string | null>(null);
  let downloadErr = $state<string | null>(null);

  function coreCacheKey(att: MsgAttachmentView, absPath: string | null): string {
    return `${att.id}:${absPath ?? att.path ?? ''}:${att.sha256 ?? ''}`;
  }

  function rememberCoreResolvedUrl(key: string, url: string): void {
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
    if (convId && convId > 0) {
      const pid = chatStore.getConversation(convId)?.projId;
      if (pid && pid > 0) return pid;
    }
    return routerStore.projId > 0 ? routerStore.projId : (workspaceStore.projects[0]?.id ?? 0);
  });

  function buildAttContext(att: MsgAttachmentView): MediaPreviewContext {
    const numericId = Number(att.id);
    return {
      ...(effectiveProjId > 0 ? { projId: effectiveProjId } : {}),
      ...(convId && convId > 0 ? { convId } : {}),
      ...(botId && botId > 0 ? { botId } : {}),
      ...(Number.isSafeInteger(numericId) && numericId > 0 ? { attachId: numericId } : {}),
      ...(att.sha256 ? { sha256: att.sha256 } : {}),
      ...(deviceId ? { deviceId } : {}),
      ...(att.mime ? { mimeType: att.mime } : {}),
    };
  }

  async function mintAttachmentPreviewUrl(att: MsgAttachmentView): Promise<string | null> {
    const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir);
    const rawPath = absPath ?? (typeof att.path === 'string' ? att.path.trim() : '');
    const sha256 = typeof att.sha256 === 'string' ? att.sha256.trim() : '';
    if (!rawPath && !sha256) return null;
    const numericId = Number(att.id);
    const params: Record<string, unknown> = {
      ...(Number.isSafeInteger(numericId) && numericId > 0 ? { attach_id: numericId } : {}),
      ...(effectiveProjId > 0 ? { proj_id: effectiveProjId } : {}),
      ...(convId && convId > 0 ? { conv_id: convId } : {}),
      ...(botId && botId > 0 ? { bot_id: botId } : {}),
      ...(deviceId ? { device_id: deviceId } : {}),
      ...(rawPath ? { file_path: rawPath } : {}),
      ...(sha256 ? { sha256 } : {}),
      ...(att.mime ? { mime_type: att.mime } : {}),
      ttl_ms: 120000,
      max_uses: 6,
    };
    const res = await rpcClient.call<{ url?: string; token?: string }>('tool.file.preview_token', params);
    const rawUrl =
      typeof res?.url === 'string' && res.url.trim()
        ? res.url.trim()
        : typeof res?.token === 'string' && res.token.trim()
          ? `/file/${res.token.trim()}`
          : '';
    if (!rawUrl) return null;
    const resolved = resolvePreviewUrl(hostBridge.apiBaseUrl, rawUrl);
    if (resolved) rememberCoreResolvedUrl(coreCacheKey(att, absPath), resolved);
    return resolved || null;
  }

  const effectiveWorkdir = $derived.by(() => {
    if (projectWorkdir) return projectWorkdir;
    if (effectiveProjId > 0) {
      return workspaceStore.getProject(effectiveProjId)?.workspacePath ?? null;
    }
    return workspaceStore.projects[0]?.workspacePath ?? null;
  });

  $effect(() => {
    void effectiveProjId;
    for (const att of items) {
      if (!isImageAttachment(att) || att.thumbUrl || att.previewUrl) continue;
      if (getAttachmentPreviewUrl(att.id)) continue;
      const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir);
      const rawPath = absPath ?? (typeof att.path === 'string' ? att.path.trim() : '');
      const sha256 = typeof att.sha256 === 'string' ? att.sha256.trim() : '';
      const crossOrigin = isCrossDeviceOrAmbiguousOrigin(rawPath, buildAttContext(att));
      if (!crossOrigin && absPath && toSafeLocalMediaPreviewUrl(absPath)) continue;
      if (!rawPath && !sha256) continue;
      const reqKey = coreCacheKey(att, absPath);
      if (coreRequestedKeys.has(reqKey)) continue;
      coreRequestedKeys.add(reqKey);
      if (coreRequestedKeys.size > MAX_CORE_PREVIEW_CACHE * 2) {
        const oldestReq = coreRequestedKeys.values().next().value;
        if (oldestReq !== undefined) coreRequestedKeys.delete(oldestReq);
      }
      void mintAttachmentPreviewUrl(att).catch(() => undefined);
    }
  });

  function isImageAttachment(att: MsgAttachmentView): boolean {
    if (att.kind === 'video' || att.mime.toLowerCase().startsWith('video/')) return false;
    return (
      att.kind === 'image' ||
      att.mime.toLowerCase().startsWith('image/') ||
      isPreviewableImagePath(att.path ?? att.name)
    );
  }

  function isVideoAttachment(att: MsgAttachmentView): boolean {
    return att.kind === 'video' || att.mime.toLowerCase().startsWith('video/');
  }

  function isPathRefAttachment(att: MsgAttachmentView): boolean {
    return att.deliveryMode === 'path_ref' || att.size > LARGE_FILE_PATH_REF_BYTES;
  }

  function resolveOriginalUrl(att: MsgAttachmentView): string | null {
    if (!isImageAttachment(att)) return null;
    if (att.previewUrl && att.previewUrl !== att.thumbUrl) {
      const orig = toCoreImageOriginalUrl(att.previewUrl);
      if (orig && orig !== att.thumbUrl) return orig;
    }
    const cached = getAttachmentPreviewUrl(att.id);
    if (cached && cached !== att.thumbUrl) return cached;
    const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir);
    const coreUrl = coreResolvedUrls.get(coreCacheKey(att, absPath));
    if (coreUrl) return toCoreImageOriginalUrl(coreUrl);
    if (absPath && !isCrossDeviceOrAmbiguousOrigin(absPath, buildAttContext(att))) {
      const localSafe = toSafeLocalMediaPreviewUrl(absPath);
      if (localSafe) return localSafe;
    }
    return null;
  }

  function resolveThumbUrl(att: MsgAttachmentView): string | null {
    if (!isImageAttachment(att)) return null;
    if (att.size > LARGE_FILE_PATH_REF_BYTES && !att.thumbUrl && !att.previewUrl) return null;
    if (att.thumbUrl) return att.thumbUrl;
    if (att.previewUrl) return toCoreImageThumbUrl(att.previewUrl, 640);
    const cached = getAttachmentPreviewUrl(att.id);
    if (cached) return cached;
    const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir);
    const coreUrl = coreResolvedUrls.get(coreCacheKey(att, absPath));
    if (coreUrl) return toCoreImageThumbUrl(coreUrl, 640);
    if (absPath && !isCrossDeviceOrAmbiguousOrigin(absPath, buildAttContext(att))) {
      const localSafe = toSafeLocalMediaPreviewUrl(absPath);
      if (localSafe) return localSafe;
    }
    return null;
  }

  function previewAttachment(att: MsgAttachmentView): void {
    const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir);
    const ctx = buildAttContext(att);
    const targetPath = absPath ?? att.path ?? '';
    if (isImageAttachment(att)) {
      const thumbUrl = resolveThumbUrl(att);
      const origUrl = resolveOriginalUrl(att);
      if (thumbUrl || origUrl || targetPath || att.sha256) {
        mediaPreviewStore.openLightbox({
          path: targetPath || att.name,
          name: att.name,
          kind: 'image',
          url: thumbUrl ?? origUrl ?? '',
          ...(origUrl ? { originalUrl: origUrl } : {}),
          ...ctx,
        });
        return;
      }
    }
    if (targetPath && routeLocalFileClick(targetPath, effectiveWorkdir, ctx)) {
      return;
    }
    if (att.sha256 || isCrossDeviceOrAmbiguousOrigin(targetPath || att.name, ctx)) {
      mediaPreviewStore.openWorkbenchFile({
        ...buildMediaPreviewTarget(targetPath || att.name, ctx),
        name: att.name,
        kind: isVideoAttachment(att) ? 'video' : buildMediaPreviewTarget(targetPath || att.name, ctx).kind,
        url: '',
      });
      routerStore.openWorkbenchTab('preview');
      return;
    }
    if (targetPath) void hostBridge.openExternalPath(targetPath);
  }

  async function downloadAttachment(att: MsgAttachmentView, ev: MouseEvent): Promise<void> {
    ev.stopPropagation();
    if (downloadingId) return;
    downloadingId = att.id;
    downloadErr = null;
    try {
      const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir);
      const existingUrl =
        (att.previewUrl ? toCoreImageOriginalUrl(att.previewUrl) : '') ||
        coreResolvedUrls.get(coreCacheKey(att, absPath)) ||
        '';
      const tokenUrl = existingUrl.includes('/file/')
        ? existingUrl
        : ((await mintAttachmentPreviewUrl(att)) ?? '');
      const res = await savePreviewFileToHost({
        tokenUrl,
        fileName: att.name,
        mimeType: att.mime,
        reissueToken: () => mintAttachmentPreviewUrl(att),
      });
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
    {#each items as att (att.id)}
      {@const thumbUrl = resolveThumbUrl(att)}
      {@const showThumb = thumbUrl !== null && !failedThumbKeys.has(`${att.id}:${thumbUrl}`)}
      {#if showThumb && thumbUrl}
        <div class="bf-cp-att is-image-thumb" title={att.path ?? att.name} data-testid="composer-att-thumb-{att.id}">
          <button
            type="button"
            class="bf-cp-att-main is-thumb-hit"
            aria-label="预览 {att.name}"
            data-testid="composer-att-preview-{att.id}"
            onclick={() => previewAttachment(att)}
          >
            <img
              src={thumbUrl}
              alt={att.name}
              class="bf-cp-att-thumb"
              onerror={() => failedThumbKeys.add(`${att.id}:${thumbUrl}`)}
            />
          </button>
          {#if onRemove}
            <button
              type="button"
              class="bf-cp-att-rm is-thumb-rm"
              aria-label="移除附件 {att.name}"
              data-testid="composer-att-remove-{att.id}"
              onclick={() => onRemove(att.id)}
            >
              <UiIcon name="x" size={10} />
            </button>
          {/if}
        </div>
      {:else}
        <div class="bf-cp-att" title={att.path ?? att.name}>
          <button
            type="button"
            class="bf-cp-att-main"
            aria-label="预览 {att.name}"
            data-testid="composer-att-preview-{att.id}"
            onclick={() => previewAttachment(att)}
          >
            <span class="bf-cp-att-ico">
              <UiIcon name={attachmentKindIcon(att.kind, att.mime, att.name)} size={14} />
            </span>
            <span class="bf-cp-att-kind">{attachmentKindLabel(att.kind, att.mime, att.name)}</span>
            {#if isPathRefAttachment(att)}
              <span class="bf-att-pathref" data-testid="att-path-ref-badge-{att.id}">路径引用</span>
            {/if}
            <span class="bf-cp-att-name">{att.name}</span>
          </button>
          {#if onRemove}
            <button
              type="button"
              class="bf-cp-att-rm"
              aria-label="移除附件 {att.name}"
              data-testid="composer-att-remove-{att.id}"
              onclick={() => onRemove(att.id)}
            >
              <UiIcon name="x" size={12} />
            </button>
          {/if}
        </div>
      {/if}
    {/each}
  </div>
{:else if items.length > 0}
  {#snippet cardInner(att: MsgAttachmentView, subText: string, thumbUrl: string | null)}
    {@const showThumb = thumbUrl !== null && !failedThumbKeys.has(`${att.id}:${thumbUrl}`)}
    {#if showThumb && thumbUrl}
      <img
        src={thumbUrl}
        alt={att.name}
        class="bf-msg-att-thumb"
        onerror={() => failedThumbKeys.add(`${att.id}:${thumbUrl}`)}
      />
    {:else}
      <span class="bf-msg-att-ico">
        <UiIcon name={attachmentKindIcon(att.kind, att.mime, att.name)} size={15} />
      </span>
    {/if}
    <span class="bf-msg-att-info">
      <span class="bf-msg-att-top">
        <span class="bf-msg-att-kind">{attachmentKindLabel(att.kind, att.mime, att.name)}</span>
        {#if isPathRefAttachment(att)}
          <span class="bf-att-pathref" data-testid="att-path-ref-badge-{att.id}">路径引用</span>
        {/if}
        <span class="bf-msg-att-name">{att.name}</span>
      </span>
      {#if subText}<span class="bf-msg-att-sub">{subText}</span>{/if}
    </span>
  {/snippet}
  <div class="bf-msg-atts" data-testid={testId}>
    {#each items as att (att.id)}
      {@const sizeText = formatAttachmentSize(att.size)}
      {@const thumbUrl = resolveThumbUrl(att)}
      <div class="bf-msg-att-wrap">
        {#if att.path || att.sha256 || thumbUrl}
          <button
            type="button"
            class="bf-msg-att is-clickable"
            title={att.path ?? att.name}
            data-testid="msg-att-preview-{att.id}"
            onclick={() => previewAttachment(att)}
          >
            {@render cardInner(att, sizeText || att.path || '', thumbUrl)}
          </button>
        {:else}
          <div class="bf-msg-att" title={att.name}>
            {@render cardInner(att, sizeText, thumbUrl)}
          </div>
        {/if}
        {#if att.path || att.sha256 || att.previewUrl}
          <button
            type="button"
            class="bf-msg-att-dl"
            aria-label="下载保存 {att.name}"
            data-testid="attachment-download-btn"
            data-att-id={att.id}
            disabled={downloadingId === att.id}
            onclick={(ev) => void downloadAttachment(att, ev)}
          >
            <UiIcon name="download" size={13} />
          </button>
        {/if}
      </div>
    {/each}
    {#if downloadErr}
      <span class="bf-msg-att-err" role="alert" data-testid="attachment-download-error">{downloadErr}</span>
    {/if}
  </div>
{/if}

<style>
  .bf-cp-att-main {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    flex: 1 1 auto;
    min-width: 0;
    overflow: hidden;
    padding: 0;
    border: none;
    background: transparent;
    color: inherit;
    font: inherit;
    cursor: pointer;
    text-align: left;
  }

  .bf-cp-att-main:hover .bf-cp-att-name {
    color: var(--color-accent);
  }

  .bf-cp-att-ico {
    display: inline-flex;
    align-items: center;
    color: var(--color-accent);
    flex-shrink: 0;
  }

  .bf-cp-att-kind,
  .bf-msg-att-kind {
    padding: 1px 5px;
    border-radius: var(--radius-sm);
    background: var(--color-accent-subtle);
    color: var(--color-accent);
    font-size: 0.66rem;
    font-weight: 500;
    flex-shrink: 0;
  }

  .bf-att-pathref {
    padding: 1px 5px;
    border-radius: var(--radius-sm);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    color: var(--color-text-secondary);
    font-size: 0.64rem;
    font-weight: 500;
    flex-shrink: 0;
  }

  .bf-msg-atts {
    display: flex;
    flex-wrap: wrap;
    gap: 8px;
    margin-top: 8px;
  }

  .bf-msg-att {
    display: inline-flex;
    align-items: center;
    gap: 8px;
    max-width: 280px;
    padding: 6px 10px;
    border-radius: var(--radius-md);
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    color: var(--color-text-primary);
    text-align: left;
    font: inherit;
  }

  .bf-msg-att.is-clickable {
    cursor: pointer;
  }

  .bf-msg-att.is-clickable:hover {
    border-color: var(--color-accent);
    background: var(--color-accent-subtle);
  }

  .bf-msg-att-thumb {
    width: 40px;
    height: 40px;
    border-radius: var(--radius-sm);
    object-fit: cover;
    flex-shrink: 0;
  }

  .bf-msg-att-ico {
    display: inline-flex;
    align-items: center;
    justify-content: center;
    width: 30px;
    height: 30px;
    border-radius: var(--radius-sm);
    background: var(--color-accent-subtle);
    color: var(--color-accent);
    flex-shrink: 0;
  }

  .bf-msg-att-info {
    display: flex;
    flex-direction: column;
    min-width: 0;
    gap: 2px;
  }

  .bf-msg-att-top {
    display: inline-flex;
    align-items: center;
    gap: 5px;
    min-width: 0;
  }

  .bf-msg-att-name {
    font-size: 0.8rem;
    font-weight: 500;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }

  .bf-msg-att-sub {
    font-size: 0.7rem;
    color: var(--color-text-muted);
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .bf-msg-att-wrap { display: inline-flex; align-items: center; gap: 4px; max-width: 100%; }
  .bf-msg-att-dl { display: inline-flex; align-items: center; justify-content: center; width: 28px; height: 28px; border-radius: var(--radius-sm); border: 1px solid var(--color-border-subtle); background: var(--color-surface-card); color: var(--color-text-secondary); cursor: pointer; flex-shrink: 0; }
  .bf-msg-att-dl:hover:not(:disabled) { border-color: var(--color-accent); color: var(--color-accent); background: var(--color-accent-subtle); }
  .bf-msg-att-dl:disabled { opacity: 0.45; cursor: not-allowed; }
  .bf-msg-att-err { width: 100%; font-size: 0.7rem; color: var(--color-danger); }
</style>

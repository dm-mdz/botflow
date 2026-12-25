<script lang="ts">
  import './media-preview-tab.css';
  import { resolveFileSemanticIcon, type FilePreviewKind } from '../../lib/file-types';
  import { rpcClient, RpcError } from '../../rpc/client';
  import { getCoreEndpoints, hostBridge, isTouchTabletHost } from '../../rpc/host_bridge';
  import { PREVIEW_TOKEN_RPC_TIMEOUT_MS } from '../../rpc/http_transport';
  import { connStore } from '../../stores/conn.svelte';
  import type { MediaPreviewTarget } from '../../stores/media_preview.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import SafeMarkdown from '../common/SafeMarkdown.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import {
    isCoreFilePreviewUrl,
    isCrossDeviceOrAmbiguousOrigin,
    normalizeDisplayMediaUrl,
    resolveAttachmentLocalPath,
    savePreviewFileToHost,
  } from '../common/local-media';
  import {
    resolveEffectiveMime,
    resolvePreviewUrl,
  } from '../files/file-attach-helpers';

  interface Props {
    file?: MediaPreviewTarget | null;
    projId?: number | null;
    onClose?: () => void;
  }

  const MAX_TEXT_PREVIEW_CHARS = 512_000;
  const textCache = new Map<string, { text: string; truncated: boolean }>();

  const KIND_LABELS: Record<FilePreviewKind, string> = {
    image: '图片',
    pdf: 'PDF',
    video: '视频',
    audio: '音频',
    html: 'HTML',
    markdown: 'Markdown',
    code: '代码',
    text: '文本',
    external: '文件',
  };

  let { file = null, projId = null, onClose }: Props = $props();

  let loading = $state(false);
  let loadError = $state<string | null>(null);
  let textContent = $state('');
  let truncated = $state(false);
  let resolvedPreviewUrl = $state('');
  let retryTick = $state(0);
  let downloading = $state(false);
  let downloadError = $state<string | null>(null);
  let previewReqSeq = 0;

  const isTextLike = $derived(
    file?.kind === 'markdown' || file?.kind === 'code' || file?.kind === 'text',
  );
  const isCrossOrigin = $derived(
    file ? isCrossDeviceOrAmbiguousOrigin(file.path, file) : false,
  );
  const displayUrl = $derived.by(() => {
    if (!file) return '';
    if (resolvedPreviewUrl) return resolvedPreviewUrl;
    if (isCrossOrigin && !isCoreFilePreviewUrl(file.url)) return '';
    return normalizeDisplayMediaUrl(file.url);
  });
  const useInlineTokenVideo = $derived(
    file?.kind === 'video' && (isCrossOrigin || isCoreFilePreviewUrl(displayUrl)),
  );

  async function issuePreviewToken(
    active: MediaPreviewTarget,
    signal?: AbortSignal,
  ): Promise<string | null> {
    if (!active.path && !active.sha256 && !active.attachId) return null;
    const effectiveProj = active.projId || projId || 0;
    const activeProj = effectiveProj
      ? (workspaceStore.getProject(effectiveProj) ?? null)
      : (workspaceStore.projects[0] ?? null);
    const resolvedPath =
      resolveAttachmentLocalPath(active.path, activeProj?.workspacePath) ?? active.path;
    const reissued = await rpcClient.call<{ token?: string; url?: string }>(
      'tool.file.preview_token',
      {
        ...(effectiveProj > 0 ? { proj_id: effectiveProj } : {}),
        ...(active.convId && active.convId > 0 ? { conv_id: active.convId } : {}),
        ...(active.botId && active.botId > 0 ? { bot_id: active.botId } : {}),
        ...(active.attachId && active.attachId > 0 ? { attach_id: active.attachId } : {}),
        ...(active.sha256 ? { sha256: active.sha256 } : {}),
        ...(active.deviceId ? { device_id: active.deviceId } : {}),
        ...(resolvedPath ? { file_path: resolvedPath } : {}),
        mime_type: active.mimeType || resolveEffectiveMime(undefined, resolvedPath || active.name),
        ttl_ms: 120000,
        max_uses: 6,
      },
      signal ? { signal } : undefined,
    );
    const rel = reissued?.url || (reissued?.token ? `/file/${encodeURIComponent(reissued.token)}` : '');
    return rel ? resolvePreviewUrl(getCoreEndpoints().apiBaseUrl, rel) : null;
  }

  async function fetchPreviewText(url: string, signal: AbortSignal): Promise<{ ok: boolean; status: number; text: string }> {
    const nativeHttp = hostBridge.nativeHttpRequest;
    if (isTouchTabletHost() && typeof nativeHttp === 'function') {
      const resp = await nativeHttp({ url, method: 'GET', timeoutMs: PREVIEW_TOKEN_RPC_TIMEOUT_MS });
      if (signal.aborted) throw Object.assign(new Error('Aborted'), { name: 'AbortError' });
      return { ok: resp.ok && resp.status >= 200 && resp.status < 300, status: resp.status, text: resp.bodyText ?? '' };
    }
    const res = await fetch(url, { signal });
    const text = res.ok ? await res.text() : '';
    return { ok: res.ok, status: res.status, text };
  }

  async function fetchTextWithReissue(
    active: MediaPreviewTarget,
    signal: AbortSignal,
    initialUrl: string,
  ): Promise<string> {
    let firstErr: unknown = null;
    if (initialUrl) {
      try {
        const first = await fetchPreviewText(initialUrl, signal);
        if (first.ok) return first.text;
        const isTokenUrl =
          !initialUrl.toLowerCase().startsWith('file://') &&
          !active.url.toLowerCase().startsWith('botflow://app/__local_media') &&
          initialUrl.includes('/file/');
        if ((first.status === 404 || first.status === 410) && isTokenUrl) {
          const retryUrl = await issuePreviewToken(active, signal);
          if (retryUrl) {
            const second = await fetchPreviewText(retryUrl, signal);
            if (second.ok) return second.text;
            throw new Error(`HTTP ${second.status}`);
          }
        }
        firstErr = new Error(`HTTP ${first.status}`);
      } catch (err) {
        if (signal.aborted) throw err;
        firstErr = err;
      }
    }
    if ((active.path || active.sha256) && (isCrossDeviceOrAmbiguousOrigin(active.path, active) || connStore.status === 'connected')) {
      const tokenUrl = await issuePreviewToken(active, signal);
      if (tokenUrl) {
        const fallback = await fetchPreviewText(tokenUrl, signal);
        if (fallback.ok) return fallback.text;
        throw new Error(`HTTP ${fallback.status}`);
      }
    }
    throw firstErr instanceof Error ? firstErr : new Error('无法读取文件内容');
  }

  function formatPreviewErr(err: unknown): string {
    if (err instanceof RpcError && (err.code === -1001 || err.errorName === 'RPC_TIMEOUT')) {
      return '预览准备超时，请重试';
    }
    if (err instanceof Error && /timeout|超时/i.test(err.message)) {
      return '预览准备超时，请重试';
    }
    return err instanceof Error ? err.message : '无法读取文件内容';
  }

  $effect(() => {
    const active = file;
    void retryTick;
    const reqSeq = ++previewReqSeq;
    loadError = null;
    downloadError = null;
    textContent = '';
    truncated = false;
    resolvedPreviewUrl = '';

    if (!active) {
      loading = false;
      return;
    }

    const crossOrigin = isCrossDeviceOrAmbiguousOrigin(active.path, active);
    const hasCoreUrl = isCoreFilePreviewUrl(active.url);
    const needsToken = !hasCoreUrl && (crossOrigin || !active.url);
    const textMode = active.kind === 'markdown' || active.kind === 'code' || active.kind === 'text';

    if (!textMode && !needsToken) {
      loading = false;
      return;
    }

    const cacheKey = `${active.path || active.url}|${active.sha256 ?? ''}|${active.deviceId ?? ''}`;
    if (textMode && !needsToken) {
      const cached = textCache.get(cacheKey);
      if (cached) {
        textContent = cached.text;
        truncated = cached.truncated;
        loading = false;
        return;
      }
    }

    const controller = new AbortController();
    loading = true;
    void (async () => {
      let targetUrl = hasCoreUrl ? active.url : crossOrigin ? '' : normalizeDisplayMediaUrl(active.url);
      if (needsToken) {
        const minted = await issuePreviewToken(active, controller.signal);
        if (reqSeq !== previewReqSeq || controller.signal.aborted) return;
        if (!minted) throw new Error('无法获取文件预览链接');
        resolvedPreviewUrl = minted;
        targetUrl = minted;
      }
      if (!textMode) return;
      const raw = await fetchTextWithReissue(active, controller.signal, targetUrl);
      if (reqSeq !== previewReqSeq || controller.signal.aborted) return;
      const isTruncated = raw.length > MAX_TEXT_PREVIEW_CHARS;
      const nextText = isTruncated ? raw.slice(0, MAX_TEXT_PREVIEW_CHARS) : raw;
      textContent = nextText;
      truncated = isTruncated;
      textCache.set(cacheKey, { text: nextText, truncated: isTruncated });
    })()
      .catch((err: unknown) => {
        if (controller.signal.aborted || reqSeq !== previewReqSeq) return;
        loadError = formatPreviewErr(err);
      })
      .finally(() => {
        if (reqSeq === previewReqSeq) loading = false;
      });

    return () => {
      controller.abort();
      if (reqSeq === previewReqSeq) previewReqSeq += 1;
    };
  });

  async function handleDownload(): Promise<void> {
    if (!file || downloading) return;
    downloading = true;
    downloadError = null;
    try {
      const tokenUrl =
        (isCoreFilePreviewUrl(displayUrl) ? displayUrl : '') ||
        ((await issuePreviewToken(file)) ?? '');
      const res = await savePreviewFileToHost({
        tokenUrl,
        fileName: file.name,
        mimeType: file.mimeType,
        reissueToken: () => issuePreviewToken(file),
      });
      if (!res.ok) downloadError = res.error ?? '保存文件失败';
    } catch (err) {
      downloadError = err instanceof Error ? err.message : '保存文件失败';
    } finally {
      downloading = false;
    }
  }

  function openInSystemApp(): void {
    if (!file) return;
    if (isCrossOrigin) {
      void handleDownload();
      return;
    }
    const activeProj = projId
      ? (workspaceStore.getProject(projId) ?? null)
      : (workspaceStore.projects[0] ?? null);
    const targetPath =
      resolveAttachmentLocalPath(file.path, activeProj?.workspacePath) ?? file.path;
    void hostBridge.openExternalPath(targetPath);
  }
</script>

<section class="bf-mp" aria-label="本地文件内置预览" data-testid="workbench-media-preview">
  {#if file}
    <header class="bf-mp-head">
      <div class="bf-mp-id">
        <UiIcon
          name={resolveFileSemanticIcon(
            undefined,
            file.path || file.name,
            file.kind === 'video' || file.kind === 'audio' || file.kind === 'image'
              ? file.kind
              : undefined,
          )}
          size={14}
        />
        <span class="bf-mp-name" title={file.path}>{file.name}</span>
        <span class="bf-mp-kind">{KIND_LABELS[file.kind]}</span>
      </div>
      <div class="bf-mp-acts">
        <button
          type="button"
          class="bf-mp-btn"
          data-testid="media-preview-download-btn"
          disabled={downloading}
          onclick={() => void handleDownload()}
        >
          <UiIcon name="download" size={13} />
          <span>{downloading ? '保存中…' : '下载 / 保存'}</span>
        </button>
        {#if !isCrossOrigin}
          <button
            type="button"
            class="bf-mp-btn"
            data-testid="media-preview-open-os-btn"
            onclick={openInSystemApp}
          >
            <UiIcon name="arrow-up-right" size={13} />
            <span>用系统程序打开</span>
          </button>
        {/if}
        {#if onClose}
          <button
            type="button"
            class="bf-mp-btn"
            data-testid="media-preview-close-btn"
            aria-label="关闭预览"
            onclick={onClose}
          >
            <UiIcon name="x" size={13} />
          </button>
        {/if}
      </div>
    </header>

    {#if downloadError}
      <div class="bf-mp-state" role="alert" data-testid="media-preview-download-error">{downloadError}</div>
    {/if}

    <div class="bf-mp-body">
      {#if loading}
        <div class="bf-mp-state" data-testid="media-preview-loading">正在加载文件内容…</div>
      {:else if loadError}
        <div class="bf-mp-state" data-testid="media-preview-error">
          <span>{loadError}</span>
          <button type="button" class="bf-mp-btn" data-testid="media-preview-retry-btn" onclick={() => (retryTick += 1)}>
            重试
          </button>
        </div>
      {:else if file.kind === 'pdf'}
        <iframe class="bf-mp-frame" src={displayUrl} title={file.name} data-testid="media-preview-pdf"
        ></iframe>
      {:else if file.kind === 'html'}
        <iframe
          class="bf-mp-frame"
          sandbox="allow-scripts"
          referrerpolicy="no-referrer"
          src={displayUrl}
          title={file.name}
          data-testid="media-preview-html"
        ></iframe>
      {:else if file.kind === 'video'}
        {#if useInlineTokenVideo}
          <div class="bf-mp-media-wrap">
            <!-- svelte-ignore a11y_media_has_caption -->
            <video
              class="bf-mp-video"
              controls
              playsinline
              preload="metadata"
              src={displayUrl}
              data-testid="media-preview-video"
            ></video>
          </div>
        {:else}
          <div class="bf-mp-state" data-testid="media-preview-video-card">
            <UiIcon name="film" size={28} />
            <strong>{file.name}</strong>
            <span class="bf-mp-path">{file.path}</span>
            <button
              type="button"
              class="bf-mp-btn"
              data-testid="media-preview-video-open-btn"
              onclick={openInSystemApp}
            >
              <UiIcon name="arrow-up-right" size={13} />
              <span>用系统播放器打开</span>
            </button>
          </div>
        {/if}
      {:else if file.kind === 'audio'}
        <div class="bf-mp-media-wrap">
          <span class="bf-mp-path">{file.path}</span>
          <audio
            class="bf-mp-audio"
            controls
            preload="metadata"
            src={displayUrl}
            data-testid="media-preview-audio"
          ></audio>
        </div>
      {:else if file.kind === 'image'}
        <div class="bf-mp-media-wrap">
          <img class="bf-mp-video" src={displayUrl} alt={file.name} data-testid="media-preview-image" />
        </div>
      {:else if isTextLike}
        {#if file.kind === 'markdown'}
          <div class="bf-mp-md" data-testid="media-preview-markdown">
            <SafeMarkdown source={textContent} projId={file.projId ?? projId ?? undefined} convId={file.convId} botId={file.botId} deviceId={file.deviceId} />
            {#if truncated}
              <p class="bf-mp-path">（文件内容较大，已截断预览前 512KB）</p>
            {/if}
          </div>
        {:else}
          <pre class="bf-mp-code" data-testid="media-preview-code"><code>{textContent}</code></pre>
        {/if}
      {:else}
        <div class="bf-mp-state">
          <strong>{file.name}</strong>
          <span class="bf-mp-path">{file.path}</span>
          <button type="button" class="bf-mp-btn" onclick={() => (isCrossOrigin ? void handleDownload() : openInSystemApp())}>
            {isCrossOrigin ? '下载 / 保存' : '用系统程序打开'}
          </button>
        </div>
      {/if}
    </div>
  {:else}
    <div class="bf-mp-state">点击对话中的本地文件链接即可在此内置预览。</div>
  {/if}
</section>

<script lang="ts">
  import { untrack } from 'svelte';
  import './media_preview_tab.css';
  import { copyTextToClipboard } from '../../../lib/clipboard';
  import { isArchiveFile, resolveFileCardMeta, resolveFileSemanticIcon } from '../../../lib/file_types';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { hostBridge, isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { shareNativeSystem } from '../../../bindings/actions/mobile_bridge_actions';
  import type { MediaPreviewTarget } from '../../../bindings/media_preview.svelte';
  import { remoteDeskStore } from '../../../bindings/remote_desk.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { isCoreFilePreviewUrl, isCoreLoopbackProxyUrl, isCrossDeviceOrAmbiguousOrigin, isLoopbackBlockedTarget, normalizeDisplayMediaUrl, resolveAttachmentLocalPath, SafeMarkdown, savePreviewFileToHost, UiIcon } from '../../common';
  import { attachTextFullscreenDismiss, fetchPreviewBinaryWithRenewal, fetchPreviewSourceWithRenewal, formatMediaPreviewErr, inspectPdfBytes, isMobileNonPdfIframeHost, issueMediaPreviewToken, MAX_TEXT_PREVIEW_CHARS, MEDIA_PREVIEW_KIND_LABELS, mediaPreviewTextCache, parseZipCentralDirectory, portalToBody, preflightPreviewUrl, type PdfInlineSummary, type ZipEntrySummary } from './media_preview_fetch';

  interface Props { file?: MediaPreviewTarget | null; projId?: number | null; onClose?: () => void; }
  let { file = null, projId = null, onClose }: Props = $props();

  let loading = $state(false), loadError = $state<string | null>(null), textContent = $state(''), truncated = $state(false), textFullscreenOpen = $state(false);
  let resolvedPreviewUrl = $state(''), atsPlainHttpHint = $state(false), viewMode = $state<'preview' | 'source'>('preview');
  let sourceLoading = $state(false), retryTick = $state(0), downloading = $state(false), downloadError = $state<string | null>(null);
  let sharing = $state(false), shareNotice = $state<string | null>(null), copiedLoopback = $state(false);
  let pdfSummary = $state<PdfInlineSummary | null>(null), zipEntries = $state<ZipEntrySummary[]>([]);
  let previewReqSeq = 0, renewalCount = 0;

  function formatBytes(n?: number): string {
    if (!n || n <= 0) return '';
    if (n >= 1048576) return `${(n / 1048576).toFixed(1)} MB`;
    return n >= 1024 ? `${Math.max(1, Math.round(n / 1024))} KB` : `${n} B`;
  }
  function isNarrowMobilePdfHost(): boolean {
    if (isMobileNonPdfIframeHost()) return true;
    if (typeof document !== 'undefined' && document.documentElement?.dataset?.shellMode === 'phone_portrait') return true;
    if (typeof window === 'undefined' || !isControlOnlyHost()) return false;
    return (window.innerWidth > 0 && window.innerWidth <= 500) || (typeof window.matchMedia === 'function' && window.matchMedia('(max-width: 500px)').matches);
  }
  const isLoopbackBlocked = $derived(isLoopbackBlockedTarget(file) && !isCoreLoopbackProxyUrl(file?.url));
  const isLoopbackProxy = $derived(isCoreLoopbackProxyUrl(file?.url) || isCoreLoopbackProxyUrl(resolvedPreviewUrl));
  const isArchiveTarget = $derived(Boolean(file && isArchiveFile(file.path || file.name, file.mimeType)));
  const archiveMeta = $derived(file ? resolveFileCardMeta(file.name, file.mimeType ?? '') : null);
  const fileSizeLabel = $derived(formatBytes(file?.sizeBytes ?? pdfSummary?.sizeBytes));
  const isTextLike = $derived(file?.kind === 'markdown' || file?.kind === 'code' || file?.kind === 'text');
  const isMobileInlinePdf = $derived(file?.kind === 'pdf' && isNarrowMobilePdfHost());
  const supportsSourceToggle = $derived(!isLoopbackBlocked && !isLoopbackProxy && (file?.kind === 'html' || file?.kind === 'markdown'));
  const isCrossOrigin = $derived(file && !isLoopbackBlocked ? isCrossDeviceOrAmbiguousOrigin(file.path, file) : false);
  const displayUrl = $derived.by(() => {
    if (!file || isLoopbackBlocked) return '';
    if (resolvedPreviewUrl) return resolvedPreviewUrl;
    if (isCrossOrigin && !isCoreFilePreviewUrl(file.url) && !isCoreLoopbackProxyUrl(file.url)) return '';
    return normalizeDisplayMediaUrl(file.url);
  });
  const pdfFrameUrl = $derived(file?.kind === 'pdf' && displayUrl && !displayUrl.includes('#') ? `${displayUrl}#navpanes=0&view=FitH` : displayUrl);
  const canOpenZ2 = $derived(Boolean(!isLoopbackBlocked && (isTextLike ? (!loading && !loadError && Boolean(textContent)) : (displayUrl && (isCoreFilePreviewUrl(displayUrl) || /^https?:\/\//i.test(displayUrl))))));
  const useInlineTokenVideo = $derived(file?.kind === 'video' && (isCrossOrigin || isCoreFilePreviewUrl(displayUrl)));
  function resetPreviewState(): void {
    loadError = downloadError = shareNotice = null;
    textContent = resolvedPreviewUrl = '';
    truncated = atsPlainHttpHint = sourceLoading = copiedLoopback = textFullscreenOpen = false;
    viewMode = 'preview';
    pdfSummary = null;
    zipEntries = [];
  }
  $effect(() => {
    const active = file;
    void retryTick;
    const reqSeq = ++previewReqSeq;
    renewalCount = 0;
    untrack(resetPreviewState);
    if (!active || isLoopbackBlockedTarget(active)) { untrack(() => { loading = false; }); return; }

    const crossOrigin = isCrossDeviceOrAmbiguousOrigin(active.path, active);
    const hasCoreUrl = isCoreFilePreviewUrl(active.url) || isCoreLoopbackProxyUrl(active.url);
    const targetInitial = hasCoreUrl ? active.url : crossOrigin ? '' : normalizeDisplayMediaUrl(active.url);

    if (isArchiveFile(active.path || active.name, active.mimeType)) {
      untrack(() => { loading = false; });
      const hasFetchableZipUrl = Boolean(targetInitial && /^(https?:\/\/|blob:|data:|\/file\/)/i.test(targetInitial));
      const shouldMintZipToken = !hasFetchableZipUrl && (crossOrigin || Boolean(active.sha256) || Boolean(active.attachId));
      if (!hasFetchableZipUrl && !shouldMintZipToken) return;
      const controller = new AbortController();
      void (async () => {
        let zipUrl = targetInitial;
        if (shouldMintZipToken) {
          const minted = await issueMediaPreviewToken(active, projId, controller.signal);
          if (reqSeq !== previewReqSeq || controller.signal.aborted || !minted) return;
          resolvedPreviewUrl = minted;
          zipUrl = minted;
        }
        const res = await fetchPreviewBinaryWithRenewal(active, projId, controller.signal, zipUrl, 1);
        if (reqSeq === previewReqSeq && !controller.signal.aborted) {
          if (res.renewedUrl) resolvedPreviewUrl = res.renewedUrl;
          zipEntries = parseZipCentralDirectory(res.bytes);
        }
      })().catch(() => undefined);
      return () => { controller.abort(); };
    }

    const needsToken = !hasCoreUrl && (crossOrigin || !active.url);
    const textMode = active.kind === 'markdown' || active.kind === 'code' || active.kind === 'text';
    const inlinePdfMode = active.kind === 'pdf' && isNarrowMobilePdfHost();
    const needsFramePreflight = !isCoreLoopbackProxyUrl(active.url) && (active.kind === 'html' || (active.kind === 'pdf' && !inlinePdfMode)) && (needsToken || hasCoreUrl);
    if (!textMode && !inlinePdfMode && !needsToken && !needsFramePreflight) { untrack(() => { loading = false; }); return; }

    const cacheKey = `${active.path || active.url}|${active.sha256 ?? ''}|${active.deviceId ?? ''}`;
    if (textMode && !needsToken) {
      const cached = mediaPreviewTextCache.get(cacheKey);
      if (cached) { untrack(() => { textContent = cached.text; truncated = cached.truncated; loading = false; }); return; }
    }

    const controller = new AbortController();
    untrack(() => { loading = true; });
    void (async () => {
      let targetUrl = targetInitial;
      if (needsToken) {
        const minted = await issueMediaPreviewToken(active, projId, controller.signal);
        if (reqSeq !== previewReqSeq || controller.signal.aborted) return;
        if (!minted) throw new Error('无法获取文件预览链接');
        resolvedPreviewUrl = minted;
        targetUrl = minted;
      }
      if (inlinePdfMode) {
        const bin = await fetchPreviewBinaryWithRenewal(active, projId, controller.signal, targetUrl, renewalCount < 1 ? 1 : 0);
        if (reqSeq !== previewReqSeq || controller.signal.aborted) return;
        if (bin.renewedUrl) { renewalCount += 1; resolvedPreviewUrl = bin.renewedUrl; }
        pdfSummary = await inspectPdfBytes(bin.bytes);
        return;
      }
      if (needsFramePreflight && targetUrl && isCoreFilePreviewUrl(targetUrl)) {
        const pre = await preflightPreviewUrl({ active, projId, initialUrl: targetUrl, signal: controller.signal, maxRenewals: renewalCount < 1 ? 1 : 0 });
        if (reqSeq !== previewReqSeq || controller.signal.aborted) return;
        if (pre.renewed) renewalCount += 1;
        resolvedPreviewUrl = pre.url;
        atsPlainHttpHint = pre.atsPlainHttpHint;
        targetUrl = pre.url;
      }
      if (!textMode) return;
      const fetched = await fetchPreviewSourceWithRenewal(active, projId, controller.signal, targetUrl, renewalCount < 1 ? 1 : 0);
      if (reqSeq !== previewReqSeq || controller.signal.aborted) return;
      if (fetched.renewedUrl) { renewalCount += 1; resolvedPreviewUrl = fetched.renewedUrl; }
      const isTruncated = fetched.text.length > MAX_TEXT_PREVIEW_CHARS;
      const nextText = isTruncated ? fetched.text.slice(0, MAX_TEXT_PREVIEW_CHARS) : fetched.text;
      textContent = nextText;
      truncated = isTruncated;
      mediaPreviewTextCache.set(cacheKey, { text: nextText, truncated: isTruncated });
    })()
      .catch((err: unknown) => { if (!controller.signal.aborted && reqSeq === previewReqSeq) loadError = formatMediaPreviewErr(err); })
      .finally(() => { if (reqSeq === previewReqSeq) loading = false; });
    return () => { controller.abort(); if (reqSeq === previewReqSeq) previewReqSeq += 1; };
  });
  async function switchViewMode(nextMode: 'preview' | 'source'): Promise<void> {
    viewMode = nextMode;
    if (nextMode !== 'source' || !file || file.kind !== 'html' || textContent || sourceLoading) return;
    sourceLoading = true;
    const reqSeq = previewReqSeq;
    const controller = new AbortController();
    try {
      const fetched = await fetchPreviewSourceWithRenewal(file, projId, controller.signal, displayUrl, renewalCount < 1 ? 1 : 0);
      if (reqSeq !== previewReqSeq) return;
      if (fetched.renewedUrl) { renewalCount += 1; resolvedPreviewUrl = fetched.renewedUrl; }
      truncated = fetched.text.length > MAX_TEXT_PREVIEW_CHARS;
      textContent = truncated ? fetched.text.slice(0, MAX_TEXT_PREVIEW_CHARS) : fetched.text;
    } catch (err) {
      if (reqSeq === previewReqSeq) loadError = formatMediaPreviewErr(err);
    } finally {
      if (reqSeq === previewReqSeq) sourceLoading = false;
    }
  }

  async function handleOpenZ2(): Promise<void> {
    if (!file || !canOpenZ2) return;
    if (isTextLike) {
      textFullscreenOpen = true;
      return;
    }
    if (hostBridge.nativePreviewWebView) await remoteDeskStore.openPreviewUrl({ url: displayUrl, title: file.name, presentation: 'sheet' }).catch(() => undefined);
    else await hostBridge.openPathSafe(displayUrl).catch(() => undefined);
  }
  async function handleDownload(): Promise<void> {
    if (!file || downloading) return;
    downloading = true;
    downloadError = null;
    try {
      const tokenUrl = (isCoreFilePreviewUrl(displayUrl) ? displayUrl : '') || ((await issueMediaPreviewToken(file, projId)) ?? '');
      const res = await savePreviewFileToHost({ tokenUrl, fileName: file.name, mimeType: file.mimeType, reissueToken: () => issueMediaPreviewToken(file, projId) });
      if (!res.ok) downloadError = res.error ?? '保存文件失败';
    } catch (err) {
      downloadError = err instanceof Error ? err.message : '保存文件失败';
    } finally {
      downloading = false;
    }
  }
  async function handleShareFile(): Promise<void> {
    if (!file || sharing) return;
    sharing = true;
    shareNotice = null;
    try {
      const res = await shareNativeSystem({ kind: 'file', title: file.name, ...(displayUrl ? { url: displayUrl } : {}), ...(file.path ? { filePath: file.path } : {}) });
      if (res.ok) shareNotice = isEn() ? 'Shared via system sheet' : '已调用系统分享面板';
      else if (res.errorCode === 'unsupported_on_host') {
        const copied = await copyTextToClipboard(displayUrl || file.path || file.name).catch(() => false);
        shareNotice = isEn()
          ? copied ? 'System share unsupported on this host — copied file path/link. You can also use Download / Save.' : 'System share unsupported on this host — use Download / Save instead.'
          : copied ? '当前宿主不支持系统分享，已复制文件路径/链接，也可点击「下载 / 保存」。' : '当前宿主不支持系统分享，请点击「下载 / 保存」。';
      } else if (res.errorCode === 'permission_denied') {
        shareNotice = isEn() ? 'Share permission denied — check OS privacy settings.' : '系统分享权限被拒绝，请在系统设置中开启权限。';
      } else shareNotice = res.message;
    } finally {
      sharing = false;
    }
  }
  async function handleOpenPdfInSystemReader(): Promise<void> {
    if (!file) return;
    const res = await shareNativeSystem({ kind: 'file', title: file.name, ...(displayUrl ? { url: displayUrl } : {}), ...(file.path ? { filePath: file.path } : {}) });
    if (!res.ok) await handleDownload();
  }
  $effect(() => (textFullscreenOpen ? attachTextFullscreenDismiss(() => { textFullscreenOpen = false; }) : undefined));
  function openInSystemApp(): void {
    if (!file) return;
    if (isCrossOrigin) { void handleDownload(); return; }
    const activeProj = projId ? (workspaceStore.getProject(projId) ?? null) : (workspaceStore.projects[0] ?? null);
    const targetPath = resolveAttachmentLocalPath(file.path, activeProj?.workspacePath) ?? file.path;
    void hostBridge.openExternalPath(targetPath);
  }
</script>
<section class="bf-mp" aria-label="本地文件内置预览" data-testid="workbench-media-preview">
  {#if file}
    <header class="bf-mp-head">
      <div class="bf-mp-top">
        <div class="bf-mp-id">
          <UiIcon name={resolveFileSemanticIcon(undefined, file.path || file.name, file.kind === 'video' || file.kind === 'audio' || file.kind === 'image' ? file.kind : undefined)} size={14} />
          <span class="bf-mp-name" title={file.path || file.url}>{file.name}</span>
          <span class="bf-mp-kind">{MEDIA_PREVIEW_KIND_LABELS[file.kind]}</span>
        </div>
        {#if onClose}<button type="button" class="bf-mp-btn bf-mp-close-btn" data-testid="media-preview-close-btn" aria-label="关闭预览" onclick={onClose}><UiIcon name="x" size={13} /></button>{/if}
      </div>
      <div class="bf-mp-acts">
        {#if supportsSourceToggle}<div class="bf-mp-seg" role="group" aria-label={t('预览')}><button type="button" class="bf-mp-seg-btn" class:is-active={viewMode === 'preview'} data-testid="media-preview-mode-preview" onclick={() => void switchViewMode('preview')}>{t('预览')}</button><button type="button" class="bf-mp-seg-btn" class:is-active={viewMode === 'source'} data-testid="media-preview-mode-source" onclick={() => void switchViewMode('source')}>{t('源码')}</button></div>{/if}
        {#if canOpenZ2}<button type="button" class="bf-mp-btn" data-testid="media-preview-z2-btn" onclick={() => void handleOpenZ2()}><UiIcon name="maximize" size={13} /><span>{t('独立全屏预览')}</span></button>{/if}
        {#if !isLoopbackBlocked}
          <button type="button" class="bf-mp-btn" data-testid="media-preview-share-btn" disabled={sharing} onclick={() => void handleShareFile()}><UiIcon name="share" size={13} /><span>{sharing ? (isEn() ? 'Sharing...' : '分享中…') : (isEn() ? 'Share' : '分享')}</span></button>
          <button type="button" class="bf-mp-btn" data-testid="media-preview-download-btn" disabled={downloading} onclick={() => void handleDownload()}><UiIcon name="download" size={13} /><span>{downloading ? t('保存中…') : t('下载 / 保存')}</span></button>
          {#if !isCrossOrigin}<button type="button" class="bf-mp-btn" data-testid="media-preview-open-os-btn" onclick={openInSystemApp}><UiIcon name="arrow-up-right" size={13} /><span>用系统程序打开</span></button>{/if}
        {/if}
      </div>
    </header>
    {#if atsPlainHttpHint}<div class="bf-mp-ats-hint" role="status" data-testid="media-preview-ats-hint">{t('当前为 Tailscale 明文 HTTP 地址，iOS 全屏预览受系统 ATS 限制时请优先在右侧工作台内嵌查看。')}</div>{/if}
    {#if shareNotice}<div class="bf-mp-state" role="status" data-testid="media-preview-share-notice">{shareNotice}</div>{/if}
    {#if downloadError}<div class="bf-mp-state" role="alert" data-testid="media-preview-download-error">{downloadError}</div>{/if}
    <div class="bf-mp-body">
      {#if isLoopbackBlocked}
        <div class="bf-mp-loopback-card" role="status" data-testid="media-preview-loopback-card">
          <strong>{t('远端本地回环地址已拦截')}</strong><span class="bf-mp-path">{file.url}</span>
          <p>{t('该链接指向远端电脑本机回环地址，为防止越权代理，控制端不会跳转外部浏览器。请在目标电脑本机查看，或通过远端接管打开。')}</p>
          <div class="bf-mp-acts">
            <button type="button" class="bf-mp-btn" data-testid="media-preview-copy-loopback-btn" onclick={() => void copyTextToClipboard(file.url).then((ok) => { copiedLoopback = ok; })}><UiIcon name={copiedLoopback ? 'check' : 'copy'} size={13} /><span>{copiedLoopback ? t('已复制') : t('复制链接')}</span></button>
            <button type="button" class="bf-mp-btn" data-testid="media-preview-open-remote-btn" onclick={() => routerStore.openWorkbenchTab('remote')}><UiIcon name="arrow-up-right" size={13} /><span>{t('打开远端接管')}</span></button>
          </div>
        </div>
      {:else if loading || sourceLoading}
        <div class="bf-mp-state" data-testid="media-preview-loading">正在加载文件内容…</div>
      {:else if loadError}
        {#if isMobileInlinePdf}
          <article class="bf-mp-pdf-reader" aria-label={t('PDF 文档预览')} data-testid="media-preview-pdf-reader">
            <div class="bf-mp-pdf-meta">
              <div class="bf-mp-pdf-title-wrap"><strong>{file.name}</strong><span class="bf-mp-path">{loadError}</span></div>
              <div class="bf-mp-acts">
                <button type="button" class="bf-mp-btn is-primary" data-testid="media-preview-pdf-open-system-btn" onclick={() => void handleOpenPdfInSystemReader()}><UiIcon name="arrow-up-right" size={13} /><span>{t('用系统阅读器打开')}</span></button>
                <button type="button" class="bf-mp-btn" data-testid="media-preview-retry-btn" onclick={() => (retryTick += 1)}>重试</button>
              </div>
            </div>
          </article>
        {:else}
          <div class="bf-mp-state" data-testid="media-preview-error"><span>{loadError}</span><button type="button" class="bf-mp-btn" data-testid="media-preview-retry-btn" onclick={() => (retryTick += 1)}>重试</button></div>
        {/if}
      {:else if viewMode === 'source' && supportsSourceToggle}
        <pre class="bf-mp-code" data-testid="media-preview-source"><code>{textContent}</code></pre>
      {:else if file.kind === 'pdf'}
        {#if isMobileInlinePdf}
          <article class="bf-mp-pdf-reader" aria-label={t('PDF 文档预览')} data-testid="media-preview-pdf-reader">
            <div class="bf-mp-pdf-meta">
              <div class="bf-mp-pdf-title-wrap">
                <strong>{file.name}</strong>
                <span class="bf-mp-path">PDF · {t('共 {count} 页', { count: pdfSummary?.pageCount || 1 })}{fileSizeLabel ? ` · ${fileSizeLabel}` : ''}</span>
              </div>
              <div class="bf-mp-acts">
                <button type="button" class="bf-mp-btn is-primary" data-testid="media-preview-pdf-open-system-btn" onclick={() => void handleOpenPdfInSystemReader()}><UiIcon name="arrow-up-right" size={13} /><span>{t('用系统阅读器打开')}</span></button>
                <button type="button" class="bf-mp-btn" data-testid="media-preview-pdf-download-btn" disabled={downloading} onclick={() => void handleDownload()}><UiIcon name="download" size={13} /><span>{downloading ? t('保存中…') : t('下载 / 保存')}</span></button>
              </div>
            </div>
            {#if pdfSummary?.text}
              <div class="bf-mp-pdf-text" data-testid="media-preview-pdf-text">{pdfSummary.text}</div>
            {:else}
              <p class="bf-mp-pdf-empty" data-testid="media-preview-pdf-text">{t('该 PDF 为扫描件或暂无可提取文本，请点击上方按钮使用系统阅读器查看。')}</p>
            {/if}
          </article>
        {:else}
          <iframe class="bf-mp-frame" src={pdfFrameUrl} title={file.name} data-testid="media-preview-pdf"></iframe>
        {/if}
      {:else if file.kind === 'html'}
        <iframe class="bf-mp-frame" sandbox={isLoopbackProxy ? 'allow-scripts allow-forms allow-same-origin' : 'allow-scripts allow-forms'} referrerpolicy="no-referrer" src={displayUrl} title={file.name} data-testid="media-preview-html"></iframe>
      {:else if file.kind === 'video'}
        {#if useInlineTokenVideo}
          <div class="bf-mp-media-wrap">
            <!-- svelte-ignore a11y_media_has_caption -->
            <video class="bf-mp-video" controls playsinline preload="metadata" src={displayUrl} data-testid="media-preview-video"></video>
          </div>
        {:else}
          <div class="bf-mp-state" data-testid="media-preview-video-card"><UiIcon name="film" size={28} /><strong>{file.name}</strong><span class="bf-mp-path">{file.path}</span><button type="button" class="bf-mp-btn" data-testid="media-preview-video-open-btn" onclick={openInSystemApp}><UiIcon name="arrow-up-right" size={13} /><span>用系统播放器打开</span></button></div>
        {/if}
      {:else if file.kind === 'audio'}
        <div class="bf-mp-media-wrap"><span class="bf-mp-path">{file.path}</span><audio class="bf-mp-audio" controls preload="metadata" src={displayUrl} data-testid="media-preview-audio"></audio></div>
      {:else if file.kind === 'image'}
        <div class="bf-mp-media-wrap"><img class="bf-mp-video" src={displayUrl} alt={file.name} data-testid="media-preview-image" /></div>
      {:else if isTextLike}
        {#if file.kind === 'markdown'}
          <div class="bf-mp-md" data-testid="media-preview-markdown">
            <SafeMarkdown source={textContent} projId={file.projId ?? projId ?? undefined} convId={file.convId} botId={file.botId} deviceId={file.deviceId} />
            {#if truncated}<p class="bf-mp-path">（文件内容较大，已截断预览前 512KB）</p>{/if}
          </div>
        {:else}
          <pre class="bf-mp-code" data-testid="media-preview-code"><code>{textContent}</code></pre>
        {/if}
      {:else if isArchiveTarget}
        <div class="bf-mp-state bf-mp-archive" data-testid="media-preview-archive-card">
          <UiIcon name="file-archive" size={32} /><strong>{file.name}</strong>
          <span class="bf-mp-path">{archiveMeta?.extBadge ?? 'ZIP'}{fileSizeLabel ? ` · ${fileSizeLabel}` : ''}</span>
          <div class="bf-mp-acts">
            <button type="button" class="bf-mp-btn" data-testid="media-preview-archive-download-btn" disabled={downloading} onclick={() => void handleDownload()}><UiIcon name="download" size={13} /><span>{downloading ? t('保存中…') : t('下载 / 保存')}</span></button>
            {#if !isCrossOrigin}
              <button type="button" class="bf-mp-btn" data-testid="media-preview-archive-open-btn" onclick={openInSystemApp}><UiIcon name="arrow-up-right" size={13} /><span>{isEn() ? 'Open in OS' : '用系统程序打开'}</span></button>
            {/if}
          </div>
          {#if zipEntries.length > 0}
            <div class="bf-mp-zip-wrap" data-testid="media-preview-zip-entries">
              <div class="bf-mp-zip-head">{t('压缩包内容（{count} 项）', { count: zipEntries.length })}</div>
              <ul class="bf-mp-zip-list">
                {#each zipEntries as entry (entry.name)}
                  {@const parts = entry.name.replace(/\/$/, '').split('/')}
                  <li class="bf-mp-zip-row" style:padding-left="{10 + Math.max(0, parts.length - 1) * 14}px" data-depth={Math.max(0, parts.length - 1)} title={entry.name}>
                    <span class="bf-mp-zip-name"><UiIcon name={entry.isDir ? 'folder' : /\.zip$/i.test(entry.name) ? 'file-archive' : 'file-text'} size={12} /><span>{parts[parts.length - 1] || entry.name}</span></span>
                    {#if !entry.isDir}<span class="bf-mp-zip-sz">{formatBytes(entry.size) || '0 B'}</span>{/if}
                  </li>
                {/each}
              </ul>
            </div>
          {/if}
        </div>
      {:else}
        <div class="bf-mp-state"><strong>{file.name}</strong><span class="bf-mp-path">{file.path}</span><button type="button" class="bf-mp-btn" onclick={() => (isCrossOrigin ? void handleDownload() : openInSystemApp())}>{isCrossOrigin ? t('下载 / 保存') : '用系统程序打开'}</button></div>
      {/if}
    </div>
  {:else}
    <div class="bf-mp-state" data-testid="media-preview-empty">
      <span>{isEn() ? 'Click a local file link in chat to preview it here.' : '点击对话中的本地文件链接即可在此内置预览。'}</span>
      {#if onClose}<button type="button" class="bf-mp-btn" data-testid="media-preview-empty-close-btn" onclick={onClose}><UiIcon name="x" size={13} /><span>{t('关闭')}</span></button>{/if}
    </div>
  {/if}
  {#if textFullscreenOpen && file && isTextLike}
    <div class="bf-mp-fs" use:portalToBody role="dialog" aria-modal="true" aria-label={file.name} data-testid="media-preview-text-fullscreen">
      <header class="bf-mp-fs-head">
        <div class="bf-mp-id"><span class="bf-mp-name" title={file.path || file.url}>{file.name}</span><span class="bf-mp-kind">{MEDIA_PREVIEW_KIND_LABELS[file.kind]}</span></div>
        <div class="bf-mp-acts">
          {#if supportsSourceToggle}<div class="bf-mp-seg" role="group" aria-label={t('预览')}><button type="button" class="bf-mp-seg-btn" class:is-active={viewMode === 'preview'} onclick={() => void switchViewMode('preview')}>{t('预览')}</button><button type="button" class="bf-mp-seg-btn" class:is-active={viewMode === 'source'} onclick={() => void switchViewMode('source')}>{t('源码')}</button></div>{/if}
          <button type="button" class="bf-mp-btn bf-mp-fs-close" data-testid="media-preview-fullscreen-close" aria-label={t('关闭')} onclick={() => (textFullscreenOpen = false)}><UiIcon name="x" size={14} /></button>
        </div>
      </header>
      <div class="bf-mp-fs-body">
        {#if file.kind === 'markdown' && viewMode !== 'source'}<div class="bf-mp-md" data-testid="media-preview-fullscreen-markdown"><SafeMarkdown source={textContent} projId={file.projId ?? projId ?? undefined} convId={file.convId} botId={file.botId} deviceId={file.deviceId} /></div>{:else}<pre class="bf-mp-code" data-testid="media-preview-fullscreen-code"><code>{textContent}</code></pre>{/if}
      </div>
    </div>
  {/if}
</section>

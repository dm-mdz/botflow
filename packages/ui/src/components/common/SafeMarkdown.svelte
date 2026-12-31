<script module lang="ts">
  let nextMarkdownCallerSeq = 0;
</script>

<script lang="ts">
  import { untrack } from 'svelte';
  import { SvelteMap, SvelteSet } from 'svelte/reactivity';
  import { copyTextToClipboard } from '../../lib/clipboard';
  import { t } from '../../lib/i18n/index.svelte';
  import { getCoreEndpoints } from '../../app/host_platform_adapter';
  import { callFilesRpc } from '../../bindings/actions/files_rpc_actions';
  import { mediaPreviewStore, type MediaPreviewTarget } from '../../bindings/media_preview.svelte';
  import { prefsStore } from '../../bindings/prefs.svelte';
  import type { ShikiHighlighterLike, ThemeMode } from '../../workers/shiki_highlight';
  import { toCoreImageOriginalUrl, toCoreImageThumbUrl } from './local_media';
  import { resolveCoreFileTokenUrl } from './markdown_sanitize';
  import UiIcon from './UiIcon.svelte';
  import {
    getPrimaryCodeLang,
    parseMarkdownBlocks,
    parseMarkdownBlocksIncremental,
  } from './markdown_blocks';
  import {
    collectPendingShikiBlocks,
    routeMarkdownContainerClick,
    scheduleShikiHighlightBlocks,
    withMobileTableScroll,
  } from './safe_markdown_helpers';

  interface Props {
    source: string;
    cacheKey?: string;
    theme?: ThemeMode;
    streaming?: boolean;
    highlighter?: ShikiHighlighterLike | null;
    projId?: number;
    convId?: number;
    botId?: number;
    deviceId?: string;
    onOpenExternal?: (url: string) => void;
    onOpenPreviewUrl?: (url: string, title?: string) => void;
    onOpenLocalFile?: (localPath: string) => void;
    onOpenLocalImage?: (localPath: string) => void;
    onOpenImage?: (img: { src: string; name: string }) => void;
  }

  let {
    source, cacheKey, theme, streaming = false, highlighter = null,
    projId, convId, botId, deviceId,
    onOpenExternal, onOpenPreviewUrl, onOpenLocalFile, onOpenLocalImage, onOpenImage,
  }: Props = $props();

  const callerId = `safe-md-${++nextMarkdownCallerSeq}`;
  const resolvedTheme = $derived<ThemeMode>(theme ?? prefsStore.resolvedTheme);
  const blocks = $derived(
    cacheKey
      ? parseMarkdownBlocksIncremental(cacheKey, source, resolvedTheme, streaming)
      : parseMarkdownBlocks(source, resolvedTheme, streaming),
  );
  const highlightedByKey = new SvelteMap<string, string>();
  const copiedKeys = new SvelteSet<string>();
  const sourceModeSlots = new SvelteSet<string>();
  const wrappedCodeSlots = new SvelteSet<string>();
  const copyTimers = new Map<string, ReturnType<typeof setTimeout>>();
  let lastCacheKey: string | undefined = untrack(() => cacheKey);
  let rootEl: HTMLDivElement | undefined = $state();
  let latestJobVersion = 0;
  let lastTheme: ThemeMode | null = null;
  let lastHighlighter: ShikiHighlighterLike | null = null;

  $effect(() => {
    const nextKey = cacheKey;
    if (nextKey !== lastCacheKey) {
      lastCacheKey = nextKey;
      untrack(() => { sourceModeSlots.clear(); wrappedCodeSlots.clear(); });
    }
  });

  function toggleSlot(set: SvelteSet<string>, ev: MouseEvent, slotId: string): void {
    ev.stopPropagation();
    ev.preventDefault();
    if (set.has(slotId)) set.delete(slotId);
    else set.add(slotId);
  }

  $effect(() => () => {
    for (const timer of copyTimers.values()) clearTimeout(timer);
    copyTimers.clear();
  });

  async function copyCodeBlock(ev: MouseEvent, key: string, code: string): Promise<void> {
    ev.stopPropagation();
    ev.preventDefault();
    let ok = false;
    try { ok = await copyTextToClipboard(code); } catch { ok = false; }
    if (!ok) return;
    copiedKeys.add(key);
    const prevTimer = copyTimers.get(key);
    if (prevTimer) clearTimeout(prevTimer);
    copyTimers.set(key, setTimeout(() => { copiedKeys.delete(key); copyTimers.delete(key); }, 1500));
  }

  function openFallbackInlineGallery(clicked: { src: string; name: string }): void {
    const scopeEl = rootEl?.closest('.bf-bubble-row') ?? rootEl;
    const seen = new Set<string>();
    const gallery: MediaPreviewTarget[] = [];
    for (const imgEl of scopeEl?.querySelectorAll<HTMLImageElement>('.bf-markdown img[src], img.bf-md-img[src]') ?? []) {
      const raw = (imgEl.getAttribute('src') ?? '').trim();
      if (!raw) continue;
      const orig = toCoreImageOriginalUrl(raw);
      if (seen.has(orig)) continue;
      seen.add(orig);
      const name = (imgEl.getAttribute('alt') ?? '').trim() || orig.split('?')[0]?.split('/').pop() || 'image';
      gallery.push({ path: orig, name, kind: 'image', url: orig, originalUrl: orig, preferOriginal: true });
    }
    const clickedOrig = toCoreImageOriginalUrl(clicked.src);
    let idx = gallery.findIndex((g) => g.originalUrl === clickedOrig || g.url === clickedOrig);
    if (idx < 0) {
      gallery.unshift({ path: clickedOrig, name: clicked.name || 'image', kind: 'image', url: clickedOrig, originalUrl: clickedOrig, preferOriginal: true });
      idx = 0;
    }
    const primary = gallery[idx] ?? gallery[0]!;
    mediaPreviewStore.openLightbox({ ...primary, ...(gallery.length > 1 ? { gallery, galleryIndex: idx } : {}) });
  }

  function handleContainerClick(ev: MouseEvent): void {
    routeMarkdownContainerClick(ev, {
      blocks, projId, convId, botId, deviceId,
      onToggleSourceMode: (e, slotId) => toggleSlot(sourceModeSlots, e, slotId),
      onToggleWrap: (e, slotId) => toggleSlot(wrappedCodeSlots, e, slotId),
      onCopyCode: (e, key, code) => void copyCodeBlock(e, key, code),
      onOpenExternal, onOpenPreviewUrl, onOpenLocalFile, onOpenLocalImage,
      onOpenImage: onOpenImage ?? openFallbackInlineGallery,
    });
  }

  const mdMintedImgUrls = new Map<string, string>();
  const mdMintInflight = new Map<string, Promise<string>>();

  function getOrMintMdLocalImg(localPath: string): Promise<string> {
    const cached = mdMintedImgUrls.get(localPath);
    if (cached) return Promise.resolve(cached);
    const existing = mdMintInflight.get(localPath);
    if (existing) return existing;
    const req = mintMdLocalImg(localPath).finally(() => {
      if (mdMintInflight.get(localPath) === req) mdMintInflight.delete(localPath);
    });
    mdMintInflight.set(localPath, req);
    return req;
  }

  async function mintMdLocalImg(localPath: string): Promise<string> {
    const cached = mdMintedImgUrls.get(localPath);
    if (cached) return cached;
    const base: Record<string, unknown> = {
      file_path: localPath,
      ...(projId && projId > 0 ? { proj_id: projId } : {}),
      ...(convId && convId > 0 ? { conv_id: convId } : {}),
      ...(botId && botId > 0 ? { bot_id: botId } : {}),
      ttl_ms: 120000,
      max_uses: 6,
    };
    const pick = (r: { url?: string; token?: string } | null | undefined): string => {
      const raw = (typeof r?.url === 'string' && r.url.trim()) || (typeof r?.token === 'string' && r.token.trim() ? `/file/${r.token.trim()}` : '');
      return raw ? resolveCoreFileTokenUrl(raw, getCoreEndpoints().apiBaseUrl) : '';
    };
    let url = '';
    try {
      url = pick(await callFilesRpc<{ url?: string; token?: string }>('tool.file.preview_token', deviceId ? { ...base, device_id: deviceId } : base));
    } catch (err) {
      if (!deviceId) return '';
      void err;
    }
    if (!url && deviceId) {
      try {
        url = pick(await callFilesRpc<{ url?: string; token?: string }>('tool.file.preview_token', base));
      } catch (err) {
        void err;
      }
    }
    if (url) {
      if (mdMintedImgUrls.size >= 32) {
        const oldest = mdMintedImgUrls.keys().next().value;
        if (oldest !== undefined) mdMintedImgUrls.delete(oldest);
      }
      mdMintedImgUrls.set(localPath, url);
    }
    return url;
  }

  $effect(() => {
    void blocks;
    if (!rootEl) return;
    for (const imgEl of rootEl.querySelectorAll<HTMLImageElement>('img')) {
      imgEl.classList.add('bf-md-img');
      imgEl.setAttribute('data-bf-unified-img', 'true');
      const localPath = imgEl.getAttribute('data-bf-local-img')?.trim() ?? '';
      const hydrateLocal = (): void => {
        if (!localPath || imgEl.dataset.bfMintTried === '1') return;
        imgEl.dataset.bfMintTried = '1';
        void getOrMintMdLocalImg(localPath).then((minted) => {
          if (minted && imgEl.isConnected) imgEl.setAttribute('src', toCoreImageThumbUrl(minted, 640));
        });
      };
      if (localPath && !imgEl.getAttribute('src')) hydrateLocal();
      if (imgEl.dataset.bfErrBound !== '1') {
        imgEl.dataset.bfErrBound = '1';
        imgEl.addEventListener('error', () => {
          const cur = imgEl.getAttribute('src') ?? '';
          if (/[?&]thumb=1\b/i.test(cur) && imgEl.dataset.bfOrigTried !== '1') {
            imgEl.dataset.bfOrigTried = '1';
            imgEl.setAttribute('src', toCoreImageOriginalUrl(cur));
            return;
          }
          if (localPath) hydrateLocal();
        });
      }
    }
  });

  $effect(() => {
    const el = rootEl;
    if (!el) return;
    el.addEventListener('click', handleContainerClick);
    return () => el.removeEventListener('click', handleContainerClick);
  });

  $effect(() => {
    const activeBlocks = blocks;
    const activeTheme = resolvedTheme;
    const activeHighlighter = highlighter;
    void sourceModeSlots.size;
    const resetCache = lastTheme !== activeTheme || lastHighlighter !== activeHighlighter;
    lastTheme = activeTheme;
    lastHighlighter = activeHighlighter;
    const { activeCodeKeys, pendingCodeBlocks } = collectPendingShikiBlocks(
      activeBlocks,
      sourceModeSlots,
      activeHighlighter,
      resetCache,
      (k) => untrack(() => highlightedByKey.has(k)),
    );
    untrack(() => {
      if (resetCache) {
        highlightedByKey.clear();
      } else {
        for (const existingKey of Array.from(highlightedByKey.keys())) {
          if (!activeCodeKeys[existingKey]) highlightedByKey.delete(existingKey);
        }
      }
    });
    if (!activeHighlighter || pendingCodeBlocks.length === 0) return;
    const jobVersion = ++latestJobVersion;
    return scheduleShikiHighlightBlocks({
      blocks: pendingCodeBlocks,
      highlighter: activeHighlighter,
      theme: activeTheme,
      jobVersion,
      callerId,
      isCurrent: (v, th) => v === latestJobVersion && th === resolvedTheme,
      onResult: (k, safeCodeHtml) => highlightedByKey.set(k, safeCodeHtml),
    });
  });
</script>

<div bind:this={rootEl} class="bf-markdown" data-theme={resolvedTheme}>
  {#each blocks as block (block.key)}
    {@const html = block.isCode ? (highlightedByKey.get(block.key) ?? block.html) : block.html}
    {#if block.isCode}
      {@const slotId = block.key.split(':')[0] ?? block.key}
      {@const isPreviewActive = Boolean(block.isMarkdownPreview && block.previewHtml && !sourceModeSlots.has(slotId))}
      {@const isWrapped = !isPreviewActive && wrappedCodeSlots.has(slotId)}
      {@const copied = copiedKeys.has(block.key)}
      {@const badgeLang = getPrimaryCodeLang(block.lang) || 'text'}
      <div
        class="bf-md-block bf-md-code-wrap"
        class:is-preview={isPreviewActive}
        class:is-wrapped={isWrapped}
        data-code-block="true"
        data-block-stable={block.isStable ? 'true' : 'false'}
      >
        <div class="bf-md-code-head">
          <span class="bf-code-lang-badge">{badgeLang}</span>
          <div class="bf-code-actions">
            {#if block.isMarkdownPreview}
              <button type="button" class="bf-code-act-btn" class:is-active={!isPreviewActive} data-testid="md-preview-toggle-btn" data-block-slot={slotId} data-mode={isPreviewActive ? 'preview' : 'source'} aria-pressed={!isPreviewActive} aria-label={isPreviewActive ? t('查看源码') : t('预览排版')}>
                <UiIcon name={isPreviewActive ? 'code' : 'eye'} size={13} />
              </button>
            {/if}
            {#if !isPreviewActive}
              <button type="button" class="bf-code-act-btn" class:is-active={isWrapped} data-testid="md-code-wrap-btn" data-block-slot={slotId} aria-pressed={isWrapped} aria-label={isWrapped ? t('取消自动换行') : t('自动换行')}>
                <UiIcon name="list" size={13} />
              </button>
            {/if}
            <button type="button" class="bf-code-copy-btn" class:is-copied={copied} data-testid="md-code-copy-btn" data-copy-key={block.key} aria-label={copied ? t('已复制') : t('复制代码')} title={copied ? t('已复制') : t('复制代码')}>
              <UiIcon name={copied ? 'check' : 'copy'} size={13} />
              <span>{copied ? t('已复制') : t('复制代码')}</span>
            </button>
          </div>
        </div>
        {#if isPreviewActive}
          <div class="bf-md-preview-body" data-testid="md-preview-body">
            <!-- eslint-disable-next-line svelte/no-at-html-tags -->
            {@html withMobileTableScroll(block.previewHtml ?? '')}
          </div>
        {:else}
          <!-- eslint-disable-next-line svelte/no-at-html-tags -->
          {@html html}
        {/if}
      </div>
    {:else}
      <div class="bf-md-block" data-block-stable={block.isStable ? 'true' : 'false'}>
        <!-- eslint-disable-next-line svelte/no-at-html-tags -->
        {@html withMobileTableScroll(html)}
      </div>
    {/if}
  {/each}
</div>

<style>
  .bf-markdown { width: 100%; min-width: 0; max-width: 100%; box-sizing: border-box; color: var(--color-text-primary); font-family: var(--font-sans); line-height: 1.6; word-break: break-word; overflow-wrap: anywhere; user-select: text; -webkit-user-select: text; }
  .bf-md-block { width: 100%; min-width: 0; max-width: 100%; box-sizing: border-box; overflow-wrap: anywhere; }
  .bf-md-block :global(p) { margin: 0 0 var(--space-2); min-width: 0; max-width: 100%; overflow-wrap: anywhere; }
  .bf-md-block :global(a) { min-width: 0; max-width: 100%; overflow-wrap: anywhere; color: var(--color-accent); text-decoration: underline; text-underline-offset: 2px; touch-action: manipulation; }
  .bf-md-block :global(li) { min-width: 0; max-width: 100%; overflow-wrap: anywhere; }
  .bf-md-block :global(a.bf-md-local-link) { cursor: pointer; }
  .bf-md-block :global(img) { display: block; max-width: min(260px, 100%); max-height: 300px; min-width: 96px; min-height: 72px; border-radius: 12px; border: 1px solid var(--color-border-subtle); margin: var(--space-2) 0; object-fit: cover; background: var(--color-surface-elevated); cursor: zoom-in; transition: border-color 0.14s ease; }
  .bf-md-block :global(img.bf-md-img) { border-radius: 12px; object-fit: cover; }
  .bf-md-block :global(img:hover), .bf-md-block :global(img.bf-md-img:hover) { border-color: var(--color-accent); }
  .bf-md-block :global(blockquote) { margin: var(--space-2) 0; padding: var(--space-2) var(--space-3); border-left: 3px solid var(--color-accent); background: var(--color-surface-elevated); color: var(--color-text-secondary); }
  .bf-md-block :global(code) { font-family: var(--font-mono); font-size: 0.875em; }
  .bf-md-block :global(p code), .bf-md-block :global(li code) { overflow-wrap: anywhere; word-break: break-word; }
  .bf-md-block :global(ol), .bf-md-block :global(ul) { padding-left: var(--space-5); margin: var(--space-2) 0; }
  .bf-md-block :global(.bf-md-table-wrap) { display: block; width: 100%; max-width: 100%; overflow-x: auto; -webkit-overflow-scrolling: touch; box-sizing: border-box; margin: var(--space-2) 0; border-radius: var(--radius-sm); border: 1px solid var(--color-border-subtle); background: var(--color-surface-card); }
  .bf-md-block :global(.bf-md-table-scroll) { overflow-x: auto; -webkit-overflow-scrolling: touch; overscroll-behavior-x: contain; }
  .bf-md-block :global(table) { width: max-content; min-width: 100%; border-collapse: collapse; font-size: 0.84rem; line-height: 1.5; }
  .bf-md-block :global(thead) { background: var(--color-surface-elevated); }
  .bf-md-block :global(th), .bf-md-block :global(td) { padding: 6px 10px; border: 1px solid var(--color-border-subtle); text-align: left; vertical-align: top; min-width: 72px; max-width: 360px; word-break: keep-all; overflow-wrap: anywhere; }
  .bf-md-block :global(th) { font-weight: 600; color: var(--color-text-primary); white-space: nowrap; }
  .bf-md-block :global(tbody tr:nth-child(even)) { background: color-mix(in srgb, var(--color-surface-elevated) 45%, transparent); }
  @media (max-width: 640px) {
    .bf-md-block :global(img), .bf-md-block :global(img.bf-md-img) { max-width: min(220px, 100%); max-height: 260px; min-width: 88px; min-height: 68px; }
    .bf-md-block :global(table) { width: max-content; min-width: 100%; font-size: 0.8rem; }
    .bf-md-block :global(th), .bf-md-block :global(td) { min-width: 84px; max-width: 240px; padding: 6px 8px; white-space: normal; word-break: break-word; overflow-wrap: anywhere; }
    .bf-md-block :global(th) { white-space: nowrap; }
  }
  .bf-md-code-wrap { position: relative; border: 1px solid var(--color-border-subtle); border-radius: var(--radius-md); background: var(--color-surface-card); overflow: hidden; margin: var(--space-2) 0; }
  .bf-md-code-head { display: flex; align-items: center; justify-content: space-between; gap: 8px; min-width: 0; padding: 5px 10px; border-bottom: 1px solid var(--color-border-subtle); background: var(--color-surface-elevated); }
  .bf-code-lang-badge { min-width: 0; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; font-family: var(--font-mono); font-size: 0.7rem; color: var(--color-text-muted); }
  .bf-code-actions { display: inline-flex; align-items: center; gap: 4px; flex-shrink: 0; }
  .bf-md-code-wrap :global(pre), .bf-md-code-wrap :global(pre.bf-code-block) { max-width: 100%; overflow-x: auto; overflow-wrap: normal; }
  .bf-md-code-wrap :global(pre.bf-code-block) { width: 100%; max-width: 100%; box-sizing: border-box; margin: 0; padding: 10px 12px; border: none; border-radius: 0; -webkit-overflow-scrolling: touch; }
  .bf-md-code-wrap.is-wrapped :global(pre.bf-code-block) { white-space: pre-wrap; word-break: break-word; overflow-wrap: anywhere; overflow-x: hidden; }
  .bf-md-preview-body { padding: 10px 14px; min-width: 0; max-width: 100%; box-sizing: border-box; overflow-wrap: anywhere; word-break: break-word; }
  .bf-code-act-btn, .bf-code-copy-btn { display: inline-flex; align-items: center; justify-content: center; gap: 4px; padding: 3px 7px; border-radius: var(--radius-sm); border: 1px solid var(--color-border-subtle); background: var(--color-surface-card); color: var(--color-text-secondary); font-size: 0.72rem; line-height: 1.25; cursor: pointer; transition: color 0.14s ease, border-color 0.14s ease, background 0.14s ease; }
  .bf-code-act-btn:hover, .bf-code-copy-btn:hover { color: var(--color-text-primary); border-color: var(--color-border-strong); }
  .bf-code-act-btn.is-active { color: var(--color-accent); border-color: var(--color-accent); background: var(--color-accent-subtle); }
  .bf-code-copy-btn.is-copied { color: var(--color-success); border-color: var(--color-success); }
  @media (max-width: 640px), (pointer: coarse) {
    .bf-code-act-btn, .bf-code-copy-btn { min-height: 40px; min-width: 40px; padding: 6px 10px; touch-action: manipulation; }
  }
</style>

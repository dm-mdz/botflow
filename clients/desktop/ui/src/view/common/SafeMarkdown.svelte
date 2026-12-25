<script module lang="ts">
  let nextMarkdownCallerSeq = 0;
</script>

<script lang="ts">
  import { untrack } from 'svelte';
  import { SvelteMap, SvelteSet } from 'svelte/reactivity';
  import { copyTextToClipboard } from '../../lib/clipboard';
  import { t } from '../../lib/i18n/index.svelte';
  import { prefsStore } from '../../stores/prefs.svelte';
  import { escapeHtml, type ShikiHighlighterLike, type ThemeMode } from '../../workers/shiki-highlight';
  import UiIcon from './UiIcon.svelte';
  import { routeLocalFileClick } from './local-media';
  import {
    getPrimaryCodeLang,
    isRenderableMarkdownLang,
    isSafeExternalUrl,
    parseMarkdownBlocks,
    parseMarkdownBlocksIncremental,
    sanitizeStrictHtml,
  } from './markdown-blocks';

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
    onOpenLocalFile?: (localPath: string) => void;
    onOpenLocalImage?: (localPath: string) => void;
  }

  let {
    source,
    cacheKey,
    theme,
    streaming = false,
    highlighter = null,
    projId,
    convId,
    botId,
    deviceId,
    onOpenExternal,
    onOpenLocalFile,
    onOpenLocalImage,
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

  $effect(() => {
    const nextKey = cacheKey;
    if (nextKey !== lastCacheKey) {
      lastCacheKey = nextKey;
      untrack(() => {
        sourceModeSlots.clear();
        wrappedCodeSlots.clear();
      });
    }
  });

  function toggleSlot(set: SvelteSet<string>, ev: MouseEvent, slotId: string): void {
    ev.stopPropagation();
    ev.preventDefault();
    if (set.has(slotId)) set.delete(slotId);
    else set.add(slotId);
  }

  $effect(() => {
    return () => {
      for (const timer of copyTimers.values()) clearTimeout(timer);
      copyTimers.clear();
    };
  });

  async function copyCodeBlock(ev: MouseEvent, key: string, code: string): Promise<void> {
    ev.stopPropagation();
    ev.preventDefault();
    let ok = false;
    try {
      ok = await copyTextToClipboard(code);
    } catch {
      ok = false;
    }
    if (!ok) return;
    copiedKeys.add(key);
    const prevTimer = copyTimers.get(key);
    if (prevTimer) clearTimeout(prevTimer);
    copyTimers.set(
      key,
      setTimeout(() => {
        copiedKeys.delete(key);
        copyTimers.delete(key);
      }, 1500),
    );
  }

  let rootEl: HTMLDivElement | undefined = $state();
  let latestJobVersion = 0;
  let lastTheme: ThemeMode | null = null;
  let lastHighlighter: ShikiHighlighterLike | null = null;

  $effect(() => {
    const el = rootEl;
    if (!el) return;
    el.addEventListener('click', handleContainerClick);
    return () => {
      el.removeEventListener('click', handleContainerClick);
    };
  });

  $effect(() => {
    const activeBlocks = blocks;
    const activeTheme = resolvedTheme;
    const activeHighlighter = highlighter;
    void sourceModeSlots.size;
    const resetCache = lastTheme !== activeTheme || lastHighlighter !== activeHighlighter;
    lastTheme = activeTheme;
    lastHighlighter = activeHighlighter;

    const activeCodeKeys: Record<string, true> = Object.create(null) as Record<string, true>;
    let pendingCodeBlocks: typeof activeBlocks = [];
    for (const block of activeBlocks) {
      if (!block.isCode) continue;
      activeCodeKeys[block.key] = true;
      const slotId = block.key.split(':')[0] ?? block.key;
      const skipShiki =
        (block.isMarkdownPreview || (!block.isStable && isRenderableMarkdownLang(block.lang))) &&
        !sourceModeSlots.has(slotId);
      if (!skipShiki && activeHighlighter && (resetCache || !untrack(() => highlightedByKey.has(block.key)))) {
        pendingCodeBlocks.push(block);
      }
    }

    untrack(() => {
      if (resetCache) {
        highlightedByKey.clear();
      } else {
        for (const existingKey of Array.from(highlightedByKey.keys())) {
          if (!activeCodeKeys[existingKey]) {
            highlightedByKey.delete(existingKey);
          }
        }
      }
    });

    if (!activeHighlighter || pendingCodeBlocks.length === 0) {
      return;
    }

    const jobVersion = ++latestJobVersion;
    let cancelled = false;

    for (const block of pendingCodeBlocks) {
      void activeHighlighter
        .highlight(block.code, block.lang, activeTheme, jobVersion, callerId)
        .then((res) => {
          if (cancelled || !res) return;
          if (res.jobVersion !== latestJobVersion || res.theme !== resolvedTheme) {
            return;
          }
          const safeCodeHtml = sanitizeStrictHtml(
            `<pre class="bf-code-block" data-lang="${escapeHtml(block.lang)}"><code>${res.html}</code></pre>`,
          );
          highlightedByKey.set(block.key, safeCodeHtml);
        })
        .catch(() => {
          // Retain plain fallback block on worker error.
        });
    }

    return () => {
      cancelled = true;
    };
  });

  function handleContainerClick(ev: MouseEvent): void {
    const target = ev.target;
    if (!(target instanceof Element)) return;

    const previewBtn = target.closest<HTMLButtonElement>('[data-testid="md-preview-toggle-btn"]');
    if (previewBtn) {
      const slotId = previewBtn.getAttribute('data-block-slot') ?? '';
      if (slotId) toggleSlot(sourceModeSlots, ev, slotId);
      else { ev.stopPropagation(); ev.preventDefault(); }
      return;
    }

    const wrapBtn = target.closest<HTMLButtonElement>('[data-testid="md-code-wrap-btn"]');
    if (wrapBtn) {
      const slotId = wrapBtn.getAttribute('data-block-slot') ?? '';
      if (slotId) toggleSlot(wrappedCodeSlots, ev, slotId);
      else { ev.stopPropagation(); ev.preventDefault(); }
      return;
    }

    const copyBtn = target.closest<HTMLButtonElement>('[data-testid="md-code-copy-btn"]');
    if (copyBtn) {
      const key = copyBtn.getAttribute('data-copy-key') ?? '';
      const matched = blocks.find((b) => b.isCode && b.key === key);
      if (matched) {
        void copyCodeBlock(ev, matched.key, matched.code);
      } else {
        ev.stopPropagation();
        ev.preventDefault();
      }
      return;
    }

    const localCtx = {
      ...(projId && projId > 0 ? { projId } : {}),
      ...(convId && convId > 0 ? { convId } : {}),
      ...(botId && botId > 0 ? { botId } : {}),
      ...(deviceId ? { deviceId } : {}),
    };
    const hasLocalCtx = Object.keys(localCtx).length > 0;

    const localImg = target.closest('img[data-bf-local-img]');
    if (localImg) {
      const imgPath = localImg.getAttribute('data-bf-local-img') ?? '';
      if (imgPath) {
        ev.preventDefault();
        if (onOpenLocalImage) onOpenLocalImage(imgPath);
        else routeLocalFileClick(imgPath, undefined, hasLocalCtx ? localCtx : undefined);
      }
      return;
    }

    const localAnchor = target.closest('a[data-bf-local-path]');
    if (localAnchor) {
      ev.preventDefault();
      const filePath = localAnchor.getAttribute('data-bf-local-path') ?? '';
      if (filePath) {
        if (onOpenLocalFile) onOpenLocalFile(filePath);
        else routeLocalFileClick(filePath, undefined, hasLocalCtx ? localCtx : undefined);
      }
      return;
    }

    const anchor = target.closest('a[href]');
    if (!anchor) return;
    ev.preventDefault();
    const href = anchor.getAttribute('href') ?? '';
    if (isSafeExternalUrl(href)) {
      onOpenExternal?.(href);
    }
  }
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
              <button
                type="button"
                class="bf-code-act-btn"
                class:is-active={!isPreviewActive}
                data-testid="md-preview-toggle-btn"
                data-block-slot={slotId}
                data-mode={isPreviewActive ? 'preview' : 'source'}
                aria-pressed={!isPreviewActive}
                aria-label={isPreviewActive ? t('查看源码') : t('预览排版')}
              >
                <UiIcon name={isPreviewActive ? 'code' : 'eye'} size={13} />
              </button>
            {/if}
            {#if !isPreviewActive}
              <button
                type="button"
                class="bf-code-act-btn"
                class:is-active={isWrapped}
                data-testid="md-code-wrap-btn"
                data-block-slot={slotId}
                aria-pressed={isWrapped}
                aria-label={isWrapped ? t('取消自动换行') : t('自动换行')}
              >
                <UiIcon name="list" size={13} />
              </button>
            {/if}
            <button
              type="button"
              class="bf-code-copy-btn"
              class:is-copied={copied}
              data-testid="md-code-copy-btn"
              data-copy-key={block.key}
              aria-label={copied ? t('已复制') : t('复制代码')}
              title={copied ? t('已复制') : t('复制代码')}
            >
              <UiIcon name={copied ? 'check' : 'copy'} size={13} />
              <span>{copied ? t('已复制') : t('复制代码')}</span>
            </button>
          </div>
        </div>
        {#if isPreviewActive}
          <div class="bf-md-preview-body" data-testid="md-preview-body">
            <!-- eslint-disable-next-line svelte/no-at-html-tags -->
            {@html block.previewHtml}
          </div>
        {:else}
          <!-- eslint-disable-next-line svelte/no-at-html-tags -->
          {@html html}
        {/if}
      </div>
    {:else}
      <div class="bf-md-block" data-block-stable={block.isStable ? 'true' : 'false'}>
        <!-- eslint-disable-next-line svelte/no-at-html-tags -->
        {@html html}
      </div>
    {/if}
  {/each}
</div>

<style>
  .bf-markdown {
    width: 100%;
    min-width: 0;
    max-width: 100%;
    box-sizing: border-box;
    color: var(--color-text-primary);
    font-family: var(--font-sans);
    line-height: 1.6;
    word-break: break-word;
    overflow-wrap: anywhere;
    user-select: text;
    -webkit-user-select: text;
  }

  .bf-md-block {
    width: 100%;
    min-width: 0;
    max-width: 100%;
    box-sizing: border-box;
    overflow-wrap: anywhere;
  }

  .bf-md-block :global(p) {
    margin: 0 0 var(--space-2);
    min-width: 0;
    max-width: 100%;
    overflow-wrap: anywhere;
  }

  .bf-md-block :global(a) {
    min-width: 0;
    max-width: 100%;
    overflow-wrap: anywhere;
    color: var(--color-accent);
    text-decoration: underline;
    text-underline-offset: 2px;
  }

  .bf-md-block :global(li) {
    min-width: 0;
    max-width: 100%;
    overflow-wrap: anywhere;
  }

  .bf-md-block :global(a.bf-md-local-link) {
    cursor: pointer;
  }

  .bf-md-block :global(img) {
    display: block;
    max-width: min(100%, 480px);
    max-height: 360px;
    border-radius: var(--radius-md);
    border: 1px solid var(--color-border-subtle);
    margin: var(--space-2) 0;
    object-fit: contain;
    background: var(--color-surface-elevated);
  }

  .bf-md-block :global(img.bf-md-local-img) {
    cursor: zoom-in;
  }

  .bf-md-block :global(blockquote) {
    margin: var(--space-2) 0;
    padding: var(--space-2) var(--space-3);
    border-left: 3px solid var(--color-accent);
    background: var(--color-surface-elevated);
    color: var(--color-text-secondary);
  }

  .bf-md-block :global(code) { font-family: var(--font-mono); font-size: 0.875em; }
  .bf-md-block :global(p code), .bf-md-block :global(li code) { overflow-wrap: anywhere; word-break: break-word; }
  .bf-md-block :global(ol), .bf-md-block :global(ul) { padding-left: var(--space-5); margin: var(--space-2) 0; }
  .bf-md-block :global(.bf-md-table-wrap) { display: block; width: 100%; max-width: 100%; overflow-x: auto; -webkit-overflow-scrolling: touch; box-sizing: border-box; margin: var(--space-2) 0; border-radius: var(--radius-sm); border: 1px solid var(--color-border-subtle); background: var(--color-surface-card); }
  .bf-md-block :global(table) { width: max-content; min-width: 100%; border-collapse: collapse; font-size: 0.84rem; line-height: 1.5; }
  .bf-md-block :global(thead) { background: var(--color-surface-elevated); }
  .bf-md-block :global(th), .bf-md-block :global(td) { padding: 6px 10px; border: 1px solid var(--color-border-subtle); text-align: left; vertical-align: top; min-width: 72px; max-width: 360px; word-break: keep-all; overflow-wrap: anywhere; }
  .bf-md-block :global(th) { font-weight: 600; color: var(--color-text-primary); white-space: nowrap; }
  .bf-md-block :global(tbody tr:nth-child(even)) { background: color-mix(in srgb, var(--color-surface-elevated) 45%, transparent); }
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
</style>

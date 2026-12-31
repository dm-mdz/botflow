/** Click routing & Shiki syntax-highlight scheduling helpers for SafeMarkdown.svelte. */
import { hostBridge, isControlOnlyHost, isTouchTabletHost } from '../../app/host_platform_adapter';
import { mediaPreviewStore } from '../../bindings/media_preview.svelte';
import { workspaceStore } from '../../bindings/workspace.svelte';
import { escapeHtml, type ShikiHighlighterLike, type ThemeMode } from '../../workers/shiki_highlight';
import { basenameOfLocalPath, isCoreFilePreviewUrl, isFollowerOrRemotePrimaryHost, normalizeLocalFileHref, routeLocalFileClick, toCoreImageOriginalUrl } from './local_media';
import { routePreviewOrExternalUrl } from './preview_link_router';
import { isRenderableMarkdownLang, isSafeExternalUrl, resolveCoreFileTokenUrl, sanitizeStrictHtml, type parseMarkdownBlocks } from './markdown_blocks';

export type MarkdownBlock = ReturnType<typeof parseMarkdownBlocks>[number];

export interface MarkdownClickRoutingContext {
  blocks: readonly MarkdownBlock[]; projId?: number; convId?: number; botId?: number; deviceId?: string;
  onToggleSourceMode: (ev: MouseEvent, slotId: string) => void;
  onToggleWrap: (ev: MouseEvent, slotId: string) => void;
  onCopyCode: (ev: MouseEvent, key: string, code: string) => void;
  onOpenExternal?: (url: string) => void;
  onOpenPreviewUrl?: (url: string, title?: string) => void;
  onOpenLocalFile?: (localPath: string) => void;
  onOpenLocalImage?: (localPath: string) => void;
  onOpenImage?: (img: { src: string; name: string }) => void;
}

const SAFE_INLINE_IMG_RE = /^(?:data:image\/(?:png|jpeg|jpg|webp|gif);base64,[A-Za-z0-9+/=]+$|blob:)/i;
const DESKTOP_LOOPBACK_HTTP_RE = /^http:\/\/127\.0\.0\.1(?::\d+)?\//i;

export const withMobileTableScroll = (html: string): string =>
  html.includes('bf-md-table-wrap') ? html.replaceAll('bf-md-table-wrap bf-table-scroll', 'bf-md-table-wrap bf-table-scroll bf-md-table-scroll') : html;

export function collectPendingShikiBlocks(
  activeBlocks: readonly MarkdownBlock[], sourceModeSlots: ReadonlySet<string>,
  activeHighlighter: ShikiHighlighterLike | null, resetCache: boolean, hasCached: (key: string) => boolean,
): { activeCodeKeys: Record<string, true>; pendingCodeBlocks: MarkdownBlock[] } {
  const activeCodeKeys: Record<string, true> = Object.create(null) as Record<string, true>;
  const pendingCodeBlocks: MarkdownBlock[] = [];
  for (const block of activeBlocks) {
    if (!block.isCode) continue;
    activeCodeKeys[block.key] = true;
    const slotId = block.key.split(':')[0] ?? block.key;
    const skipShiki = (block.isMarkdownPreview || (!block.isStable && isRenderableMarkdownLang(block.lang))) && !sourceModeSlots.has(slotId);
    if (!skipShiki && activeHighlighter && (resetCache || !hasCached(block.key))) pendingCodeBlocks.push(block);
  }
  return { activeCodeKeys, pendingCodeBlocks };
}

export function scheduleShikiHighlightBlocks(opts: {
  blocks: readonly MarkdownBlock[]; highlighter: ShikiHighlighterLike; theme: ThemeMode; jobVersion: number;
  callerId: string; isCurrent: (jobVersion: number, theme: ThemeMode) => boolean; onResult: (key: string, safeCodeHtml: string) => void;
}): () => void {
  let cancelled = false;
  for (const block of opts.blocks) {
    void opts.highlighter.highlight(block.code, block.lang, opts.theme, opts.jobVersion, opts.callerId).then((res) => {
      if (cancelled || !res || !opts.isCurrent(res.jobVersion, res.theme)) return;
      opts.onResult(block.key, sanitizeStrictHtml(`<pre class="bf-code-block" data-lang="${escapeHtml(block.lang)}"><code>${res.html}</code></pre>`));
    }).catch(() => undefined);
  }
  return () => { cancelled = true; };
}

export function isDesktopRestrictedExternalImageUrl(rawSrc: string): boolean {
  const clean = rawSrc.trim();
  if (!clean || isControlOnlyHost() || isTouchTabletHost() || isCoreFilePreviewUrl(clean) || SAFE_INLINE_IMG_RE.test(clean)) return false;
  if (/^https:\/\//i.test(clean)) return true;
  return /^http:\/\//i.test(clean) ? !DESKTOP_LOOPBACK_HTTP_RE.test(clean) : false;
}

function openMarkdownImageTarget(origSrc: string, name: string, onOpenImage?: (img: { src: string; name: string }) => void): void {
  if (onOpenImage) return onOpenImage({ src: origSrc, name });
  mediaPreviewStore.openLightbox({ path: origSrc, name, kind: 'image', url: origSrc, originalUrl: origSrc, preferOriginal: true });
}

function stopEvent(ev: MouseEvent): void {
  ev.stopPropagation();
  ev.preventDefault();
}

export function routeMarkdownContainerClick(ev: MouseEvent, ctx: MarkdownClickRoutingContext): void {
  const target = ev.target;
  if (!(target instanceof Element)) return;
  const previewBtn = target.closest<HTMLButtonElement>('[data-testid="md-preview-toggle-btn"]');
  if (previewBtn) {
    const slotId = previewBtn.getAttribute('data-block-slot') ?? '';
    return slotId ? ctx.onToggleSourceMode(ev, slotId) : stopEvent(ev);
  }
  const wrapBtn = target.closest<HTMLButtonElement>('[data-testid="md-code-wrap-btn"]');
  if (wrapBtn) {
    const slotId = wrapBtn.getAttribute('data-block-slot') ?? '';
    return slotId ? ctx.onToggleWrap(ev, slotId) : stopEvent(ev);
  }
  const copyBtn = target.closest<HTMLButtonElement>('[data-testid="md-code-copy-btn"]');
  if (copyBtn) {
    const key = copyBtn.getAttribute('data-copy-key') ?? '';
    const matched = ctx.blocks.find((b) => b.isCode && b.key === key);
    return matched ? ctx.onCopyCode(ev, matched.key, matched.code) : stopEvent(ev);
  }
  const botExecDev = !ctx.deviceId && ctx.botId ? workspaceStore.getBot(ctx.botId)?.execDeviceId?.trim() : '';
  const effectiveDeviceId = ctx.deviceId || botExecDev || undefined;
  const localCtx = {
    ...(ctx.projId && ctx.projId > 0 ? { projId: ctx.projId } : {}),
    ...(ctx.convId && ctx.convId > 0 ? { convId: ctx.convId } : {}),
    ...(ctx.botId && ctx.botId > 0 ? { botId: ctx.botId } : {}),
    ...(effectiveDeviceId ? { deviceId: effectiveDeviceId } : {}),
  };
  const optCtx = Object.keys(localCtx).length > 0 ? localCtx : undefined;
  const localImg = target.closest('img[data-bf-local-img]');
  if (localImg) {
    const imgPath = localImg.getAttribute('data-bf-local-img') ?? '';
    if (!imgPath) return;
    ev.preventDefault();
    if (ctx.onOpenLocalImage) return ctx.onOpenLocalImage(imgPath);
    const rawSrc = (localImg.getAttribute('src') ?? '').trim();
    if (ctx.onOpenImage && (isCoreFilePreviewUrl(rawSrc) || SAFE_INLINE_IMG_RE.test(rawSrc))) {
      const origSrc = isCoreFilePreviewUrl(rawSrc) ? resolveCoreFileTokenUrl(toCoreImageOriginalUrl(rawSrc)) : rawSrc;
      return ctx.onOpenImage({ src: origSrc, name: (localImg.getAttribute('alt') ?? '').trim() || basenameOfLocalPath(imgPath) });
    }
    routeLocalFileClick(imgPath, undefined, optCtx);
    return;
  }
  const inlineImg = target.closest('img[src]');
  if (inlineImg) {
    const rawSrc = (inlineImg.getAttribute('src') ?? '').trim();
    const altName = (inlineImg.getAttribute('alt') ?? '').trim();
    if (isCoreFilePreviewUrl(rawSrc)) {
      ev.preventDefault();
      const origSrc = resolveCoreFileTokenUrl(toCoreImageOriginalUrl(rawSrc));
      return openMarkdownImageTarget(origSrc, altName || basenameOfLocalPath(origSrc.split('?')[0] ?? 'image'), ctx.onOpenImage);
    }
    if (SAFE_INLINE_IMG_RE.test(rawSrc)) {
      ev.preventDefault();
      return openMarkdownImageTarget(rawSrc, altName || 'image', ctx.onOpenImage);
    }
    if (isSafeExternalUrl(rawSrc)) {
      ev.preventDefault();
      if (isDesktopRestrictedExternalImageUrl(rawSrc)) {
        if (ctx.onOpenExternal) return ctx.onOpenExternal(rawSrc);
        routePreviewOrExternalUrl(rawSrc, { title: altName || undefined, onOpenExternal: (u) => { void hostBridge.openExternalPath(u); }, isControlOnly: false, isFollowerOrRemote: isFollowerOrRemotePrimaryHost() });
        return;
      }
      return openMarkdownImageTarget(rawSrc, altName || basenameOfLocalPath(rawSrc.split('?')[0] ?? 'image'), ctx.onOpenImage);
    }
  }
  const localAnchor = target.closest('a[data-bf-local-path]');
  if (localAnchor) {
    ev.preventDefault();
    const filePath = localAnchor.getAttribute('data-bf-local-path') ?? '';
    if (filePath) (ctx.onOpenLocalFile ? ctx.onOpenLocalFile(filePath) : routeLocalFileClick(filePath, undefined, optCtx));
    return;
  }
  const anchor = target.closest('a[href]');
  if (!anchor) return;
  ev.preventDefault();
  const href = anchor.getAttribute('href') ?? '';
  const localHref = /^file:\/\//i.test(href.trim()) ? normalizeLocalFileHref(href) : null;
  if (localHref) return void (ctx.onOpenLocalFile ? ctx.onOpenLocalFile(localHref) : routeLocalFileClick(localHref, undefined, optCtx));
  if (isSafeExternalUrl(href)) {
    routePreviewOrExternalUrl(href, {
      title: anchor.textContent?.trim() || undefined, onOpenPreviewUrl: ctx.onOpenPreviewUrl, onOpenExternal: ctx.onOpenExternal,
      isControlOnly: isControlOnlyHost(), isFollowerOrRemote: isFollowerOrRemotePrimaryHost(), resolveRemoteLoopback: true,
      ctx: { ...(effectiveDeviceId ? { execDeviceId: effectiveDeviceId } : {}), ...(ctx.projId && ctx.projId > 0 ? { projId: ctx.projId } : {}), ...(ctx.botId && ctx.botId > 0 ? { botId: ctx.botId } : {}), ...(ctx.convId && ctx.convId > 0 ? { convId: ctx.convId } : {}) },
    });
  }
}

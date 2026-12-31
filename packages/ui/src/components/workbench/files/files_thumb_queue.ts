/** Concurrency-limited thumbnail token loader & LRU cache for library & files views. */
import { SvelteMap, SvelteSet } from 'svelte/reactivity';
import { hostBridge } from '../../../app/host_platform_adapter';
import { registerAccountPurgeHook } from '../../../bindings/account_switch_purge';
import { classifyPreviewKind, issueAttachPreviewToken, resolvePreviewUrl, type AttachItem } from './file_attach_helpers';
import { buildCoreThumbUrl, fetchThumbObjectUrl, isImageThumbCandidate, resolveFileThumbnailUrl, revokeThumbEntry } from './file_explorer_model';

const MAX_THUMB_CONCURRENCY = 6;
const MAX_RESOLVED_THUMBS = 48;
const activeThumbLoaders = new Set<{ clearCache: () => void }>();
export function clearFilesThumbQueue(): void {
  for (const loader of activeThumbLoaders) loader.clearCache();
}
registerAccountPurgeHook('files_thumb_queue', clearFilesThumbQueue);
export const isMediaThumbCandidate = (item: AttachItem): boolean =>
  isImageThumbCandidate(item) || classifyPreviewKind(item.mime_type, item.file_path) === 'video';
export interface ThumbCacheEntry { path: string; url: string; isBlob: boolean }
type ThumbFetchCtx = { projId: number; workdir?: string; isMounted: () => boolean; retried: Set<string>; failed: Set<string>; onResolved: (e: ThumbCacheEntry) => void };

async function fetchThumbTokenWithRetry(item: AttachItem, reqKey: string, ctx: ThumbFetchCtx): Promise<void> {
  const isVideo = classifyPreviewKind(item.mime_type, item.file_path) === 'video';
  for (let attempt = 0; attempt < 2; attempt += 1) {
    try {
      const info = await issueAttachPreviewToken(item, ctx.projId, ctx.workdir);
      if (!ctx.isMounted() || !info?.url) return;
      if (isVideo) {
        const videoUrl = resolvePreviewUrl(hostBridge.apiBaseUrl, info.url);
        return videoUrl ? ctx.onResolved({ path: item.file_path, url: `${videoUrl}#t=0.01`, isBlob: false }) : void ctx.failed.add(reqKey);
      }
      const thumbUrl = buildCoreThumbUrl(info.url, 320);
      if (!thumbUrl) return;
      const resolved = await fetchThumbObjectUrl(thumbUrl);
      if (!ctx.isMounted()) return void (resolved?.isBlob && revokeThumbEntry(resolved));
      if (resolved?.retryable403 && attempt === 0 && !ctx.retried.has(reqKey)) {
        ctx.retried.add(reqKey);
        continue;
      }
      if (resolved?.url && !resolved.retryable403) ctx.onResolved({ path: item.file_path, url: resolved.url, isBlob: resolved.isBlob });
      else ctx.failed.add(reqKey);
      return;
    } catch {
      if (ctx.isMounted()) ctx.failed.add(reqKey);
      return;
    }
  }
}

function createThumbIntersectionBinder(onVisible: (item: AttachItem) => void) {
  const observed = new WeakMap<Element, AttachItem>();
  let observer: IntersectionObserver | null = null;
  const attach = (node: Element, item: AttachItem): void => {
    if (!isMediaThumbCandidate(item)) return;
    if (!observer && typeof IntersectionObserver === 'function') {
      observer = new IntersectionObserver((entries) => {
        for (const entry of entries) {
          if (!entry.isIntersecting) continue;
          const hit = observed.get(entry.target);
          observer?.unobserve(entry.target);
          if (hit) onVisible(hit);
        }
      }, { rootMargin: '120px', threshold: 0.01 });
    }
    if (!observer) return onVisible(item);
    observed.set(node, item);
    observer.observe(node);
  };
  return {
    observeNode(node: Element, item: AttachItem) {
      attach(node, item);
      return {
        update: (next: AttachItem) => { observer?.unobserve(node); attach(node, next); },
        destroy: () => { observer?.unobserve(node); observed.delete(node); },
      };
    },
    disconnect: () => { observer?.disconnect(); observer = null; },
  };
}

export function createFilesThumbLoader(opts: { getProjId: () => number | null | undefined; getWorkdir: () => string | null | undefined }) {
  const resolvedThumbs = new SvelteMap<number, ThumbCacheEntry>();
  const thumbAccessOrder = new Set<number>();
  const failedThumbs = new SvelteSet<string>();
  const requestedKeys = new Set<string>();
  const retried = new Set<string>();
  const failed = new Set<string>();
  const pendingQueue: Array<{ item: AttachItem; reqKey: string }> = [];
  let activeRequests = 0;
  let cacheGen = 0;
  let mounted = true;

  const touchOrder = (id: number): void => {
    thumbAccessOrder.delete(id);
    thumbAccessOrder.add(id);
  };
  const directUrl = (item: AttachItem, workdir?: string | null): string | null => {
    const u = resolveFileThumbnailUrl(item, workdir ?? undefined);
    return u && !failedThumbs.has(`${item.id}:${u}`) ? u : null;
  };
  const dropEntry = (id: number): ThumbCacheEntry | undefined => {
    const prev = resolvedThumbs.get(id);
    resolvedThumbs.delete(id);
    thumbAccessOrder.delete(id);
    if (prev) revokeThumbEntry(prev);
    return prev;
  };
  const rememberThumb = (id: number, entry: ThumbCacheEntry): void => {
    const prev = resolvedThumbs.get(id);
    if (prev && prev.url !== entry.url) revokeThumbEntry(prev);
    resolvedThumbs.set(id, entry);
    touchOrder(id);
    while (resolvedThumbs.size > MAX_RESOLVED_THUMBS) {
      const victimId = Array.from(thumbAccessOrder).find((cid) => cid !== id);
      if (victimId === undefined) break;
      const evicted = dropEntry(victimId);
      if (evicted) requestedKeys.delete(`${victimId}:${evicted.path}`);
    }
  };
  const drainQueue = (): void => {
    while (mounted && activeRequests < MAX_THUMB_CONCURRENCY && pendingQueue.length > 0) {
      const job = pendingQueue.shift()!;
      const gen = cacheGen;
      activeRequests += 1;
      void fetchThumbTokenWithRetry(job.item, job.reqKey, {
        projId: opts.getProjId() ?? job.item.proj_id ?? 0, workdir: opts.getWorkdir() ?? undefined,
        isMounted: () => mounted && gen === cacheGen, retried, failed,
        onResolved: (entry) => (gen === cacheGen ? rememberThumb(job.item.id, entry) : revokeThumbEntry(entry)),
      }).finally(() => {
        activeRequests -= 1;
        drainQueue();
      });
    }
  };
  const enqueue = (item: AttachItem, reqKey: string): void => {
    requestedKeys.add(reqKey);
    pendingQueue.push({ item, reqKey });
    drainQueue();
  };
  const requestVisible = (item: AttachItem, workdir?: string | null): void => {
    if (!mounted || !isMediaThumbCandidate(item) || directUrl(item, workdir)) return;
    const reqKey = `${item.id}:${item.file_path}`;
    if (!requestedKeys.has(reqKey) && !failed.has(reqKey)) enqueue(item, reqKey);
  };
  const ioBinder = createThumbIntersectionBinder((item) => requestVisible(item, opts.getWorkdir()));
  const clearCache = (): void => {
    cacheGen += 1;
    pendingQueue.length = 0;
    requestedKeys.clear();
    retried.clear();
    failed.clear();
    failedThumbs.clear();
    for (const id of Array.from(resolvedThumbs.keys())) dropEntry(id);
  };
  const regHandle = { clearCache };
  activeThumbLoaders.add(regHandle);

  return {
    syncItems(items: readonly AttachItem[], workdir?: string | null): void {
      let eager = 0;
      for (const item of items) {
        const cached = resolvedThumbs.get(item.id);
        if (cached && cached.path !== item.file_path) {
          const oldKey = `${item.id}:${cached.path}`;
          dropEntry(item.id);
          requestedKeys.delete(oldKey);
          retried.delete(oldKey);
        } else if (cached) touchOrder(item.id);
        if (!isImageThumbCandidate(item) || eager >= MAX_RESOLVED_THUMBS || directUrl(item, workdir)) continue;
        eager += 1;
        const reqKey = `${item.id}:${item.file_path}`;
        if (!requestedKeys.has(reqKey)) enqueue(item, reqKey);
      }
    },
    requestVisible,
    observeNode: ioBinder.observeNode,
    thumbFor(item: AttachItem, workdir?: string | null): string | null {
      const cached = resolvedThumbs.get(item.id);
      if (cached && cached.path === item.file_path && !failedThumbs.has(`${item.id}:${cached.url}`)) {
        touchOrder(item.id);
        return cached.url;
      }
      return directUrl(item, workdir);
    },
    handleThumbError(item: AttachItem, url: string): void {
      failedThumbs.add(`${item.id}:${url}`);
      const reqKey = `${item.id}:${item.file_path}`;
      const cached = resolvedThumbs.get(item.id);
      if (cached?.url === url) {
        dropEntry(item.id);
        if (!cached.isBlob && !retried.has(reqKey) && isImageThumbCandidate(item)) {
          retried.add(reqKey);
          enqueue(item, reqKey);
        }
      } else if (isImageThumbCandidate(item) && !requestedKeys.has(reqKey)) {
        enqueue(item, reqKey);
      }
    },
    dispose(): void {
      mounted = false;
      activeThumbLoaders.delete(regHandle);
      ioBinder.disconnect();
      clearCache();
    },
  };
}

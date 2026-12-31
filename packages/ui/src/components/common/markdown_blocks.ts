import { marked } from 'marked';
import type { ThemeMode } from '../../workers/shiki_highlight';
import { preprocessMarkdownLocalPaths } from './local_media';
import {
  advanceLineScannerState, createLineScannerState, fnv1aHash, getPrimaryCodeLang, isCodeToken,
  isRenderableMarkdownLang, MAX_STREAMING_MD_PREVIEW_CHARS, normalizeCjkBoldDelimiters,
  REF_LINK_DEF_RE, renderMarkdownPreviewHtml, renderPlainCodeBlockHtml, renderTokenWithLinks,
  resolvePartialTailSplit, splitStreamingMarkdownPrefix, type LineScannerState,
} from './markdown_block_helpers';
import {
  getNormalizedCoreApiBaseUrl, isSafeExternalUrl, isSafeImageUrl,
  resolveCoreFileTokenUrl, sanitizeStrictHtml,
} from './markdown_sanitize';

export {
  getNormalizedCoreApiBaseUrl, getPrimaryCodeLang, isRenderableMarkdownLang, isSafeExternalUrl,
  isSafeImageUrl, MAX_STREAMING_MD_PREVIEW_CHARS, normalizeCjkBoldDelimiters,
  resolveCoreFileTokenUrl, sanitizeStrictHtml, splitStreamingMarkdownPrefix,
};

export interface RenderedMarkdownBlock {
  readonly key: string;
  readonly isStable: boolean;
  readonly isCode: boolean;
  readonly lang: string;
  readonly code: string;
  readonly html: string;
  readonly isMarkdownPreview?: boolean;
  readonly previewHtml?: string;
}

interface CachedBlockEntry { readonly raw: string; readonly html: string }
interface CachedDocEntry { readonly source: string; readonly blocks: RenderedMarkdownBlock[] }
interface CachedPrefixEntry { readonly apiBase: string; readonly prefix: string; readonly blocks: RenderedMarkdownBlock[] }
interface IncrementalMdState extends LineScannerState {
  theme: ThemeMode;
  apiBase: string;
  lastSource: string;
  scannedLen: number;
  completeLinePos: number;
  frozenBlocks: RenderedMarkdownBlock[];
}

export const MAX_MARKDOWN_BLOCK_CACHE = 2400;
const MAX_FINALIZED_DOC_CACHE = 400;
const MAX_STREAM_PREFIX_CACHE = 64;
const MAX_INCREMENTAL_MD_STREAMS = 32;

const stableBlockCache = new Map<string, CachedBlockEntry>();
const finalizedDocCache = new Map<string, CachedDocEntry>();
const streamPrefixCache = new Map<string, CachedPrefixEntry>();
const incrementalMdCache = new Map<string, IncrementalMdState>();
let lastStreamPrefixByTheme: Partial<Record<ThemeMode, CachedPrefixEntry>> = {};

function touchLru<V>(map: Map<string, V>, key: string, match: (v: V) => boolean): V | undefined {
  const hit = map.get(key);
  if (hit === undefined || !match(hit)) return undefined;
  map.delete(key);
  map.set(key, hit);
  return hit;
}

function putLru<V>(map: Map<string, V>, maxSize: number, key: string, value: V): void {
  if (map.has(key)) map.delete(key);
  else if (map.size >= maxSize) {
    const oldest = map.keys().next().value;
    if (oldest !== undefined) map.delete(oldest);
  }
  map.set(key, value);
}

export function clearMarkdownBlockCache(): void {
  stableBlockCache.clear();
  finalizedDocCache.clear();
  streamPrefixCache.clear();
  incrementalMdCache.clear();
  lastStreamPrefixByTheme = {};
}

function renderMarkdownSlice(
  slice: string,
  theme: ThemeMode,
  apiBaseKey: string,
  streamingTail: boolean,
  baseIndex: number,
): RenderedMarkdownBlock[] {
  const preprocessed = normalizeCjkBoldDelimiters(preprocessMarkdownLocalPaths(slice));
  const tokens = marked.lexer(preprocessed, { gfm: true, breaks: false });
  const visibleTokens = tokens.filter((t) => t.type !== 'space' && t.type !== 'def');
  if (visibleTokens.length === 0) return [];

  const linksHash = fnv1aHash(JSON.stringify(tokens.links));
  const lastIdx = visibleTokens.length - 1;
  const blocks: RenderedMarkdownBlock[] = [];

  for (let i = 0; i < visibleTokens.length; i += 1) {
    const token = visibleTokens[i]!;
    const isStable = !streamingTail || i < lastIdx;
    const rawHash = fnv1aHash(token.raw);
    const blockKey = `${baseIndex + i}:${rawHash}`;

    if (isCodeToken(token)) {
      const lang = (token.lang ?? '').trim();
      const codeCacheKey = `code:${theme}:${rawHash}`;
      let plainCodeHtml = isStable ? touchLru(stableBlockCache, codeCacheKey, (e) => e.raw === token.raw)?.html : undefined;
      if (plainCodeHtml === undefined) {
        plainCodeHtml = renderPlainCodeBlockHtml(lang, token.text);
        if (isStable) putLru(stableBlockCache, MAX_MARKDOWN_BLOCK_CACHE, codeCacheKey, { raw: token.raw, html: plainCodeHtml });
      }
      let previewHtml: string | undefined;
      if (isRenderableMarkdownLang(lang) && (isStable || token.text.length <= MAX_STREAMING_MD_PREVIEW_CHARS)) {
        const previewCacheKey = `md-preview:${theme}:${apiBaseKey}:${rawHash}`;
        previewHtml = isStable ? touchLru(stableBlockCache, previewCacheKey, (e) => e.raw === token.raw)?.html : undefined;
        if (previewHtml === undefined) {
          previewHtml = renderMarkdownPreviewHtml(preprocessMarkdownLocalPaths(token.text)) || undefined;
          if (isStable && previewHtml !== undefined) {
            putLru(stableBlockCache, MAX_MARKDOWN_BLOCK_CACHE, previewCacheKey, { raw: token.raw, html: previewHtml });
          }
        }
      }
      blocks.push({
        key: blockKey, isStable, isCode: true, lang, code: token.text, html: plainCodeHtml,
        ...(previewHtml ? { isMarkdownPreview: true, previewHtml } : {}),
      });
      continue;
    }

    const cacheKey = `${theme}:${apiBaseKey}:${linksHash}:${rawHash}`;
    const cached = isStable ? touchLru(stableBlockCache, cacheKey, (e) => e.raw === token.raw)?.html : undefined;
    const html = cached ?? renderTokenWithLinks(token, tokens.links);
    if (isStable && cached === undefined) {
      putLru(stableBlockCache, MAX_MARKDOWN_BLOCK_CACHE, cacheKey, { raw: token.raw, html });
    }
    blocks.push({ key: blockKey, isStable, isCode: false, lang: '', code: '', html });
  }

  return blocks;
}

export function parseMarkdownBlocks(source: string, theme: ThemeMode, streaming = false): RenderedMarkdownBlock[] {
  if (!source) return [];
  const apiBaseKey = getNormalizedCoreApiBaseUrl();

  if (!streaming) {
    const docKey = `${theme}:${apiBaseKey}:${source.length}:${fnv1aHash(source)}`;
    const cachedDoc = touchLru(finalizedDocCache, docKey, (e) => e.source === source)?.blocks;
    if (cachedDoc !== undefined) return cachedDoc;
    const blocks = renderMarkdownSlice(source, theme, apiBaseKey, false, 0);
    putLru(finalizedDocCache, MAX_FINALIZED_DOC_CACHE, docKey, { source, blocks });
    return blocks;
  }

  const { stablePrefix, tail } = splitStreamingMarkdownPrefix(source);
  if (!stablePrefix) return renderMarkdownSlice(source, theme, apiBaseKey, true, 0);

  const prefixKey = `${theme}:${apiBaseKey}:${stablePrefix.length}:${fnv1aHash(stablePrefix)}`;
  let prefixBlocks = touchLru(streamPrefixCache, prefixKey, (e) => e.prefix === stablePrefix)?.blocks;
  if (prefixBlocks === undefined) {
    const recent = lastStreamPrefixByTheme[theme];
    if (recent && recent.apiBase === apiBaseKey && stablePrefix.length > recent.prefix.length && stablePrefix.startsWith(recent.prefix)) {
      const deltaBlocks = renderMarkdownSlice(stablePrefix.slice(recent.prefix.length), theme, apiBaseKey, false, recent.blocks.length);
      prefixBlocks = deltaBlocks.length > 0 ? [...recent.blocks, ...deltaBlocks] : recent.blocks;
    } else {
      prefixBlocks = renderMarkdownSlice(stablePrefix, theme, apiBaseKey, false, 0);
    }
    const entry: CachedPrefixEntry = { apiBase: apiBaseKey, prefix: stablePrefix, blocks: prefixBlocks };
    putLru(streamPrefixCache, MAX_STREAM_PREFIX_CACHE, prefixKey, entry);
    lastStreamPrefixByTheme[theme] = entry;
  }

  const tailBlocks = renderMarkdownSlice(tail, theme, apiBaseKey, true, prefixBlocks.length);
  return tailBlocks.length > 0 ? [...prefixBlocks, ...tailBlocks] : prefixBlocks;
}

/** BF-623 (S-3): Strictly O(1)-per-frame incremental block-frozen Markdown parser. */
export function parseMarkdownBlocksIncremental(
  cacheKey: string,
  source: string,
  theme: ThemeMode,
  streaming = false,
): RenderedMarkdownBlock[] {
  if (!source) {
    incrementalMdCache.delete(cacheKey);
    return [];
  }
  if (!streaming) {
    incrementalMdCache.delete(cacheKey);
    return parseMarkdownBlocks(source, theme, false);
  }
  const apiBaseKey = getNormalizedCoreApiBaseUrl();
  if (REF_LINK_DEF_RE.test(source)) {
    incrementalMdCache.delete(cacheKey);
    return renderMarkdownSlice(source, theme, apiBaseKey, true, 0);
  }

  let state = incrementalMdCache.get(cacheKey);
  const canContinue =
    state !== undefined &&
    state.theme === theme &&
    state.apiBase === apiBaseKey &&
    source.length >= state.scannedLen &&
    source.startsWith(state.lastSource);

  if (!canContinue) {
    state = { ...createLineScannerState(), theme, apiBase: apiBaseKey, lastSource: '', scannedLen: 0, completeLinePos: 0, frozenBlocks: [] };
  }

  const prevSafeSplit = state!.lastSafeSplit;
  let pos = state!.completeLinePos;
  while (pos < source.length) {
    const nlIdx = source.indexOf('\n', pos);
    if (nlIdx === -1) break;
    const rawLine = nlIdx > pos && source.charCodeAt(nlIdx - 1) === 13 ? source.slice(pos, nlIdx - 1) : source.slice(pos, nlIdx);
    const nextPos = nlIdx + 1;
    advanceLineScannerState(state!, rawLine, nextPos);
    pos = nextPos;
  }
  state!.completeLinePos = pos;

  const effectiveSplit = pos < source.length ? resolvePartialTailSplit(state!, source.slice(pos), state!.lastSafeSplit) : state!.lastSafeSplit;
  if (effectiveSplit > prevSafeSplit && effectiveSplit < source.length) {
    const newBlocks = renderMarkdownSlice(source.slice(prevSafeSplit, effectiveSplit), theme, apiBaseKey, false, state!.frozenBlocks.length);
    for (const blk of newBlocks) state!.frozenBlocks.push(blk);
    state!.lastSafeSplit = effectiveSplit;
  }

  state!.lastSource = source;
  state!.scannedLen = source.length;
  putLru(incrementalMdCache, MAX_INCREMENTAL_MD_STREAMS, cacheKey, state!);

  const tail = state!.lastSafeSplit > 0 ? source.slice(state!.lastSafeSplit) : source;
  const tailBlocks = renderMarkdownSlice(tail, theme, apiBaseKey, true, state!.frozenBlocks.length);
  return tailBlocks.length > 0 ? [...state!.frozenBlocks, ...tailBlocks] : [...state!.frozenBlocks];
}

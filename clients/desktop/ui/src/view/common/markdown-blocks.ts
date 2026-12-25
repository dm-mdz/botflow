import { marked } from 'marked';
import type { ThemeMode } from '../../workers/shiki-highlight';
import { preprocessMarkdownLocalPaths } from './local-media';
import {
  advanceLineScannerState,
  createLineScannerState,
  fnv1aHash,
  getPrimaryCodeLang,
  isCodeToken,
  isRenderableMarkdownLang,
  MAX_STREAMING_MD_PREVIEW_CHARS,
  REF_LINK_DEF_RE,
  renderMarkdownPreviewHtml,
  renderPlainCodeBlockHtml,
  renderTokenWithLinks,
  resolvePartialTailSplit,
  splitStreamingMarkdownPrefix,
  type LineScannerState,
} from './markdown-block-helpers';
import {
  isSafeExternalUrl,
  isSafeImageUrl,
  sanitizeStrictHtml,
} from './markdown-sanitize';

export {
  getPrimaryCodeLang,
  isRenderableMarkdownLang,
  isSafeExternalUrl,
  isSafeImageUrl,
  MAX_STREAMING_MD_PREVIEW_CHARS,
  sanitizeStrictHtml,
  splitStreamingMarkdownPrefix,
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

interface CachedBlockEntry {
  readonly raw: string;
  readonly html: string;
}

export const MAX_MARKDOWN_BLOCK_CACHE = 2400;
const MAX_FINALIZED_DOC_CACHE = 400;
const MAX_STREAM_PREFIX_CACHE = 64;
const MAX_INCREMENTAL_MD_STREAMS = 32;

interface IncrementalMdState extends LineScannerState {
  theme: ThemeMode;
  lastSource: string;
  scannedLen: number;
  completeLinePos: number;
  frozenBlocks: RenderedMarkdownBlock[];
}

interface CachedDocEntry {
  readonly source: string;
  readonly blocks: RenderedMarkdownBlock[];
}

interface CachedPrefixEntry {
  readonly prefix: string;
  readonly blocks: RenderedMarkdownBlock[];
}

const stableBlockCache = new Map<string, CachedBlockEntry>();
const finalizedDocCache = new Map<string, CachedDocEntry>();
const streamPrefixCache = new Map<string, CachedPrefixEntry>();
const incrementalMdCache = new Map<string, IncrementalMdState>();
let lastStreamPrefixByTheme: Partial<Record<ThemeMode, CachedPrefixEntry>> = {};

function getCachedHtml(cacheKey: string, expectedRaw: string): string | undefined {
  const hit = stableBlockCache.get(cacheKey);
  if (hit !== undefined && hit.raw === expectedRaw) {
    stableBlockCache.delete(cacheKey);
    stableBlockCache.set(cacheKey, hit);
    return hit.html;
  }
  return undefined;
}

function setCachedHtml(cacheKey: string, raw: string, html: string): void {
  if (stableBlockCache.has(cacheKey)) {
    stableBlockCache.delete(cacheKey);
  } else if (stableBlockCache.size >= MAX_MARKDOWN_BLOCK_CACHE) {
    const oldest = stableBlockCache.keys().next().value;
    if (oldest !== undefined) {
      stableBlockCache.delete(oldest);
    }
  }
  stableBlockCache.set(cacheKey, { raw, html });
}

function getCachedFinalizedDoc(
  docKey: string,
  expectedSource: string,
): RenderedMarkdownBlock[] | undefined {
  const hit = finalizedDocCache.get(docKey);
  if (hit !== undefined && hit.source === expectedSource) {
    finalizedDocCache.delete(docKey);
    finalizedDocCache.set(docKey, hit);
    return hit.blocks;
  }
  return undefined;
}

function setCachedFinalizedDoc(
  docKey: string,
  source: string,
  blocks: RenderedMarkdownBlock[],
): void {
  if (finalizedDocCache.has(docKey)) {
    finalizedDocCache.delete(docKey);
  } else if (finalizedDocCache.size >= MAX_FINALIZED_DOC_CACHE) {
    const oldest = finalizedDocCache.keys().next().value;
    if (oldest !== undefined) finalizedDocCache.delete(oldest);
  }
  finalizedDocCache.set(docKey, { source, blocks });
}

function getCachedStreamPrefix(
  prefixKey: string,
  expectedPrefix: string,
): RenderedMarkdownBlock[] | undefined {
  const hit = streamPrefixCache.get(prefixKey);
  if (hit !== undefined && hit.prefix === expectedPrefix) {
    streamPrefixCache.delete(prefixKey);
    streamPrefixCache.set(prefixKey, hit);
    return hit.blocks;
  }
  return undefined;
}

function setCachedStreamPrefix(
  theme: ThemeMode,
  prefixKey: string,
  prefix: string,
  blocks: RenderedMarkdownBlock[],
): void {
  const entry: CachedPrefixEntry = { prefix, blocks };
  if (streamPrefixCache.has(prefixKey)) {
    streamPrefixCache.delete(prefixKey);
  } else if (streamPrefixCache.size >= MAX_STREAM_PREFIX_CACHE) {
    const oldest = streamPrefixCache.keys().next().value;
    if (oldest !== undefined) streamPrefixCache.delete(oldest);
  }
  streamPrefixCache.set(prefixKey, entry);
  lastStreamPrefixByTheme[theme] = entry;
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
  streamingTail: boolean,
  baseIndex: number,
): RenderedMarkdownBlock[] {
  const preprocessed = preprocessMarkdownLocalPaths(slice);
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
      let plainCodeHtml = isStable ? getCachedHtml(codeCacheKey, token.raw) : undefined;
      if (plainCodeHtml === undefined) {
        plainCodeHtml = renderPlainCodeBlockHtml(lang, token.text);
        if (isStable) setCachedHtml(codeCacheKey, token.raw, plainCodeHtml);
      }
      let previewHtml: string | undefined;
      if (isRenderableMarkdownLang(lang) && (isStable || token.text.length <= MAX_STREAMING_MD_PREVIEW_CHARS)) {
        const previewCacheKey = `md-preview:${theme}:${rawHash}`;
        previewHtml = isStable ? getCachedHtml(previewCacheKey, token.raw) : undefined;
        if (previewHtml === undefined) {
          const rendered = renderMarkdownPreviewHtml(preprocessMarkdownLocalPaths(token.text));
          previewHtml = rendered || undefined;
          if (isStable && previewHtml !== undefined) setCachedHtml(previewCacheKey, token.raw, previewHtml);
        }
      }
      blocks.push({
        key: blockKey,
        isStable,
        isCode: true,
        lang,
        code: token.text,
        html: plainCodeHtml,
        ...(previewHtml ? { isMarkdownPreview: true, previewHtml } : {}),
      });
      continue;
    }

    const cacheKey = `${theme}:${linksHash}:${rawHash}`;
    let html: string;
    if (isStable) {
      const cached = getCachedHtml(cacheKey, token.raw);
      if (cached !== undefined) {
        html = cached;
      } else {
        html = renderTokenWithLinks(token, tokens.links);
        setCachedHtml(cacheKey, token.raw, html);
      }
    } else {
      html = renderTokenWithLinks(token, tokens.links);
    }

    blocks.push({
      key: blockKey,
      isStable,
      isCode: false,
      lang: '',
      code: '',
      html,
    });
  }

  return blocks;
}

/**
 * Splits Markdown by `marked.lexer(src)` top-level token boundaries (DD-12 §4.1 / FE-AUD-16).
 * Preserves loose list numbering, multi-line blockquotes, nested fenced blocks, and reference links.
 * During streaming, caches rendered stable prefix blocks incrementally so per-chunk work is O(1).
 */
export function parseMarkdownBlocks(
  source: string,
  theme: ThemeMode,
  streaming = false,
): RenderedMarkdownBlock[] {
  if (!source) return [];

  if (!streaming) {
    const docKey = `${theme}:${source.length}:${fnv1aHash(source)}`;
    const cachedDoc = getCachedFinalizedDoc(docKey, source);
    if (cachedDoc !== undefined) return cachedDoc;
    const blocks = renderMarkdownSlice(source, theme, false, 0);
    setCachedFinalizedDoc(docKey, source, blocks);
    return blocks;
  }

  const { stablePrefix, tail } = splitStreamingMarkdownPrefix(source);
  if (!stablePrefix) {
    return renderMarkdownSlice(source, theme, true, 0);
  }

  const prefixKey = `${theme}:${stablePrefix.length}:${fnv1aHash(stablePrefix)}`;
  let prefixBlocks = getCachedStreamPrefix(prefixKey, stablePrefix);
  if (prefixBlocks === undefined) {
    const recent = lastStreamPrefixByTheme[theme];
    if (
      recent &&
      stablePrefix.length > recent.prefix.length &&
      stablePrefix.startsWith(recent.prefix)
    ) {
      const delta = stablePrefix.slice(recent.prefix.length);
      const deltaBlocks = renderMarkdownSlice(delta, theme, false, recent.blocks.length);
      prefixBlocks = deltaBlocks.length > 0 ? [...recent.blocks, ...deltaBlocks] : recent.blocks;
    } else {
      prefixBlocks = renderMarkdownSlice(stablePrefix, theme, false, 0);
    }
    setCachedStreamPrefix(theme, prefixKey, stablePrefix, prefixBlocks);
  }

  const tailBlocks = renderMarkdownSlice(tail, theme, true, prefixBlocks.length);
  return tailBlocks.length > 0 ? [...prefixBlocks, ...tailBlocks] : prefixBlocks;
}

function setIncrementalState(cacheKey: string, state: IncrementalMdState): void {
  if (incrementalMdCache.has(cacheKey)) {
    incrementalMdCache.delete(cacheKey);
  } else if (incrementalMdCache.size >= MAX_INCREMENTAL_MD_STREAMS) {
    const oldest = incrementalMdCache.keys().next().value;
    if (oldest !== undefined) incrementalMdCache.delete(oldest);
  }
  incrementalMdCache.set(cacheKey, state);
}

/**
 * BF-623 (S-3): Strictly O(1)-per-frame incremental block-frozen Markdown parser.
 * Scans only newly appended bytes from `completeLinePos`, permanently freezing closed blocks
 * by object reference (`===`) so Svelte `{#each blocks as block (block.key)}` never rebuilds
 * historical DOM nodes.
 */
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
  if (REF_LINK_DEF_RE.test(source)) {
    incrementalMdCache.delete(cacheKey);
    return renderMarkdownSlice(source, theme, true, 0);
  }

  let state = incrementalMdCache.get(cacheKey);
  const canContinue =
    state !== undefined &&
    state.theme === theme &&
    source.length >= state.scannedLen &&
    source.startsWith(state.lastSource);

  if (!canContinue) {
    state = {
      ...createLineScannerState(),
      theme,
      lastSource: '',
      scannedLen: 0,
      completeLinePos: 0,
      frozenBlocks: [],
    };
  }

  const prevSafeSplit = state!.lastSafeSplit;
  let pos = state!.completeLinePos;
  const total = source.length;
  while (pos < total) {
    const nlIdx = source.indexOf('\n', pos);
    if (nlIdx === -1) break;
    const rawLine =
      nlIdx > pos && source.charCodeAt(nlIdx - 1) === 13
        ? source.slice(pos, nlIdx - 1)
        : source.slice(pos, nlIdx);
    const nextPos = nlIdx + 1;
    advanceLineScannerState(state!, rawLine, nextPos);
    pos = nextPos;
  }
  state!.completeLinePos = pos;

  const effectiveSplit =
    pos < total
      ? resolvePartialTailSplit(state!, source.slice(pos), state!.lastSafeSplit)
      : state!.lastSafeSplit;

  if (effectiveSplit > prevSafeSplit && effectiveSplit < total) {
    const newlyClosed = source.slice(prevSafeSplit, effectiveSplit);
    const newBlocks = renderMarkdownSlice(newlyClosed, theme, false, state!.frozenBlocks.length);
    for (const blk of newBlocks) state!.frozenBlocks.push(blk);
    state!.lastSafeSplit = effectiveSplit;
  }

  state!.lastSource = source;
  state!.scannedLen = total;
  setIncrementalState(cacheKey, state!);

  const tail = state!.lastSafeSplit > 0 ? source.slice(state!.lastSafeSplit) : source;
  const tailBlocks = renderMarkdownSlice(tail, theme, true, state!.frozenBlocks.length);
  return tailBlocks.length > 0 ? [...state!.frozenBlocks, ...tailBlocks] : [...state!.frozenBlocks];
}

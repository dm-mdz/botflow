import { marked, type Token, type Tokens, type TokensList } from 'marked';
import { escapeHtml } from '../../workers/shiki-highlight';
import { sanitizeStrictHtml } from './markdown-sanitize';

export const REF_LINK_DEF_RE = /(?:^|\n)[ \t]{0,3}\[[^\]\n]+\]:[ \t]*\S/;
export const MAX_STREAMING_MD_PREVIEW_CHARS = 24_000;
const MARKDOWN_PREVIEW_LANGS = new Set(['markdown', 'md', 'mkd', 'mdown']);
const FENCE_OPEN_RE = /^[ ]{0,3}(`{3,}|~{3,})/;
const LIST_ITEM_RE = /^[ ]{0,3}(?:[-*+]|\d+[.)])[ \t]/;
const BLOCKQUOTE_RE = /^[ ]{0,3}>/;
const INDENTED_LINE_RE = /^(?:\t| {4})/;
const TABLE_BLOCK_RE = /<table\b[^>]*>[\s\S]*?<\/table>/gi;

export interface LineScannerState {
  inFence: boolean;
  fenceChar: string;
  fenceLen: number;
  prevKind: 'list' | 'quote' | 'other' | 'none';
  sawBlank: boolean;
  candidateBoundary: number;
  lastSafeSplit: number;
}

export function createLineScannerState(): LineScannerState {
  return {
    inFence: false,
    fenceChar: '',
    fenceLen: 0,
    prevKind: 'none',
    sawBlank: false,
    candidateBoundary: 0,
    lastSafeSplit: 0,
  };
}

export function fnv1aHash(input: string): string {
  let hash = 0x811c9dc5;
  for (let i = 0; i < input.length; i += 1) {
    hash ^= input.charCodeAt(i);
    hash = Math.imul(hash, 0x01000193);
  }
  return (hash >>> 0).toString(16);
}

export function advanceLineScannerState(
  state: LineScannerState,
  rawLine: string,
  nextPos: number,
): void {
  if (state.inFence) {
    const m = FENCE_OPEN_RE.exec(rawLine);
    if (
      m &&
      m[1]![0] === state.fenceChar &&
      m[1]!.length >= state.fenceLen &&
      rawLine.slice(m[0].length).trim() === ''
    ) {
      state.inFence = false;
      state.fenceChar = '';
      state.fenceLen = 0;
    }
    state.prevKind = 'other';
    state.sawBlank = false;
    return;
  }
  if (rawLine.trim().length === 0) {
    if (state.prevKind !== 'none') {
      state.sawBlank = true;
      state.candidateBoundary = nextPos;
    }
    return;
  }
  if (state.sawBlank && state.candidateBoundary > 0) {
    const isIndented = INDENTED_LINE_RE.test(rawLine);
    const isQuoteCont = state.prevKind === 'quote' && BLOCKQUOTE_RE.test(rawLine);
    const isListCont = state.prevKind === 'list' && LIST_ITEM_RE.test(rawLine);
    if (!isIndented && !isQuoteCont && !isListCont) {
      state.lastSafeSplit = state.candidateBoundary;
    }
    state.sawBlank = false;
  }
  const fenceMatch = FENCE_OPEN_RE.exec(rawLine);
  if (fenceMatch) {
    state.inFence = true;
    state.fenceChar = fenceMatch[1]![0]!;
    state.fenceLen = fenceMatch[1]!.length;
    state.prevKind = 'other';
  } else if (BLOCKQUOTE_RE.test(rawLine)) {
    state.prevKind = 'quote';
  } else if (LIST_ITEM_RE.test(rawLine)) {
    state.prevKind = 'list';
  } else {
    state.prevKind = 'other';
  }
}

export function resolvePartialTailSplit(
  state: LineScannerState,
  partial: string,
  effectiveSplit: number,
): number {
  if (state.inFence || !state.sawBlank || state.candidateBoundary <= effectiveSplit) {
    return effectiveSplit;
  }
  if (partial.trim().length === 0) {
    return effectiveSplit;
  }
  const isIndented = INDENTED_LINE_RE.test(partial);
  const isQuoteCont = state.prevKind === 'quote' && BLOCKQUOTE_RE.test(partial);
  const isListCont = state.prevKind === 'list' && LIST_ITEM_RE.test(partial);
  const ambiguousPrefix =
    (state.prevKind === 'list' && /^[ ]{0,3}(?:[-*+]|\d+[.)]?)$/.test(partial)) ||
    (state.prevKind === 'quote' && /^[ ]{0,3}$/.test(partial)) ||
    /^[ ]{1,3}$/.test(partial);
  if (!isIndented && !isQuoteCont && !isListCont && !ambiguousPrefix) {
    return state.candidateBoundary;
  }
  return effectiveSplit;
}

/**
 * Splits a streaming Markdown document at the last safe top-level blank-line boundary
 * outside any fenced code block, preserving loose lists, multi-line blockquotes,
 * indented continuations, and reference link definitions.
 */
export function splitStreamingMarkdownPrefix(source: string): {
  stablePrefix: string;
  tail: string;
} {
  if (!source || (source.indexOf('\n\n') === -1 && source.indexOf('\r\n\r\n') === -1)) {
    return { stablePrefix: '', tail: source };
  }
  if (REF_LINK_DEF_RE.test(source)) {
    return { stablePrefix: '', tail: source };
  }

  const state = createLineScannerState();
  let pos = 0;
  const total = source.length;
  while (pos < total) {
    const nlIdx = source.indexOf('\n', pos);
    const lineEnd = nlIdx === -1 ? total : nlIdx;
    const rawLine =
      lineEnd > pos && source.charCodeAt(lineEnd - 1) === 13
        ? source.slice(pos, lineEnd - 1)
        : source.slice(pos, lineEnd);
    const nextPos = nlIdx === -1 ? total : nlIdx + 1;
    advanceLineScannerState(state, rawLine, nextPos);
    pos = nextPos;
  }

  if (state.lastSafeSplit <= 0 || state.lastSafeSplit >= total) {
    return { stablePrefix: '', tail: source };
  }
  return {
    stablePrefix: source.slice(0, state.lastSafeSplit),
    tail: source.slice(state.lastSafeSplit),
  };
}

export function wrapMarkdownTables(html: string): string {
  return html.replace(
    TABLE_BLOCK_RE,
    (tableHtml) => `<div class="bf-md-table-wrap bf-table-scroll">${tableHtml}</div>`,
  );
}

export function renderTokenWithLinks(token: Token, links: TokensList['links']): string {
  const tokenSlice = Object.assign([token], { links }) as TokensList;
  const rawHtml = marked.parser(tokenSlice, { gfm: true, breaks: false });
  return wrapMarkdownTables(sanitizeStrictHtml(rawHtml));
}

export function isCodeToken(token: Token): token is Tokens.Code {
  return token.type === 'code';
}

export function renderPlainCodeBlockHtml(lang: string, codeText: string): string {
  return sanitizeStrictHtml(
    `<pre class="bf-code-block" data-lang="${escapeHtml(lang)}"><code><span class="tok-plain">${escapeHtml(codeText)}</span></code></pre>`,
  );
}

export function getPrimaryCodeLang(lang: string): string {
  return (lang ?? '').trim().split(/\s+/)[0]?.toLowerCase() ?? '';
}

export function isRenderableMarkdownLang(lang: string): boolean {
  return MARKDOWN_PREVIEW_LANGS.has(getPrimaryCodeLang(lang));
}

export function renderMarkdownPreviewHtml(preprocessedMarkdown: string): string {
  if (!preprocessedMarkdown.trim()) return '';
  const tokens = marked.lexer(preprocessedMarkdown, { gfm: true, breaks: false });
  const rawHtml = marked.parser(tokens, { gfm: true, breaks: false });
  return wrapMarkdownTables(sanitizeStrictHtml(rawHtml));
}

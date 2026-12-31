import { marked, type Token, type Tokens, type TokensList } from 'marked';
import { escapeHtml } from '../../workers/shiki_highlight';
import { sanitizeStrictHtml } from './markdown_sanitize';

export const REF_LINK_DEF_RE = /(?:^|\n)[ \t]{0,3}\[[^\]\n]+\]:[ \t]*\S/;
export const MAX_STREAMING_MD_PREVIEW_CHARS = 24_000;
const MARKDOWN_PREVIEW_LANGS = new Set(['markdown', 'md', 'mkd', 'mdown']);
const FENCE_OPEN_RE = /^[ ]{0,3}(`{3,}|~{3,})/;
const LIST_ITEM_RE = /^[ ]{0,3}(?:[-*+]|\d+[.)])[ \t]/;
const BLOCKQUOTE_RE = /^[ ]{0,3}>/;
const INDENTED_LINE_RE = /^(?:\t| {4})/;
const TABLE_BLOCK_RE = /<table\b[^>]*>[\s\S]*?<\/table>/gi;
const PUNCT_SYM_RE = /[\p{P}\p{S}]/u;
const WORD_CHAR_RE = /[^\s\p{P}\p{S}]/u;
const CJK_OR_FULLWIDTH_RE = /[\u3000-\u303f\u3400-\u9fff\uf900-\ufaff\uff00-\uffef]/;
const INLINE_CODE_RE = /(`+)[^\n]*?\1/g;
const PROTECTED_OR_BOLD_RE = /<\/?[A-Za-z][^>\n]*>|https?:\/\/[^\s<>"'`)}\]]+|(?<![*\\])\*\*([^\s*](?:[^*\n]|(?<!\*)\*(?!\*))*?[^\s*]|[^\s*])\*\*(?!\*)/g;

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
  return { inFence: false, fenceChar: '', fenceLen: 0, prevKind: 'none', sawBlank: false, candidateBoundary: 0, lastSafeSplit: 0 };
}

export function fnv1aHash(input: string): string {
  let hash = 0x811c9dc5;
  for (let i = 0; i < input.length; i += 1) {
    hash ^= input.charCodeAt(i);
    hash = Math.imul(hash, 0x01000193);
  }
  return (hash >>> 0).toString(16);
}

function isClosingFence(line: string, fenceChar: string, fenceLen: number): boolean {
  const m = FENCE_OPEN_RE.exec(line);
  return Boolean(m && m[1]![0] === fenceChar && m[1]!.length >= fenceLen && line.slice(m[0].length).trim() === '');
}

function normalizeCjkBoldLine(line: string): string {
  if (!line.includes('**') || !CJK_OR_FULLWIDTH_RE.test(line)) return line;
  const codeSpans: string[] = [];
  const masked = line.includes('`')
    ? line.replace(INLINE_CODE_RE, (m) => `\uE000${codeSpans.push(m) - 1}\uE001`)
    : line;
  const replaced = masked.replace(PROTECTED_OR_BOLD_RE, (full, inner: string | undefined, offset: number, src: string) => {
    if (inner === undefined) return full;
    const beforeOpen = offset > 0 ? src[offset - 1]! : '';
    const afterOpen = inner[0]!;
    const beforeClose = inner[inner.length - 1]!;
    const afterClose = offset + full.length < src.length ? src[offset + full.length]! : '';
    const openFails = PUNCT_SYM_RE.test(afterOpen) && Boolean(beforeOpen) && WORD_CHAR_RE.test(beforeOpen);
    const closeFails = PUNCT_SYM_RE.test(beforeClose) && Boolean(afterClose) && WORD_CHAR_RE.test(afterClose);
    if ((openFails || closeFails) && CJK_OR_FULLWIDTH_RE.test(beforeOpen + inner + afterClose)) {
      return `<strong>${inner}</strong>`;
    }
    return full;
  });
  return codeSpans.length > 0 ? replaced.replace(/\uE000(\d+)\uE001/g, (_, idx: string) => codeSpans[Number(idx)] ?? '') : replaced;
}

/** BF-1164: Code-fence & inline-code-aware normalizer for CommonMark §6.2 CJK punctuation-adjacent `**bold**`. */
export function normalizeCjkBoldDelimiters(md: string): string {
  if (!md || !md.includes('**') || !CJK_OR_FULLWIDTH_RE.test(md)) return md;
  const lines = md.split('\n');
  let [inFence, fenceChar, fenceLen, changed] = [false, '', 0, false];
  for (let idx = 0; idx < lines.length; idx += 1) {
    const raw = lines[idx]!;
    const stripped = raw.endsWith('\r') ? raw.slice(0, -1) : raw;
    if (inFence) {
      if (isClosingFence(stripped, fenceChar, fenceLen)) [inFence, fenceChar, fenceLen] = [false, '', 0];
      continue;
    }
    const open = FENCE_OPEN_RE.exec(stripped);
    if (open) {
      [inFence, fenceChar, fenceLen] = [true, open[1]![0]!, open[1]!.length];
      continue;
    }
    const next = normalizeCjkBoldLine(stripped);
    if (next !== stripped) {
      lines[idx] = raw.endsWith('\r') ? `${next}\r` : next;
      changed = true;
    }
  }
  return changed ? lines.join('\n') : md;
}

export function advanceLineScannerState(state: LineScannerState, rawLine: string, nextPos: number): void {
  if (state.inFence) {
    if (isClosingFence(rawLine, state.fenceChar, state.fenceLen)) {
      [state.inFence, state.fenceChar, state.fenceLen] = [false, '', 0];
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
    const cont = INDENTED_LINE_RE.test(rawLine) || (state.prevKind === 'quote' && BLOCKQUOTE_RE.test(rawLine)) || (state.prevKind === 'list' && LIST_ITEM_RE.test(rawLine));
    if (!cont) state.lastSafeSplit = state.candidateBoundary;
    state.sawBlank = false;
  }
  const fenceMatch = FENCE_OPEN_RE.exec(rawLine);
  if (fenceMatch) {
    [state.inFence, state.fenceChar, state.fenceLen, state.prevKind] = [true, fenceMatch[1]![0]!, fenceMatch[1]!.length, 'other'];
  } else {
    state.prevKind = BLOCKQUOTE_RE.test(rawLine) ? 'quote' : LIST_ITEM_RE.test(rawLine) ? 'list' : 'other';
  }
}

export function resolvePartialTailSplit(state: LineScannerState, partial: string, effectiveSplit: number): number {
  if (state.inFence || !state.sawBlank || state.candidateBoundary <= effectiveSplit || partial.trim().length === 0) return effectiveSplit;
  const blocked =
    INDENTED_LINE_RE.test(partial) ||
    (state.prevKind === 'quote' && (BLOCKQUOTE_RE.test(partial) || /^[ ]{0,3}$/.test(partial))) ||
    (state.prevKind === 'list' && (LIST_ITEM_RE.test(partial) || /^[ ]{0,3}(?:[-*+]|\d+[.)]?)$/.test(partial))) ||
    /^[ ]{1,3}$/.test(partial);
  return blocked ? effectiveSplit : state.candidateBoundary;
}

export function splitStreamingMarkdownPrefix(source: string): { stablePrefix: string; tail: string } {
  if (!source || (source.indexOf('\n\n') === -1 && source.indexOf('\r\n\r\n') === -1) || REF_LINK_DEF_RE.test(source)) {
    return { stablePrefix: '', tail: source };
  }
  const state = createLineScannerState();
  let pos = 0;
  while (pos < source.length) {
    const nlIdx = source.indexOf('\n', pos);
    const lineEnd = nlIdx === -1 ? source.length : nlIdx;
    const rawLine = lineEnd > pos && source.charCodeAt(lineEnd - 1) === 13 ? source.slice(pos, lineEnd - 1) : source.slice(pos, lineEnd);
    const nextPos = nlIdx === -1 ? source.length : nlIdx + 1;
    advanceLineScannerState(state, rawLine, nextPos);
    pos = nextPos;
  }
  if (state.lastSafeSplit <= 0 || state.lastSafeSplit >= source.length) return { stablePrefix: '', tail: source };
  return { stablePrefix: source.slice(0, state.lastSafeSplit), tail: source.slice(state.lastSafeSplit) };
}

export function wrapMarkdownTables(html: string): string {
  return html.replace(TABLE_BLOCK_RE, (tableHtml) => `<div class="bf-md-table-wrap bf-table-scroll">${tableHtml}</div>`);
}

export function renderTokenWithLinks(token: Token, links: TokensList['links']): string {
  const rawHtml = marked.parser(Object.assign([token], { links }) as TokensList, { gfm: true, breaks: false });
  return wrapMarkdownTables(sanitizeStrictHtml(rawHtml));
}

export function isCodeToken(token: Token): token is Tokens.Code {
  return token.type === 'code';
}

export function renderPlainCodeBlockHtml(lang: string, codeText: string): string {
  return sanitizeStrictHtml(`<pre class="bf-code-block" data-lang="${escapeHtml(lang)}"><code><span class="tok-plain">${escapeHtml(codeText)}</span></code></pre>`);
}

export function getPrimaryCodeLang(lang: string): string {
  return (lang ?? '').trim().split(/\s+/)[0]?.toLowerCase() ?? '';
}

export function isRenderableMarkdownLang(lang: string): boolean {
  return MARKDOWN_PREVIEW_LANGS.has(getPrimaryCodeLang(lang));
}

export function renderMarkdownPreviewHtml(preprocessedMarkdown: string): string {
  if (!preprocessedMarkdown.trim()) return '';
  const tokens = marked.lexer(normalizeCjkBoldDelimiters(preprocessedMarkdown), { gfm: true, breaks: false });
  return wrapMarkdownTables(sanitizeStrictHtml(marked.parser(tokens, { gfm: true, breaks: false })));
}

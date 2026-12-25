import { dedupeThinkingText } from '../../lib/thinking-dedupe';

export interface ThoughtInlineToken {
  kind: 'text' | 'strong' | 'code';
  text: string;
}

export interface ThoughtParagraph {
  heading: boolean;
  tokens: ThoughtInlineToken[];
}

const STANDALONE_BOLD_RE = /^\*\*([^*\n]+?)\*\*$/;
const GLUED_BOLD_RE = /(\*\*[^*\n]+?\*\*)(?=\*\*[^*\n]+?\*\*)/g;
const INLINE_TOKEN_RE = /(\*\*[^*\n]+?\*\*|`[^`\n]+?`)/g;

/**
 * Repairs concatenated reasoning headings such as `**TitleA****TitleB**`
 * emitted by Codex streaming chunks without newlines between reasoning items.
 */
export function normalizeThoughtText(raw: string): string {
  if (!raw) return '';
  let text = dedupeThinkingText(raw).replace(/\r\n?/g, '\n');
  let prev = '';
  while (text !== prev) {
    prev = text;
    text = text.replace(GLUED_BOLD_RE, '$1\n');
  }
  return text.trim();
}

export function parseThoughtInlineTokens(line: string): ThoughtInlineToken[] {
  if (!line) return [];
  const tokens: ThoughtInlineToken[] = [];
  let cursor = 0;
  for (const match of line.matchAll(INLINE_TOKEN_RE)) {
    const idx = match.index ?? 0;
    const raw = match[0];
    if (idx > cursor) {
      tokens.push({ kind: 'text', text: line.slice(cursor, idx) });
    }
    if (raw.startsWith('**') && raw.endsWith('**') && raw.length > 4) {
      tokens.push({ kind: 'strong', text: raw.slice(2, -2) });
    } else if (raw.startsWith('`') && raw.endsWith('`') && raw.length > 2) {
      tokens.push({ kind: 'code', text: raw.slice(1, -1) });
    } else {
      tokens.push({ kind: 'text', text: raw });
    }
    cursor = idx + raw.length;
  }
  if (cursor < line.length) {
    tokens.push({ kind: 'text', text: line.slice(cursor) });
  }
  return tokens;
}

const MAX_THOUGHT_RESULT_CACHE = 64;
const MAX_THOUGHT_BLOCK_CACHE = 256;
const thoughtResultCache = new Map<string, ThoughtParagraph[]>();
const thoughtBlockCache = new Map<string, ThoughtParagraph[]>();

function lruGet<V>(cache: Map<string, V>, key: string): V | undefined {
  const hit = cache.get(key);
  if (hit !== undefined) {
    cache.delete(key);
    cache.set(key, hit);
  }
  return hit;
}

function lruSet<V>(cache: Map<string, V>, key: string, value: V, limit: number): void {
  if (cache.has(key)) cache.delete(key);
  cache.set(key, value);
  if (cache.size > limit) {
    const oldest = cache.keys().next().value;
    if (oldest !== undefined) cache.delete(oldest);
  }
}

function parseSingleThoughtBlock(block: string): ThoughtParagraph[] {
  const cached = lruGet(thoughtBlockCache, block);
  if (cached) return cached;

  const lines = block
    .split('\n')
    .map((l) => l.trim())
    .filter((l) => l.length > 0);
  if (lines.length === 0) return [];

  const paragraphs: ThoughtParagraph[] = [];
  const textBuf: string[] = [];
  const flushTextBuf = (): void => {
    if (textBuf.length === 0) return;
    const joined = textBuf.join('\n');
    const tokens = parseThoughtInlineTokens(joined);
    if (tokens.length > 0) paragraphs.push({ heading: false, tokens });
    textBuf.length = 0;
  };

  for (const line of lines) {
    const headingMatch = line.match(STANDALONE_BOLD_RE);
    if (headingMatch && headingMatch[1]) {
      flushTextBuf();
      paragraphs.push({
        heading: true,
        tokens: [{ kind: 'strong', text: headingMatch[1].trim() }],
      });
    } else {
      textBuf.push(line);
    }
  }
  flushTextBuf();
  lruSet(thoughtBlockCache, block, paragraphs, MAX_THOUGHT_BLOCK_CACHE);
  return paragraphs;
}

export function parseThoughtParagraphs(raw: string): ThoughtParagraph[] {
  if (!raw) return [];
  const exact = lruGet(thoughtResultCache, raw);
  if (exact) return exact;

  const normalized = normalizeThoughtText(raw);
  if (!normalized) return [];

  const blocks = normalized.split(/\n{2,}/);
  const paragraphs: ThoughtParagraph[] = [];

  for (const block of blocks) {
    const parsed = parseSingleThoughtBlock(block);
    for (const p of parsed) paragraphs.push(p);
  }

  lruSet(thoughtResultCache, raw, paragraphs, MAX_THOUGHT_RESULT_CACHE);
  return paragraphs;
}

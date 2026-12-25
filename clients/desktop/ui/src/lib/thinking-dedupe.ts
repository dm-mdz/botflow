/**
 * Thinking-text merge & deduplication helpers (BF-385).
 *
 * Prevents duplicate reasoning text when ACP harnesses or stream replays emit:
 * 1. Cumulative snapshots (chunk starts with accumulated thinking);
 * 2. Exact full-block / trailing-paragraph replays at reasoning completion;
 * 3. Delta-by-delta replays or pre-persisted duplicated thinking strings (`A + sep + A`).
 */

const MIN_DEDUPE_LEN = 12;
const MIN_PARA_DEDUPE_LEN = 16;

function collapseRepeatedHalves(text: string): string {
  const trimmed = text.trim();
  if (trimmed.length < MIN_DEDUPE_LEN * 2) return text;
  const mid = Math.floor(trimmed.length / 2);
  let leftEnd = mid;
  let rightStart = mid;
  while (leftEnd > 0 && /\s/.test(trimmed[leftEnd - 1]!)) leftEnd--;
  while (rightStart < trimmed.length && /\s/.test(trimmed[rightStart]!)) rightStart++;
  if (
    leftEnd >= MIN_DEDUPE_LEN &&
    leftEnd === trimmed.length - rightStart &&
    trimmed.slice(0, leftEnd) === trimmed.slice(rightStart)
  ) {
    return trimmed.slice(0, leftEnd);
  }
  return text;
}

export function dedupeThinkingText(raw: string): string {
  if (!raw) return '';
  let text = raw.replace(/\r\n?/g, '\n');
  let prev = '';
  while (text !== prev) {
    prev = text;
    text = collapseRepeatedHalves(text);
  }

  const parts = text.split(/\n{2,}/);
  if (parts.length > 1) {
    const out: string[] = [];
    for (const part of parts) {
      const pTrim = part.trim();
      const prevTrim = out.length > 0 ? out[out.length - 1]!.trim() : '';
      if (pTrim.length >= MIN_PARA_DEDUPE_LEN && pTrim === prevTrim) {
        continue;
      }
      out.push(part);
    }
    text = out.join('\n\n');
    text = collapseRepeatedHalves(text);
  }
  return text;
}

export function mergeThinkingChunk(current: string, chunk: string): string {
  if (!chunk) return current;
  const normChunk = chunk.replace(/\r\n?/g, '\n');
  if (!current) return dedupeThinkingText(normChunk);

  const normCur = current.replace(/\r\n?/g, '\n');
  const curTrim = normCur.trim();
  const chunkTrim = normChunk.trim();
  if (!curTrim) return dedupeThinkingText(normChunk);
  if (!chunkTrim) return normCur + normChunk;

  // 1. Cumulative full snapshot (e.g. chunk starts with entire accumulated thinking)
  if (curTrim.length >= MIN_DEDUPE_LEN) {
    if (normChunk === normCur || curTrim === chunkTrim) {
      return normCur;
    }
    if (normChunk.startsWith(normCur)) {
      return normChunk;
    }
    if (chunkTrim.startsWith(curTrim)) {
      return normChunk.length >= normCur.length ? normChunk : normCur;
    }
  }

  // 2. Trailing full-block / summary replay
  if (chunkTrim.length >= MIN_DEDUPE_LEN && normCur.trimEnd().endsWith(chunkTrim)) {
    return normCur;
  }

  // 3. Cumulative update for the latest paragraph after a blank line
  const lastBreak = normCur.lastIndexOf('\n\n');
  if (lastBreak >= 0) {
    const tail = normCur.slice(lastBreak + 2).trim();
    if (tail.length >= MIN_DEDUPE_LEN && chunkTrim.startsWith(tail)) {
      return normCur.slice(0, lastBreak + 2) + normChunk.trimStart();
    }
  }

  // 4. Incremental append + exact-half collapse guard (catches delta-by-delta replay)
  return collapseRepeatedHalves(normCur + normChunk);
}

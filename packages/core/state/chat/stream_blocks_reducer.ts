/**
 * Pure L1 Chat stream timeline block reducer (BF-829, 0 DOM / 0 Svelte).
 * Coalesces contiguous `text` blocks across incrementing `block_seq` while preserving
 * interleaved `thinking`/`tool` blocks, out-of-order seq sorting, and replay dedup.
 */
export interface CoreStreamTimelineBlock {
  seq: number;
  endSeq?: number;
  kind: 'thinking' | 'tool' | 'text';
  text?: string;
  tool_id?: string;
  name?: string;
  status?: 'running' | 'done' | 'error';
  summary?: string;
  ms?: number;
}
export interface CoreStreamToolStep { id: string; name: string; status: 'running' | 'done' | 'error'; summary: string; }
export interface AppendBlockEventInput {
  kind: 'thinking' | 'tool' | 'text';
  chunk?: string;
  blockSeq?: number;
  tool?: CoreStreamToolStep;
  ms?: number;
  dedupReplay?: boolean;
}
export interface StreamBlockMergeHooks {
  mergeThinking?: (current: string, chunk: string) => string;
  mergeTool?: (prev: { id?: string; name?: string; status?: string; summary?: string } | undefined, incoming: CoreStreamToolStep) => CoreStreamToolStep;
}

const blockEndSeq = (b: CoreStreamTimelineBlock): number =>
  b.endSeq !== undefined && Number.isFinite(b.endSeq) && b.endSeq >= b.seq ? b.endSeq : b.seq;

const computeLastBlockSeq = (blocks: readonly CoreStreamTimelineBlock[]): number =>
  blocks.reduce((acc, b) => Math.max(acc, blockEndSeq(b)), 0);

function defaultMergeThinking(cur: string, chunk: string): string {
  if (!chunk) return cur;
  if (!cur) return chunk;
  if (chunk === cur || (chunk.length >= 12 && cur.endsWith(chunk))) return cur;
  if (cur.length >= 12 && chunk.startsWith(cur)) return chunk;
  return `${cur}${chunk}`;
}

function defaultMergeTool(
  prev: { id?: string; name?: string; status?: string; summary?: string } | undefined,
  inc: CoreStreamToolStep,
): CoreStreamToolStep {
  return { id: inc.id || prev?.id || 'tool', name: inc.name || prev?.name || 'tool', status: inc.status, summary: inc.summary || prev?.summary || '' };
}

function normalizeBlockStatus(raw: unknown): 'running' | 'done' | 'error' {
  const s = String(raw ?? 'done').trim().toLowerCase();
  return s === 'running' || s === 'in_progress' ? 'running' : s === 'error' || s === 'failed' ? 'error' : 'done';
}

function makeNewBlock(seq: number, ev: AppendBlockEventInput): CoreStreamTimelineBlock | null {
  if (ev.kind === 'tool' && ev.tool) {
    return { seq, kind: 'tool', tool_id: ev.tool.id, name: ev.tool.name, status: ev.tool.status, summary: ev.tool.summary };
  }
  if (!ev.chunk) return null;
  return { seq, kind: ev.kind, text: ev.chunk, ...(ev.kind === 'thinking' && ev.ms && ev.ms > 0 ? { ms: ev.ms } : {}) };
}

function mergePairInPlace(left: CoreStreamTimelineBlock, right: CoreStreamTimelineBlock, mergeThinking: (c: string, d: string) => string): void {
  left.text = left.kind === 'thinking' ? mergeThinking(left.text ?? '', right.text ?? '') : `${left.text ?? ''}${right.text ?? ''}`;
  left.endSeq = Math.max(blockEndSeq(left), blockEndSeq(right));
  if (right.kind === 'thinking' && right.ms && right.ms > 0) left.ms = right.ms;
}

export function coalesceContiguousTextBlocks(blocks: readonly CoreStreamTimelineBlock[]): CoreStreamTimelineBlock[] {
  if (blocks.length <= 1) return blocks.map((b) => ({ ...b }));
  const sorted = blocks.map((b) => ({ ...b })).sort((a, b) => a.seq - b.seq);
  const out: CoreStreamTimelineBlock[] = [];
  for (const blk of sorted) {
    const prev = out[out.length - 1];
    if (blk.kind === 'text' && prev && prev.kind === 'text') {
      const nextEnd = Math.max(blockEndSeq(prev), blockEndSeq(blk));
      prev.text = `${prev.text ?? ''}${blk.text ?? ''}`;
      if (nextEnd > prev.seq) prev.endSeq = nextEnd;
    } else {
      out.push(blk);
    }
  }
  return out;
}

export function normalizeTimelineBlocks(raw: unknown): CoreStreamTimelineBlock[] {
  let list: unknown[] | null = Array.isArray(raw) ? raw : null;
  if (!list && typeof raw === 'string' && raw.trim().startsWith('[')) {
    try { const parsed = JSON.parse(raw); if (Array.isArray(parsed)) list = parsed; } catch { list = null; }
  }
  if (!list || list.length === 0) return [];
  const out: CoreStreamTimelineBlock[] = [];
  for (let i = 0; i < list.length; i += 1) {
    const item = list[i];
    if (!item || typeof item !== 'object') continue;
    const rec = item as Record<string, unknown>;
    const rk = String(rec.kind ?? '').trim().toLowerCase();
    const kind: CoreStreamTimelineBlock['kind'] | null =
      rk === 'thinking' || rk === 'thought' ? 'thinking' : rk === 'tool' || rk === 'tool_step' ? 'tool' : rk === 'text' || rk === 'delta' ? 'text' : null;
    if (!kind) continue;
    const rawSeq = Number(rec.seq ?? rec.block_seq ?? i);
    const seq = Number.isFinite(rawSeq) && rawSeq >= 0 ? rawSeq : i;
    const rawEnd = Number(rec.endSeq ?? rec.end_seq ?? seq);
    const endSeq = Number.isFinite(rawEnd) && rawEnd > seq ? rawEnd : undefined;
    if (kind === 'tool') {
      const name = String(rec.name ?? rec.title ?? '').trim();
      const summary = String(rec.summary ?? rec.detail ?? rec.title ?? '').trim();
      if (!name && !summary) continue;
      out.push({ seq, kind: 'tool', tool_id: String(rec.tool_id ?? rec.id ?? rec.call_id ?? `tool_${seq}`).trim(), name: name || summary, status: normalizeBlockStatus(rec.status), summary });
    } else {
      const rawMs = Number(rec.ms ?? 0);
      out.push({ seq, ...(endSeq !== undefined ? { endSeq } : {}), kind, text: String(rec.text ?? rec.delta ?? ''), ...(kind === 'thinking' && Number.isFinite(rawMs) && rawMs > 0 ? { ms: rawMs } : {}) });
    }
  }
  return coalesceContiguousTextBlocks(out);
}

export function appendBlockEvent(
  prevBlocks: readonly CoreStreamTimelineBlock[] | undefined,
  ev: AppendBlockEventInput,
  hooks?: StreamBlockMergeHooks,
): { blocks: CoreStreamTimelineBlock[]; lastBlockSeq: number } {
  const blocks = prevBlocks ? prevBlocks.map((b) => ({ ...b })) : [];
  const mergeThinking = hooks?.mergeThinking ?? defaultMergeThinking;
  const mergeTool = hooks?.mergeTool ?? defaultMergeTool;
  const hasExplicitSeq = ev.blockSeq !== undefined && Number.isFinite(ev.blockSeq) && ev.blockSeq >= 0;
  const maxSeq = blocks.reduce((acc, b) => Math.max(acc, blockEndSeq(b)), -1);
  const nextSeq = maxSeq + 1;

  const mergeAt = (idx: number, seq?: number) => {
    const cur = blocks[idx]!;
    if (ev.kind === 'thinking') {
      const nextEnd = seq !== undefined ? Math.max(blockEndSeq(cur), seq) : blockEndSeq(cur);
      blocks[idx] = { ...cur, ...(nextEnd > cur.seq ? { endSeq: nextEnd } : {}), text: ev.chunk ? mergeThinking(cur.text ?? '', ev.chunk) : (cur.text ?? ''), ...(ev.ms && ev.ms > 0 ? { ms: ev.ms } : {}) };
    } else if (ev.kind === 'text') {
      const chunk = ev.chunk ?? '';
      const curText = cur.text ?? '';
      const curEnd = blockEndSeq(cur);
      const skip = Boolean(chunk) && ((seq !== undefined && seq < curEnd && curText.includes(chunk)) || (ev.dedupReplay === true && (curText === chunk || curText.endsWith(chunk))));
      if (!skip) {
        const nextEnd = seq !== undefined ? Math.max(curEnd, seq) : curEnd;
        blocks[idx] = { ...cur, ...(nextEnd > cur.seq ? { endSeq: nextEnd } : {}), text: `${curText}${chunk}` };
      }
    } else if (ev.kind === 'tool' && ev.tool) {
      const m = mergeTool({ id: cur.tool_id ?? ev.tool.id, name: cur.name ?? '', status: cur.status ?? 'running', summary: cur.summary }, ev.tool);
      blocks[idx] = { ...cur, tool_id: m.id, name: m.name || cur.name, status: m.status, ...(m.summary ? { summary: m.summary } : { summary: undefined }) };
    }
    return { blocks, lastBlockSeq: computeLastBlockSeq(blocks) };
  };

  if (ev.kind === 'tool' && ev.tool) {
    const byToolId = blocks.findIndex((b) => b.kind === 'tool' && b.tool_id === ev.tool!.id);
    if (byToolId >= 0) return mergeAt(byToolId, hasExplicitSeq ? ev.blockSeq : undefined);
  }
  if (hasExplicitSeq) {
    const target = ev.blockSeq!;
    const coverIdx = blocks.findIndex((b) => b.seq <= target && target <= blockEndSeq(b));
    if (coverIdx >= 0 && blocks[coverIdx]!.kind === ev.kind) return mergeAt(coverIdx, target);
    const created = makeNewBlock(coverIdx >= 0 ? nextSeq : target, ev);
    if (!created) return { blocks, lastBlockSeq: Math.max(0, maxSeq) };
    blocks.push(created);
    blocks.sort((a, b) => a.seq - b.seq);
    if (ev.kind !== 'tool') {
      let idx = blocks.findIndex((b) => b.seq === created.seq && b.kind === ev.kind);
      if (idx > 0 && blocks[idx - 1]!.kind === ev.kind && blockEndSeq(blocks[idx - 1]!) + 1 === blocks[idx]!.seq) {
        mergePairInPlace(blocks[idx - 1]!, blocks[idx]!, mergeThinking);
        blocks.splice(idx, 1);
        idx -= 1;
      }
      if (idx >= 0 && idx + 1 < blocks.length && blocks[idx + 1]!.kind === ev.kind && blockEndSeq(blocks[idx]!) + 1 === blocks[idx + 1]!.seq) {
        mergePairInPlace(blocks[idx]!, blocks[idx + 1]!, mergeThinking);
        blocks.splice(idx + 1, 1);
      }
    }
    return { blocks, lastBlockSeq: computeLastBlockSeq(blocks) };
  }

  const tail = blocks[blocks.length - 1];
  if (ev.kind !== 'tool' && tail && tail.kind === ev.kind) return mergeAt(blocks.length - 1);
  const created = makeNewBlock(nextSeq, ev);
  if (!created) return { blocks, lastBlockSeq: Math.max(0, maxSeq) };
  blocks.push(created);
  return { blocks, lastBlockSeq: nextSeq };
}

export function deriveFieldsFromBlocks(
  blocks: readonly CoreStreamTimelineBlock[],
  hooks?: Pick<StreamBlockMergeHooks, 'mergeThinking'>,
): { text: string; thinking: string; tools: CoreStreamToolStep[]; lastBlockSeq: number } {
  const mergeThinking = hooks?.mergeThinking ?? defaultMergeThinking;
  let text = '';
  let thinking = '';
  const tools: CoreStreamToolStep[] = [];
  let lastBlockSeq = 0;
  for (const b of blocks) {
    lastBlockSeq = Math.max(lastBlockSeq, blockEndSeq(b));
    if (b.kind === 'text' && b.text) text += b.text;
    else if (b.kind === 'thinking' && b.text) thinking = thinking ? mergeThinking(thinking, b.text) : b.text;
    else if (b.kind === 'tool') {
      const step: CoreStreamToolStep = { id: b.tool_id || `tool_${b.seq}`, name: b.name || b.summary || 'tool', status: b.status ?? 'done', summary: b.summary ?? '' };
      const idx = tools.findIndex((t) => t.id === step.id);
      if (idx >= 0) tools[idx] = step;
      else tools.push(step);
    }
  }
  return { text, thinking, tools, lastBlockSeq };
}

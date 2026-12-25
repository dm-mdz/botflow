import { mergeThinkingChunk } from '../lib/thinking-dedupe';
import { mergeToolStepUpdate } from '../lib/tool-step-title';
import type {
  StreamTimelineBlock,
  StreamToolStep,
} from './stream_types';

export type { StreamTimelineBlock };

export interface AppendBlockInput {
  kind: 'thinking' | 'tool' | 'text';
  chunk?: string;
  blockSeq?: number;
  tool?: StreamToolStep;
  ms?: number;
}

function normalizeBlockStatus(raw: unknown): 'running' | 'done' | 'error' {
  const s = String(raw ?? 'done').trim().toLowerCase();
  if (s === 'running' || s === 'in_progress') return 'running';
  if (s === 'error' || s === 'failed') return 'error';
  return 'done';
}

export function normalizeTimelineBlocks(raw: unknown): StreamTimelineBlock[] {
  let list: unknown[] | null = null;
  if (Array.isArray(raw)) {
    list = raw;
  } else if (typeof raw === 'string' && raw.trim().startsWith('[')) {
    try {
      const parsed = JSON.parse(raw);
      if (Array.isArray(parsed)) list = parsed;
    } catch {
      list = null;
    }
  }
  if (!list || list.length === 0) return [];

  const out: StreamTimelineBlock[] = [];
  for (let i = 0; i < list.length; i += 1) {
    const item = list[i];
    if (!item || typeof item !== 'object') continue;
    const rec = item as Record<string, unknown>;
    const rawKind = String(rec.kind ?? '').trim().toLowerCase();
    const kind: StreamTimelineBlock['kind'] | null =
      rawKind === 'thinking' || rawKind === 'thought'
        ? 'thinking'
        : rawKind === 'tool' || rawKind === 'tool_step'
          ? 'tool'
          : rawKind === 'text' || rawKind === 'delta'
            ? 'text'
            : null;
    if (!kind) continue;

    const rawSeq = Number(rec.seq ?? rec.block_seq ?? i);
    const seq = Number.isFinite(rawSeq) && rawSeq >= 0 ? rawSeq : i;
    if (kind === 'tool') {
      const toolId = String(rec.tool_id ?? rec.id ?? rec.call_id ?? `tool_${seq}`).trim();
      const name = String(rec.name ?? rec.title ?? '').trim();
      const summary = String(rec.summary ?? rec.detail ?? rec.title ?? '').trim();
      if (!name && !summary) continue;
      out.push({
        seq,
        kind: 'tool',
        tool_id: toolId,
        name: name || summary,
        status: normalizeBlockStatus(rec.status),
        summary,
      });
    } else {
      const text = String(rec.text ?? rec.delta ?? '');
      const rawMs = Number(rec.ms ?? 0);
      out.push({
        seq,
        kind,
        text,
        ...(kind === 'thinking' && Number.isFinite(rawMs) && rawMs > 0 ? { ms: rawMs } : {}),
      });
    }
  }

  out.sort((a, b) => a.seq - b.seq);
  return out;
}

export function appendBlockEvent(
  prevBlocks: readonly StreamTimelineBlock[] | undefined,
  ev: AppendBlockInput,
): { blocks: StreamTimelineBlock[]; lastBlockSeq: number } {
  const blocks = prevBlocks ? prevBlocks.map((b) => ({ ...b })) : [];
  const hasExplicitSeq =
    ev.blockSeq !== undefined && Number.isFinite(ev.blockSeq) && ev.blockSeq >= 0;
  const maxSeq = blocks.reduce((acc, b) => Math.max(acc, b.seq), -1);
  const nextSeq = maxSeq + 1;

  const mergeIntoIndex = (idx: number): { blocks: StreamTimelineBlock[]; lastBlockSeq: number } => {
    const cur = blocks[idx]!;
    if (ev.kind === 'thinking') {
      const chunk = ev.chunk ?? '';
      blocks[idx] = {
        ...cur,
        text: chunk ? mergeThinkingChunk(cur.text ?? '', chunk) : (cur.text ?? ''),
        ...(ev.ms && ev.ms > 0 ? { ms: ev.ms } : {}),
      };
    } else if (ev.kind === 'text') {
      blocks[idx] = { ...cur, text: `${cur.text ?? ''}${ev.chunk ?? ''}` };
    } else if (ev.kind === 'tool' && ev.tool) {
      const merged = mergeToolStepUpdate(
        {
          id: cur.tool_id ?? ev.tool.id,
          name: cur.name ?? '',
          status: cur.status ?? 'running',
          summary: cur.summary,
        },
        {
          id: ev.tool.id,
          name: ev.tool.name,
          status: ev.tool.status,
          summary: ev.tool.summary ?? '',
        },
      );
      blocks[idx] = {
        ...cur,
        tool_id: merged.id,
        name: merged.name || cur.name,
        status: merged.status,
        ...(merged.summary ? { summary: merged.summary } : { summary: undefined }),
      };
    }
    const last = blocks.reduce((acc, b) => Math.max(acc, b.seq), 0);
    return { blocks, lastBlockSeq: last };
  };

  if (ev.kind === 'tool' && ev.tool) {
    const byToolId = blocks.findIndex((b) => b.kind === 'tool' && b.tool_id === ev.tool!.id);
    if (byToolId >= 0) return mergeIntoIndex(byToolId);
  }

  if (hasExplicitSeq) {
    const seqIdx = blocks.findIndex((b) => b.seq === ev.blockSeq);
    if (seqIdx >= 0 && blocks[seqIdx]!.kind === ev.kind) {
      return mergeIntoIndex(seqIdx);
    }
    const targetSeq = seqIdx >= 0 ? nextSeq : ev.blockSeq!;
    if (ev.kind === 'tool' && ev.tool) {
      blocks.push({
        seq: targetSeq,
        kind: 'tool',
        tool_id: ev.tool.id,
        name: ev.tool.name,
        status: ev.tool.status,
        summary: ev.tool.summary,
      });
    } else {
      const chunk = ev.chunk ?? '';
      if (!chunk) return { blocks, lastBlockSeq: Math.max(0, maxSeq) };
      blocks.push({
        seq: targetSeq,
        kind: ev.kind,
        text: chunk,
        ...(ev.kind === 'thinking' && ev.ms && ev.ms > 0 ? { ms: ev.ms } : {}),
      });
    }
    blocks.sort((a, b) => a.seq - b.seq);
    const last = blocks.reduce((acc, b) => Math.max(acc, b.seq), 0);
    return { blocks, lastBlockSeq: last };
  }

  const tail = blocks[blocks.length - 1];
  if (ev.kind !== 'tool' && tail && tail.kind === ev.kind) {
    return mergeIntoIndex(blocks.length - 1);
  }
  if (ev.kind === 'tool' && ev.tool) {
    blocks.push({
      seq: nextSeq,
      kind: 'tool',
      tool_id: ev.tool.id,
      name: ev.tool.name,
      status: ev.tool.status,
      summary: ev.tool.summary,
    });
  } else {
    const chunk = ev.chunk ?? '';
    if (!chunk) return { blocks, lastBlockSeq: Math.max(0, maxSeq) };
    blocks.push({
      seq: nextSeq,
      kind: ev.kind,
      text: chunk,
      ...(ev.kind === 'thinking' && ev.ms && ev.ms > 0 ? { ms: ev.ms } : {}),
    });
  }
  return { blocks, lastBlockSeq: nextSeq };
}

export function deriveFieldsFromBlocks(blocks: readonly StreamTimelineBlock[]): {
  text: string;
  thinking: string;
  tools: StreamToolStep[];
  lastBlockSeq: number;
} {
  let text = '';
  let thinking = '';
  const tools: StreamToolStep[] = [];
  let lastBlockSeq = 0;

  for (const b of blocks) {
    if (b.seq > lastBlockSeq) lastBlockSeq = b.seq;
    if (b.kind === 'text' && b.text) {
      text += b.text;
    } else if (b.kind === 'thinking' && b.text) {
      thinking = thinking ? mergeThinkingChunk(thinking, b.text) : b.text;
    } else if (b.kind === 'tool') {
      const step: StreamToolStep = {
        id: b.tool_id || `tool_${b.seq}`,
        name: b.name || b.summary || 'tool',
        status: b.status ?? 'done',
        summary: b.summary ?? '',
      };
      const idx = tools.findIndex((t) => t.id === step.id);
      if (idx >= 0) tools[idx] = step;
      else tools.push(step);
    }
  }
  return { text, thinking, tools, lastBlockSeq };
}

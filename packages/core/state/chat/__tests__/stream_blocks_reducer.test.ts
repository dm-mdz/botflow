import { describe, expect, it } from 'vitest';
import {
  appendBlockEvent,
  coalesceContiguousTextBlocks,
  deriveFieldsFromBlocks,
  normalizeTimelineBlocks,
  type CoreStreamTimelineBlock,
} from '../stream_blocks_reducer';

describe('BF-829 pure core stream_blocks_reducer', () => {
  it('merges consecutive text chunks with incrementing block_seq into a single contiguous text block', () => {
    let blocks: CoreStreamTimelineBlock[] = [];
    let lastSeq = 0;
    const parts = ['Hello ', '**world', '**!\n```ts\nconst x = 1;\n```'];
    parts.forEach((chunk, i) => {
      const res = appendBlockEvent(blocks, { kind: 'text', chunk, blockSeq: i + 1 });
      blocks = res.blocks;
      lastSeq = res.lastBlockSeq;
    });

    expect(blocks).toHaveLength(1);
    expect(blocks[0]).toMatchObject({
      seq: 1,
      endSeq: 3,
      kind: 'text',
      text: 'Hello **world**!\n```ts\nconst x = 1;\n```',
    });
    expect(lastSeq).toBe(3);

    const derived = deriveFieldsFromBlocks(blocks);
    expect(derived.text).toBe('Hello **world**!\n```ts\nconst x = 1;\n```');
    expect(derived.lastBlockSeq).toBe(3);
  });

  it('preserves interleaved thinking and tool blocks without merging across boundaries', () => {
    let blocks: CoreStreamTimelineBlock[] = [];
    blocks = appendBlockEvent(blocks, { kind: 'thinking', chunk: 'Analyze ', blockSeq: 1 }).blocks;
    blocks = appendBlockEvent(blocks, { kind: 'thinking', chunk: 'plan', blockSeq: 2 }).blocks;
    blocks = appendBlockEvent(blocks, {
      kind: 'tool',
      blockSeq: 3,
      tool: { id: 'call_1', name: 'read_file', status: 'running', summary: 'a.ts' },
    }).blocks;
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: 'Part 1 ', blockSeq: 4 }).blocks;
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: 'cont.', blockSeq: 5 }).blocks;
    blocks = appendBlockEvent(blocks, {
      kind: 'tool',
      blockSeq: 6,
      tool: { id: 'call_2', name: 'run_command', status: 'done', summary: 'test' },
    }).blocks;
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: 'Final answer', blockSeq: 7 }).blocks;

    expect(blocks.map((b) => b.kind)).toEqual(['thinking', 'tool', 'text', 'tool', 'text']);
    expect(blocks[0]?.text).toBe('Analyze plan');
    expect(blocks[2]).toMatchObject({ seq: 4, endSeq: 5, text: 'Part 1 cont.' });
    expect(blocks[4]).toMatchObject({ seq: 7, text: 'Final answer' });
  });

  it('orders out-of-order text chunks by seq before merging (seq=3 then seq=2 -> correct order)', () => {
    let blocks: CoreStreamTimelineBlock[] = [];
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: 'world', blockSeq: 3 }).blocks;
    const res = appendBlockEvent(blocks, { kind: 'text', chunk: 'Hello ', blockSeq: 2 });

    expect(res.blocks).toHaveLength(1);
    expect(res.blocks[0]).toMatchObject({ seq: 2, endSeq: 3, text: 'Hello world' });
    expect(res.lastBlockSeq).toBe(3);
  });

  it('keeps gap-separated text blocks split while intervening tool arrives out-of-order', () => {
    let blocks: CoreStreamTimelineBlock[] = [];
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: 'Before tool', blockSeq: 1 }).blocks;
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: 'After tool', blockSeq: 3 }).blocks;
    expect(blocks).toHaveLength(2);

    blocks = appendBlockEvent(blocks, {
      kind: 'tool',
      blockSeq: 2,
      tool: { id: 'call_mid', name: 'grep', status: 'done', summary: 'hits' },
    }).blocks;
    expect(blocks.map((b) => b.kind)).toEqual(['text', 'tool', 'text']);
    expect(blocks.map((b) => b.seq)).toEqual([1, 2, 3]);
  });

  it('supports same-seq incremental deltas while deduplicating interior and explicit replays', () => {
    let blocks: CoreStreamTimelineBlock[] = [];
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: '前半段', blockSeq: 1 }).blocks;
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: '后半段', blockSeq: 1 }).blocks;
    expect(blocks[0]?.text).toBe('前半段后半段');

    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: '尾段', blockSeq: 2 }).blocks;
    expect(blocks[0]).toMatchObject({ seq: 1, endSeq: 2, text: '前半段后半段尾段' });

    // Interior replay of already-covered seq=1 chunk must NOT double-append
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: '前半段', blockSeq: 1 }).blocks;
    expect(blocks[0]?.text).toBe('前半段后半段尾段');

    // Explicit dedupReplay at tail seq=2 must NOT double-append
    blocks = appendBlockEvent(blocks, { kind: 'text', chunk: '尾段', blockSeq: 2, dedupReplay: true }).blocks;
    expect(blocks[0]?.text).toBe('前半段后半段尾段');
  });

  it('coalesces fragmented text blocks in normalizeTimelineBlocks and coalesceContiguousTextBlocks', () => {
    const raw = JSON.stringify([
      { seq: 1, kind: 'text', text: 'A' },
      { seq: 2, kind: 'text', text: 'B' },
      { seq: 4, kind: 'text', text: 'C' },
      { seq: 5, kind: 'tool', tool_id: 't1', name: 'read_file', status: 'done', summary: 'x' },
      { seq: 6, kind: 'text', text: 'D' },
      { seq: 7, kind: 'text', text: 'E' },
    ]);
    const normalized = normalizeTimelineBlocks(raw);
    expect(normalized).toHaveLength(3);
    expect(normalized[0]).toMatchObject({ seq: 1, endSeq: 4, kind: 'text', text: 'ABC' });
    expect(normalized[1]?.kind).toBe('tool');
    expect(normalized[2]).toMatchObject({ seq: 6, endSeq: 7, kind: 'text', text: 'DE' });

    const manual = coalesceContiguousTextBlocks([
      { seq: 10, kind: 'text', text: 'world' },
      { seq: 9, kind: 'text', text: 'hello ' },
    ]);
    expect(manual).toHaveLength(1);
    expect(manual[0]).toMatchObject({ seq: 9, endSeq: 10, text: 'hello world' });
  });
});

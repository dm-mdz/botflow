import { afterEach, describe, expect, it } from 'vitest';
import { cleanup, render } from '@testing-library/svelte';
import type { StreamTimelineBlock } from '../bindings/stream_types';
import MessageTimelineBlocks from '../components/chat/MessageTimelineBlocks.svelte';
import { filterTimelineBlocksForPerspective } from '../components/chat';
import {
  resolveConfirmedExecutorDeviceId,
  resolveMobilePickDeliveryTarget,
} from '../shells/compact/compact_chat_perspective';

describe('BF-829: Contiguous text block coalescing & chat_only paragraph boundary (+ BF-826 executor truth table)', () => {
  afterEach(() => {
    cleanup();
  });

  it('coalesces 25 fragmented contiguous text blocks into 1 SafeMarkdown without breaking bold, table, or code fence', () => {
    const chunks = [
      'Release ', 'v3.', '1.0 ', 'is **bo', 'ld**.\n\n',
      '| ColA |', ' ColB |', ' ColC |\n',
      '| --- |', ' --- |', ' --- |\n',
      '| 1 |', ' 2 |', ' 3 |\n\n',
      '```ts\n', 'const ', 'ver ', '= ', '"3.1.0";\n', '```\n',
      'End ', 'of ', 'single ', 'markdown ', 'block.',
    ];
    expect(chunks).toHaveLength(25);
    const blocks: StreamTimelineBlock[] = chunks.map((text, idx) => ({
      seq: idx + 1,
      kind: 'text',
      text,
    }));

    const { container } = render(MessageTimelineBlocks, {
      props: { blocks, msgKey: 'm-829-1', status: 'done', streaming: false },
    });

    const mdRoots = container.querySelectorAll('.bf-markdown');
    expect(mdRoots).toHaveLength(1);
    expect(container.querySelector('strong')?.textContent).toBe('bold');
    expect(container.querySelector('table')).toBeTruthy();
    expect(container.querySelectorAll('table th')).toHaveLength(3);
    expect(container.querySelector('code')?.textContent).toContain('const ver = "3.1.0";');
    expect(mdRoots[0]?.textContent).toContain('v3.1.0');
  });

  it('separates text -> tool -> text into 2 SafeMarkdown containers around 1 TurnProcessPanel and ignores empty text/thinking', () => {
    const blocks: StreamTimelineBlock[] = [
      { seq: 1, kind: 'text', text: 'Part ' },
      { seq: 2, kind: 'thinking', text: '   ' },
      { seq: 3, kind: 'text', text: 'one.' },
      { seq: 4, kind: 'thinking', text: 'Inspecting files' },
      { seq: 5, kind: 'text', text: '' },
      { seq: 6, kind: 'tool', tool_id: 't1', name: 'read_file', status: 'done', summary: 'ok' },
      { seq: 7, kind: 'text', text: 'Part ' },
      { seq: 8, kind: 'text', text: 'two.' },
    ];

    const { container } = render(MessageTimelineBlocks, {
      props: { blocks, msgKey: 'm-829-2', status: 'done', streaming: false },
    });

    const mdRoots = container.querySelectorAll('.bf-markdown');
    expect(mdRoots).toHaveLength(2);
    expect(mdRoots[0]?.textContent?.trim()).toBe('Part one.');
    expect(mdRoots[1]?.textContent?.trim()).toBe('Part two.');
    expect(container.querySelectorAll('[data-testid="turn-process-toggle"]')).toHaveLength(1);
  });

  it('preserves \\n\\n separator in chat_only perspective when interleaved tool/thinking blocks are stripped', () => {
    const blocks: StreamTimelineBlock[] = [
      { seq: 1, kind: 'text', text: 'Checking status...' },
      { seq: 2, kind: 'tool', tool_id: 't2', name: 'shell', status: 'done' },
      { seq: 3, kind: 'text', text: 'All checks passed.' },
    ];
    const filtered = filterTimelineBlocksForPerspective(blocks, 'chat_only');
    expect(filtered).toHaveLength(2);
    expect(`${filtered[0]?.text ?? ''}${filtered[1]?.text ?? ''}`).toBe('Checking status...\n\nAll checks passed.');
  });

  it('BF-826 R3 4-row executor truth table: NEVER falls back empty execDeviceId to Primary A', () => {
    expect(resolveConfirmedExecutorDeviceId({ execDeviceId: ' dev-A ' })).toBe('dev-A');
    expect(resolveConfirmedExecutorDeviceId({ execDeviceId: '' })).toBe('');
    expect(resolveConfirmedExecutorDeviceId(undefined)).toBe('');

    // Row 1: confirmed A === A -> primary_http
    expect(resolveMobilePickDeliveryTarget('dev-A', 'dev-A')).toBe('primary_http');
    // Row 2: confirmed B !== A -> inline_base64
    expect(resolveMobilePickDeliveryTarget('dev-B', 'dev-A')).toBe('inline_base64');
    // Row 3: empty execDeviceId + known Primary A -> inline_base64 (0 POST to A!)
    expect(resolveMobilePickDeliveryTarget('', 'dev-A')).toBe('inline_base64');
    // Row 4: empty execDeviceId + unknown Primary -> inline_base64
    expect(resolveMobilePickDeliveryTarget('', '')).toBe('inline_base64');
  });
});

import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { DEFAULT_PREFS } from '../bindings/prefs_account_scope';
import { normalizeInitialProcessFoldMode } from '../bindings/prefs_init_helpers';
import { prefsStore } from '../bindings/prefs.svelte';
import type { StreamTimelineBlock } from '../bindings/stream_types';
import MessageTimelineBlocks from '../components/chat/MessageTimelineBlocks.svelte';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';
import { resetTestHarness } from './test_harness';

const initialFreshProcessFoldMode = prefsStore.processFoldMode;
const initialFreshFoldThinking = prefsStore.foldThinking;

describe('BF-828: Thinking & tool panels default-collapsed during & after streaming (manual click only)', () => {
  it('BF-873: fresh prefs default is processFoldMode=always_fold and foldThinking=true', () => {
    expect(initialFreshProcessFoldMode).toBe('always_fold');
    expect(initialFreshFoldThinking).toBe(true);
    expect(DEFAULT_PREFS.foldThinking).toBe(true);
    expect(normalizeInitialProcessFoldMode(undefined)).toBe('always_fold');
  });

  beforeEach(() => {
    resetTestHarness();
    prefsStore.setProcessFoldMode('auto');
  });

  afterEach(() => {
    cleanup();
  });

  it('keeps TurnProcessPanel collapsed during 0-text, thinking-only, and tool-running streaming phases, and persists manual expansion across chunks & done', async () => {
    const view = render(TurnProcessPanel, {
      props: {
        status: 'streaming',
        phase: 'thinking',
        phaseLabel: '思考中',
        reasoning: 'Step 1 analyzing',
        toolSteps: [{ id: 't1', title: 'read_file a.ts', status: 'running' }],
        keepExpandedWhileStreaming: true,
      },
    });
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('turn-tool-steps')).toBeNull();

    // User manually clicks to expand
    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');
    expect(screen.getByTestId('turn-tool-steps')).toBeTruthy();

    // Subsequent streaming chunks and completion MUST keep manual expansion intact
    await view.rerender({
      status: 'streaming',
      reasoning: 'Step 1 analyzing\nStep 2 editing',
      toolSteps: [
        { id: 't1', title: 'read_file a.ts', status: 'completed' },
        { id: 't2', title: 'edit_file a.ts', status: 'running' },
      ],
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');

    await view.rerender({
      status: 'done',
      reasoning: 'Step 1 analyzing\nStep 2 editing',
      toolSteps: [
        { id: 't1', title: 'read_file a.ts', status: 'completed' },
        { id: 't2', title: 'edit_file a.ts', status: 'completed' },
      ],
      elapsedMs: 1800,
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');

    // Second manual click collapses back to false
    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('turn-tool-steps')).toBeNull();
  });

  it('keeps MessageTimelineBlocks collapsed during streaming and still honors explicit prefsStore.processFoldMode=always_expand', async () => {
    const blocks: StreamTimelineBlock[] = [
      { seq: 1, kind: 'thinking', text: 'Checking build' },
      { seq: 2, kind: 'tool', tool_id: 'cmd1', name: 'shell', status: 'running', summary: 'vitest' },
    ];
    render(MessageTimelineBlocks, {
      props: { blocks, msgKey: 'm-828-1', status: 'streaming', streaming: true },
    });

    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('turn-tool-steps')).toBeNull();

    prefsStore.setProcessFoldMode('always_expand');
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');
    expect(screen.getByTestId('turn-tool-steps')).toBeTruthy();
  });
});

import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { prefsStore } from '../stores/prefs.svelte';
import { formatPermModeDescription, formatPermModeLabel } from '../lib/model-display';
import { dedupeThinkingText, mergeThinkingChunk } from '../lib/thinking-dedupe';
import { chatStore } from '../stores/chat.svelte';
import { normalizeChatMessage } from '../stores/chat_normalizers';
import { upsertOrderedMessage } from '../stores/chat_ordered_pipe';
import { streamStore } from '../stores/stream.svelte';
import MessageBubble from '../view/chat/MessageBubble.svelte';
import { buildConvTimeline } from '../view/chat/chat-timeline-merge';

afterEach(() => {
  prefsStore.setLang('zh-CN');
  streamStore.clearConv(985);
  chatStore.messagesByConv = {};
});

describe('BF-387: permission mode short label 全自动', () => {
  it('maps turbo / full-auto / bypassPermissions / yolo / legacy 全自动执行 to 全自动 and Full Auto', () => {
    prefsStore.setLang('zh-CN');
    expect(formatPermModeLabel('Turbo', 'turbo')).toBe('全自动');
    expect(formatPermModeLabel('full-auto', 'full-auto')).toBe('全自动');
    expect(formatPermModeLabel('bypassPermissions', 'bypassPermissions')).toBe('全自动');
    expect(formatPermModeLabel('yolo', 'yolo')).toBe('全自动');
    expect(formatPermModeLabel('全自动执行', 'turbo')).toBe('全自动');
    expect(
      formatPermModeDescription(
        '透传 --dangerously-skip-permissions 启动全自动模式（独立进程槽，严禁回退为 auto）',
        'turbo',
      ),
    ).toBe('全自动执行文件修改与命令，无需逐次确认（仅限受信项目）');

    prefsStore.setLang('en-US');
    expect(formatPermModeLabel('Turbo', 'turbo')).toBe('Full Auto');
    expect(formatPermModeLabel('全自动执行', 'turbo')).toBe('Full Auto');
  });
});

describe('BF-385: desktop thinking history rendering & chunk deduplication', () => {
  it('normalizes synced/historical thinking_text + thinking_ms and renders collapsible 用时 Xs panel', async () => {
    const rawSynced = {
      id: 701,
      conv_id: 985,
      conv_seq: 2,
      sender_type: 'bot',
      sender_name: 'Codex',
      body_text: 'Final answer after reasoning.',
      thinking_text: 'Checking cluster sync payload fields carefully.',
      thinking_ms: 4600,
      created_ms: 1700000001000,
    };
    const msg = normalizeChatMessage(rawSynced, 985);
    expect(msg.thinking).toBe('Checking cluster sync payload fields carefully.');
    expect(msg.thinkingMs).toBe(4600);

    // Partial update without thinking fields preserves existing thinking & thinkingMs
    const partial = normalizeChatMessage({ id: 701, conv_id: 985, conv_seq: 2, body_text: 'Final answer after reasoning.' }, 985);
    const { list } = upsertOrderedMessage([msg], partial);
    expect(list[0]?.thinking).toBe('Checking cluster sync payload fields carefully.');
    expect(list[0]?.thinkingMs).toBe(4600);

    // Also supports camelCase thinking + thinkingMs
    const camel = normalizeChatMessage({
      id: 702,
      convId: 985,
      convSeq: 3,
      senderRole: 'assistant',
      content: 'Done.',
      thinking: 'Inspecting camelCase fields.',
      thinkingMs: 7200,
    });
    expect(camel.thinking).toBe('Inspecting camelCase fields.');
    expect(camel.thinkingMs).toBe(7200);

    // Renders collapsed "用时 4s" button for historical/synced message (no active stream) and expands on click
    const timeline = buildConvTimeline(list, null);
    expect(timeline).toHaveLength(1);
    expect(timeline[0]?.elapsedMs).toBe(4600);

    const view = render(MessageBubble, { msg: timeline[0]! });
    const toggle = screen.getByTestId('turn-process-toggle');
    expect(toggle.textContent?.trim()).toBe('用时 4s');
    expect(toggle.getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('turn-thought-plain')).toBeNull();

    await fireEvent.click(toggle);
    expect(toggle.getAttribute('aria-expanded')).toBe('true');
    expect(screen.getByTestId('turn-thought-plain').textContent?.trim()).toBe(
      'Checking cluster sync payload fields carefully.',
    );
    view.unmount();
  });

  it('deduplicates cumulative snapshots, exact replays, delta replays, and pre-duplicated persisted thinking', () => {
    // 1. Cumulative snapshot replacement
    let acc = '';
    acc = mergeThinkingChunk(acc, 'The user is asking to verify');
    acc = mergeThinkingChunk(acc, 'The user is asking to verify the macOS Dock restore.');
    expect(acc).toBe('The user is asking to verify the macOS Dock restore.');

    // 2. Exact full-block replay at completion (streamStore integration)
    streamStore.clearConv(985);
    streamStore.ingestStreamDelta({
      conv_id: 985,
      turn_id: 11,
      bot_id: 2,
      kind: 'thinking',
      delta: 'I will check the window ',
    });
    streamStore.ingestStreamDelta({
      conv_id: 985,
      turn_id: 11,
      bot_id: 2,
      kind: 'thinking',
      delta: 'activation flow on macOS.',
    });
    streamStore.ingestStreamDelta({
      conv_id: 985,
      turn_id: 11,
      bot_id: 2,
      kind: 'thinking',
      delta: 'I will check the window activation flow on macOS.',
    });
    expect(chatStore.getStreamingMessage(985, undefined, 11)?.thinking).toBe('I will check the window activation flow on macOS.');

    // 3. Delta-by-delta full replay collapses back to single copy
    let replayed = '';
    for (const part of [
      'Checking the ',
      'sync payload ',
      'integrity now.',
      'Checking the ',
      'sync payload ',
      'integrity now.',
    ]) {
      replayed = mergeThinkingChunk(replayed, part);
    }
    expect(replayed).toBe('Checking the sync payload integrity now.');

    // 4. Pre-duplicated persisted string (direct concatenation or newline-separated)
    const dupDirect = 'Analyzing the user request in detail.Analyzing the user request in detail.';
    expect(dedupeThinkingText(dupDirect)).toBe('Analyzing the user request in detail.');
    const dupSplit = 'Analyzing the user request in detail.\n\nAnalyzing the user request in detail.';
    expect(dedupeThinkingText(dupSplit)).toBe('Analyzing the user request in detail.');

    // 5. Normal short incremental tokens are never dropped
    let normal = '';
    for (const tok of ['Step ', '1: ', 'ok', ' ok', ' done.']) {
      normal = mergeThinkingChunk(normal, tok);
    }
    expect(normal).toBe('Step 1: ok ok done.');
  });
});

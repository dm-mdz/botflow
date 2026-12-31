import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { formatPermModeDescription, formatPermModeLabel } from '../lib/model_display';
import { chatStore } from '../bindings/chat.svelte';
import { normalizeChatMessage } from '../bindings/chat_normalizers';
import { upsertOrderedMessage } from '../bindings/chat_stream_merge';
import { streamStore } from '../bindings/stream.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import { buildConvTimeline } from '../components/chat/chat_timeline_merge';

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

  it('follows BF-869 server-deduped turn_delta (seq guard) + authoritative turn_snapshot overwrite contract', () => {
    // 1. Server-deduped incremental turn_delta with monotonic seq appends cleanly,
    //    and duplicate seq replay for the same turn_uid is dropped (zero duplication).
    streamStore.clearConv(985);
    streamStore.ingestStreamDelta({
      event: 'turn_delta',
      conv_id: 985,
      turn_id: 11,
      turn_uid: 'tu-985-11',
      bot_id: 2,
      seq: 1,
      delta_kind: 'thinking',
      text: 'I will check the window ',
    });
    streamStore.ingestStreamDelta({
      event: 'turn_delta',
      conv_id: 985,
      turn_id: 11,
      turn_uid: 'tu-985-11',
      bot_id: 2,
      seq: 2,
      delta_kind: 'thinking',
      text: 'activation flow on macOS.',
    });
    streamStore.ingestStreamDelta({
      event: 'turn_delta',
      conv_id: 985,
      turn_id: 11,
      turn_uid: 'tu-985-11',
      bot_id: 2,
      seq: 2,
      delta_kind: 'thinking',
      text: 'activation flow on macOS.',
    });
    expect(chatStore.getStreamingMessage(985, undefined, 11)?.thinking).toBe(
      'I will check the window activation flow on macOS.',
    );

    // 2. Authoritative turn_snapshot (resume/reconcile) overwrites thinking cleanly to single copy (no concatenation)
    const snapshotThinking = 'I will check the window activation flow on macOS and verify Dock restore.';
    streamStore.ingestStreamDelta({
      event: 'turn_snapshot',
      reason: 'resume',
      conv_id: 985,
      turn_id: 11,
      turn_uid: 'tu-985-11',
      bot_id: 2,
      phase: 'thinking',
      thinking_text: snapshotThinking,
      blocks: [{ block_idx: 0, kind: 'thinking', text: snapshotThinking }],
    });
    expect(chatStore.getStreamingMessage(985, undefined, 11)?.thinking).toBe(snapshotThinking);

    // 3. Normal short incremental tokens are never dropped on a fresh turn
    streamStore.clearConv(985);
    chatStore.messagesByConv = {};
    const tokens = ['Step ', '1: ', 'ok', ' ok', ' done.'];
    tokens.forEach((tok, idx) => {
      streamStore.ingestStreamDelta({
        event: 'turn_delta',
        conv_id: 985,
        turn_id: 12,
        turn_uid: 'tu-985-12',
        bot_id: 2,
        seq: idx + 1,
        delta_kind: 'thinking',
        text: tok,
      });
    });
    expect(chatStore.getStreamingMessage(985, undefined, 12)?.thinking).toBe('Step 1: ok ok done.');

    // 4. Persisted/synced historical thinking_text is accepted verbatim from backend
    const synced = normalizeChatMessage({
      id: 703,
      conv_id: 985,
      conv_seq: 4,
      sender_type: 'bot',
      body_text: 'Done',
      thinking_text: 'Analyzing the user request in detail.',
    }, 985);
    expect(synced.thinking).toBe('Analyzing the user request in detail.');
  });
});

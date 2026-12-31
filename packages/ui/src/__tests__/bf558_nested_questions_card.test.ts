import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { InteractionRequest } from '../lib/interaction_registry';
import { normalizeTodoItem } from '../bindings/todos.svelte';
import StructuredQuestionCard from '../components/chat/cards/StructuredQuestionCard.svelte';

describe('W4-S2 P2-2 (BF-558): StructuredQuestionCard nested questions payload_json tolerance', () => {
  afterEach(() => {
    cleanup();
  });

  it('extracts first question text, subtitle & options from nested payload_json.questions without leaking raw JSON', async () => {
    const rawNested = JSON.stringify({
      questions: [
        {
          question: '请选择本轮发布策略',
          description: '确认后将自动进入打包流水线',
          multi_select: false,
          options: [
            { id: 'canary', label: '灰度发布', description: '先推 10% 节点', recommended: true },
            { id: 'full', label: '全量发布', description: '立即覆盖全部节点' },
          ],
        },
      ],
    });

    const todo = normalizeTodoItem({
      todo_id: 'sq-nested-1',
      proj_id: 1,
      conv_id: 42,
      bot_id: 7,
      kind: 'elicitation',
      title: '待处理请求',
      detail_json: rawNested,
    })!;

    const onReceipt = vi.fn(async () => undefined);
    const req: InteractionRequest = {
      id: String(todo.id),
      source: 'todo',
      kind: 'elicitation',
      rawKind: 'elicitation',
      projId: 1,
      convId: 42,
      title: todo.title,
      detail: rawNested,
      createdAtMs: Date.now(),
      todo,
    };

    const view = render(StructuredQuestionCard, { request: req, onReceipt });
    const card = screen.getByTestId('approval-card-sq-nested-1');

    expect(card.textContent).toContain('请选择本轮发布策略');
    expect(card.textContent).toContain('确认后将自动进入打包流水线');
    expect(card.textContent).not.toContain('"questions"');
    expect(card.textContent).not.toContain('{"');
    expect(screen.getByTestId('structured-opt-canary')).toBeTruthy();
    expect(screen.getByTestId('structured-opt-full')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('structured-opt-canary'));
    await fireEvent.click(screen.getByTestId('structured-submit-btn'));
    await waitFor(() => {
      expect(onReceipt).toHaveBeenCalledTimes(1);
    });
    const firstArg = onReceipt.mock.calls[0] as unknown as [{ answerJson?: string }];
    expect(JSON.parse(firstArg[0].answerJson ?? '{}')).toMatchObject({
      selected_ids: ['canary'],
      action: 'submit',
    });
    view.unmount();
  });

  it('handles double-encoded payload_json string with custom title and suppresses raw JSON detail', () => {
    const inner = JSON.stringify({
      questions: [
        {
          question: '是否保留旧兼容接口？',
          multi_select: true,
          options: ['保留 1 个版本', '立即移除'],
        },
      ],
    });
    const req: InteractionRequest = {
      id: 'sq-nested-2',
      source: 'todo',
      kind: 'elicitation',
      rawKind: 'elicitation',
      projId: 1,
      convId: 42,
      title: '架构评审确认',
      detail: inner,
      createdAtMs: Date.now(),
      todo: {
        id: 'sq-nested-2',
        projId: 1,
        convId: 42,
        botId: 7,
        kind: 'question',
        rawKind: 'elicitation',
        title: '架构评审确认',
        detail: inner,
        payloadJson: { payload_json: inner },
        createdAtMs: Date.now(),
      },
    };

    const view = render(StructuredQuestionCard, { request: req, onReceipt: async () => undefined });
    const card = screen.getByTestId('approval-card-sq-nested-2');
    expect(card.textContent).toContain('架构评审确认');
    expect(card.textContent).toContain('是否保留旧兼容接口？');
    expect(card.textContent).not.toContain('"questions"');
    expect(card.textContent).not.toContain('{"');
    expect(screen.getByTestId('structured-mode-badge').textContent?.trim()).toBe('多选');
    expect(screen.getByTestId('structured-opt-保留 1 个版本')).toBeTruthy();
    expect(screen.getByTestId('structured-opt-立即移除')).toBeTruthy();
    view.unmount();
  });
});

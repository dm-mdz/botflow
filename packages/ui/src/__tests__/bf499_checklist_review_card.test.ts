import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { InteractionRegistry, type InteractionRequest } from '../lib/interaction_registry';
import { prefsStore } from '../bindings/prefs.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { normalizeTodoItem, todosStore } from '../bindings/todos.svelte';
import InteractionHost from '../components/chat/InteractionHost.svelte';
import ReviewChecklistCard from '../components/chat/cards/ReviewChecklistCard.svelte';
import { resetChecklistStateCaches } from '../components/chat/cards/review_checklist_model';
import { ensureBuiltinInteractions } from '../components/chat/register_builtin_interactions';
import { mockRpcTransport } from './test_harness';

const CJK_RE = /[\u4e00-\u9fff]/;
const EMOJI_RE = /[\u{1F300}-\u{1FAFF}\u{2600}-\u{27BF}]/u;

function buildChecklistTodo(id: string, payloadObj: Record<string, unknown>) {
  return normalizeTodoItem({
    todo_id: id,
    proj_id: 1,
    conv_id: 501,
    bot_id: 10,
    bot_name: '架构师',
    kind: 'review_checklist',
    title: 'W5 发布前评审清单',
    detail_json: JSON.stringify({ payload_json: JSON.stringify(payloadObj) }),
  })!;
}

describe('TC-W5-499-L1-01/02: BF-499 ReviewChecklistCard registry, 1/N draft persistence, receipt & fallback', () => {
  beforeEach(() => {
    cleanup();
    resetChecklistStateCaches();
    prefsStore.setLang('zh-CN');
    todosStore.items = [];
    tasksStore.decisions = [];
  });

  afterEach(() => {
    cleanup();
    resetChecklistStateCaches();
    prefsStore.setLang('zh-CN');
    todosStore.items = [];
    tasksStore.decisions = [];
  });

  it('registers in InteractionRegistry with aliases, switches 1/2 in InteractionHost without losing draft, and validates required items', async () => {
    const reg = new InteractionRegistry();
    ensureBuiltinInteractions(reg);
    expect(reg.has('review_checklist')).toBe(true);
    expect(reg.canonicalizeKind('checklist')).toBe('review_checklist');
    expect(reg.canonicalizeKind('review_table')).toBe('review_checklist');
    expect(reg.canonicalizeKind('review_list')).toBe('review_checklist');

    const approvalTodo = normalizeTodoItem({
      todo_id: 'ap-1',
      proj_id: 1,
      conv_id: 501,
      bot_id: 10,
      kind: 'acp_perm',
      title: '运行单测',
      command_text: 'pnpm test',
    })!;
    const checklistTodo = buildChecklistTodo('chk-1', {
      summary: '请核对以下 4 项发布门禁',
      sections: [
        { id: 'sec-a', title: '功能门禁' },
        { id: 'sec-b', title: '质量门禁' },
      ],
      items: [
        { id: 'i1', section_id: 'sec-a', title: '核心主路可跑通', badge: 'P0', required: true },
        { id: 'i2', section_id: 'sec-a', title: '异常边界覆盖', badge: 'P1', detail: '含空输入与超时' },
        { id: 'i3', section_id: 'sec-b', title: '无裸错误码', checked: true },
        { id: 'i4', section_id: 'sec-b', title: '英文零残留 CJK', badge: 'P2' },
      ],
    });
    todosStore.items = [approvalTodo, checklistTodo];

    const host = render(InteractionHost, {
      projId: 1,
      convId: 501,
      botId: 10,
      registry: reg,
      onOpenWorkbenchTab: () => {},
    });

    // Order: acp_perm (10) is 1/2, review_checklist (35) is 2/2
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('1 / 2');
    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('2 / 2');

    const card = screen.getByTestId('review-checklist-card-chk-1');
    expect(card.classList.contains('is-compact')).toBe(true);
    expect(EMOJI_RE.test(card.textContent ?? '')).toBe(false);

    // Required item i1 is unchecked -> submit disabled + hint visible
    expect((screen.getByTestId('checklist-submit-btn') as HTMLButtonElement).disabled).toBe(true);
    expect(screen.getByTestId('checklist-required-hint').textContent).toContain('1');

    // Check i1 and add note on i2
    await fireEvent.click(screen.getByTestId('checklist-item-check-i1'));
    expect((screen.getByTestId('checklist-submit-btn') as HTMLButtonElement).disabled).toBe(false);
    await fireEvent.click(screen.getByTestId('checklist-item-note-toggle-i2'));
    await fireEvent.input(screen.getByTestId('checklist-item-note-i2'), {
      target: { value: '需补充边界测试' },
    });

    // Switch back to 1/2 then forward to 2/2 -> draft checks & note MUST be preserved
    await fireEvent.click(screen.getByTestId('interaction-stepper-prev'));
    expect(screen.getByTestId('approval-card-ap-1')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    expect((screen.getByTestId('checklist-item-check-i1') as HTMLInputElement).checked).toBe(true);
    expect((screen.getByTestId('checklist-item-note-i2') as HTMLInputElement).value).toBe('需补充边界测试');

    // English mode zero CJK on chrome
    prefsStore.setLang('en-US');
    await tick();
    expect(CJK_RE.test(screen.getByTestId('checklist-submit-btn').textContent ?? '')).toBe(false);
    expect(CJK_RE.test(screen.getByTestId('checklist-progress-badge').textContent ?? '')).toBe(false);
    host.unmount();
  });

  it('submits structured receipt JSON exactly once on double-click, converges to read-only, and persists across remount', async () => {
    let resolveReceipt!: () => void;
    const onReceipt = vi.fn(
      () =>
        new Promise<void>((res) => {
          resolveReceipt = res;
        }),
    );

    const req: InteractionRequest = {
      id: 'chk-submit-1',
      source: 'todo',
      kind: 'review_checklist',
      rawKind: 'review_checklist',
      projId: 1,
      convId: 501,
      title: '评审验收表',
      detail: '',
      createdAtMs: Date.now(),
      todo: buildChecklistTodo('chk-submit-1', {
        items: [
          { id: 'r1', title: '条目 1' },
          { id: 'r2', title: '条目 2' },
          { id: 'r3', title: '条目 3' },
        ],
      }),
    };

    const view = render(ReviewChecklistCard, { request: req, onReceipt });
    await fireEvent.click(screen.getByTestId('checklist-item-check-r1'));
    await fireEvent.click(screen.getByTestId('checklist-item-check-r3'));
    await fireEvent.click(screen.getByTestId('checklist-item-note-toggle-r2'));
    await fireEvent.input(screen.getByTestId('checklist-item-note-r2'), {
      target: { value: '需补充边界测试' },
    });
    await fireEvent.input(screen.getByTestId('checklist-global-note'), {
      target: { value: '请修完 #2 再合入' },
    });

    // Double-click submit while in-flight -> strictly 1 receipt call
    const submitBtn = screen.getByTestId('checklist-submit-btn');
    await fireEvent.click(submitBtn);
    await fireEvent.click(submitBtn);
    expect(onReceipt).toHaveBeenCalledTimes(1);

    const firstCall = onReceipt.mock.calls[0] as unknown as [
      { requestId: string; kind: string; action: string; answerJson?: string; note?: string },
    ];
    expect(firstCall[0].action).toBe('allow_once');
    expect(firstCall[0].kind).toBe('review_checklist');
    const parsedAns = JSON.parse(firstCall[0].answerJson ?? '{}') as {
      kind: string;
      decision: string;
      checked_ids: string[];
      unchecked_ids: string[];
      items: Array<{ id: string; checked: boolean; note: string }>;
      global_note: string;
      checked_count: number;
      total_count: number;
    };
    expect(parsedAns).toEqual({
      kind: 'review_checklist',
      decision: 'changes_requested',
      checked_ids: ['r1', 'r3'],
      unchecked_ids: ['r2'],
      items: [
        { id: 'r1', checked: true, note: '' },
        { id: 'r2', checked: false, note: '需补充边界测试' },
        { id: 'r3', checked: true, note: '' },
      ],
      global_note: '请修完 #2 再合入',
      checked_count: 2,
      total_count: 3,
    });

    resolveReceipt();
    await waitFor(() => {
      expect(screen.getByTestId('checklist-submitted-summary')).toBeTruthy();
      expect(screen.queryByTestId('checklist-submit-btn')).toBeNull();
    });
    view.unmount();

    // Remounting same request id stays read-only without pending submit button
    const remount = render(ReviewChecklistCard, { request: req, onReceipt });
    expect(screen.getByTestId('checklist-submitted-summary')).toBeTruthy();
    expect(screen.queryByTestId('checklist-submit-btn')).toBeNull();
    remount.unmount();
  });

  it('degrades gracefully on malformed payload_json without throwing and routes through todosStore.answer', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params: Record<string, unknown>;
      };
      rpcCalls.push({ method: req.method, params: body.params });
      return { ok: true, result: { ok: true } };
    });

    const badTodo = normalizeTodoItem({
      todo_id: 'chk-bad',
      proj_id: 1,
      conv_id: 501,
      bot_id: 10,
      kind: 'review_checklist',
      title: '异常评审表',
      detail_json: '{bad_json:::',
    })!;
    todosStore.items = [badTodo];

    const host = render(InteractionHost, {
      projId: 1,
      convId: 501,
      botId: 10,
      onOpenWorkbenchTab: () => {},
    });
    expect(screen.getByTestId('checklist-fallback-view')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('checklist-deny-btn'));
    await waitFor(() => {
      expect(
        rpcCalls.some(
          (c) => c.method === 'sec.todo.answer' && c.params.todo_id === 'chk-bad' && c.params.action === 'deny',
        ),
      ).toBe(true);
    });
    host.unmount();
  });
});

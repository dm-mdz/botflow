import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { normalizeTodoItem, todosStore } from '../bindings/todos.svelte';
import InteractionHost from '../components/chat/InteractionHost.svelte';
import ApprovalTodoCard from '../components/chat/cards/ApprovalTodoCard.svelte';
import { mockRpcTransport } from './test_harness';

const RAW_CODE_RE = /\b(?:DM|BF)_[A-Z0-9_]+\b/;
const EMOJI_RE = /[\u{1F300}-\u{1FAFF}\u{2600}-\u{27BF}]/u;

describe('TC-W5-562-L1-04: BF-562 high-risk admin MCP approval cards hide allow_always & block bypass', () => {
  beforeEach(() => {
    cleanup();
    todosStore.items = [];
  });

  afterEach(() => {
    cleanup();
    todosStore.items = [];
  });

  const highRiskPayloads = [
    {
      todo_id: 'admin-op-1',
      proj_id: 1,
      conv_id: 601,
      bot_id: 11,
      bot_name: '总控',
      kind: 'mcp_tool',
      title: '高危管理审批：解散群聊「研发讨论群」',
      scope_pattern: 'admin_op:botflow_chat_conv_dissolve',
      options_json: JSON.stringify({
        dangerous: true,
        allow_always_disabled: true,
        danger_level: 'high',
        op_kind: 'botflow_chat_conv_dissolve',
        summary: '解散群聊「研发讨论群」（保留历史消息只读）',
      }),
    },
    {
      todo_id: 'admin-op-2',
      proj_id: 1,
      conv_id: 601,
      bot_id: 11,
      bot_name: '总控',
      kind: 'mcp_tool',
      title: '高危管理审批：删除临时 Bot「临时调研员」',
      scope_pattern: 'admin_op:botflow_bot_delete',
      options_json: JSON.stringify({
        dangerous: true,
        allow_always_disabled: true,
        danger_level: 'high',
        op_kind: 'botflow_bot_delete',
        summary: '永久删除非主控临时 Bot「临时调研员」',
      }),
    },
    {
      todo_id: 'admin-op-3',
      proj_id: 1,
      conv_id: 601,
      bot_id: 11,
      bot_name: '总控',
      kind: 'mcp_tool',
      title: '高危管理审批：新建项目「Q3 增长计划」',
      scope_pattern: 'admin_op:botflow_proj_create',
      options_json: JSON.stringify({
        dangerous: true,
        allow_always_disabled: true,
        danger_level: 'high',
        op_kind: 'botflow_proj_create',
        summary: '新建项目「Q3 增长计划」目录 /workspace/q3-growth',
      }),
    },
  ];

  it('renders all 3 high-risk admin MCP todos with clear target summary, zero allow_always button, zero emoji, and blocks store allow_always', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params: Record<string, unknown>;
      };
      rpcCalls.push({ method: req.method, params: body.params });
      return { ok: true, result: { ok: true } };
    });

    for (const raw of highRiskPayloads) {
      const item = normalizeTodoItem(raw)!;
      expect(item.dangerous).toBe(true);
      expect(item.allowAlwaysDisabled).toBe(true);
      todosStore.items = [item];

      await expect(todosStore.answer(item.id, 'allow_always')).rejects.toThrow();
      expect(rpcCalls).toHaveLength(0);

      const host = render(InteractionHost, {
        projId: 1,
        convId: 601,
        botId: 11,
        onOpenWorkbenchTab: () => {},
      });
      const card = screen.getByTestId(`approval-card-${item.id}`);
      expect(card.getAttribute('data-high-risk')).toBe('true');
      expect(card.textContent).toContain('高危管理审批');
      expect(card.textContent).toContain(raw.title);
      expect(card.textContent).toContain('仅此一次允许');
      expect(screen.queryByTestId(`approval-always-${item.id}`)).toBeNull();
      expect(RAW_CODE_RE.test(card.textContent ?? '')).toBe(false);
      expect(EMOJI_RE.test(card.textContent ?? '')).toBe(false);

      await fireEvent.click(screen.getByTestId(`approval-allow-${item.id}`));
      await waitFor(() => {
        expect(
          rpcCalls.some(
            (c) =>
              c.method === 'sec.todo.answer' &&
              c.params.todo_id === item.id &&
              c.params.action === 'allow_once' &&
              c.params.is_human === true,
          ),
        ).toBe(true);
      });
      rpcCalls.length = 0;
      host.unmount();
    }
  });

  it('sanitizes raw DM_*/BF_* error codes in ApprovalTodoCard UI', async () => {
    mockRpcTransport(async () => ({
      ok: false,
      error: { code: -1, name: 'BF_SEC_E_DANGEROUS_ALWAYS', message: 'BF_SEC_E_DANGEROUS_ALWAYS' },
    }));
    const item = normalizeTodoItem(highRiskPayloads[0]!)!;
    todosStore.items = [item];

    const view = render(ApprovalTodoCard, { todo: item });
    await fireEvent.click(screen.getByTestId(`approval-allow-${item.id}`));
    await waitFor(() => {
      const alertEl = screen.getByRole('alert');
      expect(alertEl.textContent).toContain('提交审批失败');
      expect(RAW_CODE_RE.test(alertEl.textContent ?? '')).toBe(false);
    });
    view.unmount();
  });
});

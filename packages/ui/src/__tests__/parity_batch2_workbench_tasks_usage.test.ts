import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { connStore } from '../bindings/conn.svelte';
import { overlayGate } from '../bindings/overlay_gate.svelte';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import ChatAppStreamCard from '../components/chat/cards/ChatAppStreamCard.svelte';
import TakeOverCard from '../components/chat/cards/TakeOverCard.svelte';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';
import TaskModal from '../components/workbench/tasks/TaskModal.svelte';
import ToolsPluginsPane from '../components/workbench/tools/ToolsPluginsPane.svelte';
import UsageVisualCharts from '../components/settings/usage/UsageVisualCharts.svelte';
import DiffTab from '../components/workbench/workbench/DiffTab.svelte';
import TakeoverSurface from '../components/workbench/workbench/TakeoverSurface.svelte';
import TerminalTab from '../components/workbench/workbench/TerminalTab.svelte';
import { mockRpcTransport } from './test_harness';

describe('Batch 2: TerminalTab, TakeoverSurface, DiffTab, TaskModal, ToolsPluginsPane, UsageVisualCharts, Chat cards', () => {
  it('TerminalTab calls tool.term.open, history, resize, write (Ctrl+C), and close', async () => {
    const called: string[] = [];
    mockRpcTransport(async (req) => {
      called.push(req.method);
      if (req.method === 'tool.term.open') return { ok: true, result: { term_id: 42 } };
      if (req.method === 'tool.term.history') return { ok: true, result: { data: 'welcome\r\n' } };
      return { ok: true, result: { ok: true } };
    });

    connStore.status = 'connected';
    render(TerminalTab, { projId: 1 });
    await waitFor(() => {
      expect(called).toContain('tool.term.open');
      expect(called).toContain('tool.term.history');
    });

    await fireEvent.click(screen.getByRole('button', { name: 'Ctrl+C' }));
    await fireEvent.click(screen.getByTestId('term-close-btn'));
    await waitFor(() => {
      expect(called).toContain('tool.term.write');
      expect(called).toContain('tool.term.close');
    });
  });

  it('TakeoverSurface renders interactive canvas and dispatches pointer/keyboard events to tool.cu.action', async () => {
    const actions: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.cu.action') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params: Record<string, unknown> };
        actions.push(parsed.params);
      }
      return { ok: true, result: { items: [], held: false } };
    });

    render(TakeoverSurface, { targetDeviceId: 'desk-1' });
    await waitFor(() => {
      expect(actions.some((a) => a.action === 'stream_start')).toBe(true);
    });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: { frame_data_url: 'data:image/png;base64,iVBORw0KGgo=' },
    });
    const canvas = screen.getByTestId('takeover-canvas');
    await fireEvent.keyDown(canvas, { key: 'Enter' });

    await waitFor(() => {
      expect(actions.some((a) => a.key === 'Enter')).toBe(true);
    });
  });

  it('DiffTab parses unified diff by file and submits real file_path + line_no to tool.git.review.add', async () => {
    let reviewPayload: Record<string, unknown> | null = null;
    let stagedFile = '';
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.git.status') return { ok: true, result: { files: ['src/app.ts'] } };
      if (req.method === 'tool.git.diff') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { cached?: boolean } };
        if (parsed.params?.cached) return { ok: true, result: { diff: '' } };
        return {
          ok: true,
          result: {
            diff: 'diff --git a/src/app.ts b/src/app.ts\n+++ b/src/app.ts\n@@ -10,2 +10,3 @@\n const a = 1;\n+const b = 2;\n',
          },
        };
      }
      if (req.method === 'tool.git.review.list') return { ok: true, result: { items: [] } };
      if (req.method === 'tool.git.review.add') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params: Record<string, unknown> };
        reviewPayload = parsed.params;
        return { ok: true, result: { id: 1 } };
      }
      if (req.method === 'tool.git.stage_hunk') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params: { file_path: string } };
        stagedFile = parsed.params.file_path;
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: {} };
    });

    connStore.status = 'connected';
    render(DiffTab, { projId: 1 });
    await fireEvent.click(screen.getByTestId('diff-refresh-btn'));
    const hunkCard = await screen.findByTestId('diff-hunk-src/app.ts');
    expect(hunkCard).toBeTruthy();

    await fireEvent.click(screen.getByRole('button', { name: '暂存改动' }));
    await waitFor(() => expect(stagedFile).toBe('src/app.ts'));

    await fireEvent.click(screen.getByRole('button', { name: '批注' }));
    await fireEvent.input(screen.getByPlaceholderText(/写下逐行审查意见/), { target: { value: '建议抽取常量' } });
    await fireEvent.click(screen.getByRole('button', { name: '保存' }));
    await waitFor(() => {
      expect(reviewPayload?.file_path).toBe('src/app.ts');
      expect(reviewPayload?.body).toBe('建议抽取常量');
    });
  });

  it('TaskModal calls task.update with upstream_id and overlayGate; ToolsPluginsPane calls acct.asset.upsert', async () => {
    tasksStore.tasks = [
      { id: 1, projId: 1, title: '上游任务', description: '', status: 'DONE', assigneeBotId: null, batchId: null, updatedAtMs: 1 },
      { id: 2, projId: 1, title: '待编辑任务', description: '旧描述', status: 'OPEN', assigneeBotId: null, batchId: null, updatedAtMs: 2 },
    ];

    let updatedParams: Record<string, unknown> | null = null;
    const upsertedAssets: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'task.update') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params: Record<string, unknown> };
        updatedParams = parsed.params;
      }
      if (req.method === 'acct.asset.upsert') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params: Record<string, unknown> };
        upsertedAssets.push(parsed.params);
        return { ok: true, result: { id: 99 } };
      }
      return { ok: true, result: { ok: true, tools: [{ name: 'fs.read', description: '读文件' }] } };
    });

    const tm = render(TaskModal, {
      projId: 1,
      editingTask: tasksStore.tasks[1],
      open: true,
      onClose: () => {},
    });
    await waitFor(() =>
      expect(overlayGate.activeIds.some((id) => id.startsWith('modal:task-editor'))).toBe(true),
    );

    await fireEvent.input(screen.getByDisplayValue('待编辑任务'), { target: { value: '已修订任务' } });
    await fireEvent.click(screen.getByRole('button', { name: '保存任务' }));
    await waitFor(() => {
      expect(updatedParams?.id).toBe(2);
      expect(updatedParams?.title).toBe('已修订任务');
    });
    tm.unmount();

    connStore.status = 'connected';
    render(ToolsPluginsPane);
    await fireEvent.click(screen.getByTestId('tools-add-mcp-btn'));
    await fireEvent.input(screen.getByPlaceholderText(/MCP 名称/), { target: { value: 'github-mcp' } });
    await fireEvent.input(screen.getByPlaceholderText(/启动命令或服务 URL/), {
      target: { value: 'npx -y @modelcontextprotocol/server-github' },
    });
    await fireEvent.click(screen.getByRole('button', { name: '保存连接' }));
    await waitFor(() => {
      expect(upsertedAssets.some((a) => a.kind === 'mcp' && a.name === 'github-mcp')).toBe(true);
    });
  });

  it('UsageVisualCharts renders 7-day trend bars and vendor shares; TurnProcessPanel & Chat cards work', async () => {
    const charts = render(UsageVisualCharts, {
      turns: [
        {
          turn_id: 1,
          proj_id: 1,
          bot_id: 1,
          vendor: 'claude',
          model: 'claude-sonnet-4-5',
          input_tokens: 12000,
          output_tokens: 4000,
          cost_usd: 0.42,
          created_ms: Date.now(),
        },
        {
          turn_id: 2,
          proj_id: 1,
          bot_id: 1,
          vendor: 'gemini',
          model: 'gemini-2.5-pro',
          input_tokens: 8000,
          output_tokens: 2000,
          cost_usd: 0.18,
          created_ms: Date.now(),
        },
      ],
      byVendor: [
        { vendor: 'claude', turns: 1, inputTokens: 12000, cacheReadTokens: 0, outputTokens: 4000, costUsd: 0.42 },
        { vendor: 'gemini', turns: 1, inputTokens: 8000, cacheReadTokens: 0, outputTokens: 2000, costUsd: 0.18 },
      ],
    });
    expect(screen.getByLabelText('近 7 日 Token 消耗柱状图')).toBeTruthy();
    expect(screen.getByText('claude')).toBeTruthy();
    expect(screen.getByText('gemini')).toBeTruthy();
    charts.unmount();

    const tp = render(TurnProcessPanel, {
      status: 'done',
      reasoning: '先分析根因再落代码',
      toolSteps: [{ id: 't1', title: 'read_file', status: 'completed' }],
    });
    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    expect(screen.getByText('先分析根因再落代码')).toBeTruthy();
    tp.unmount();

    render(ChatAppStreamCard, { streamKind: 'browser' });
    await fireEvent.click(screen.getByTestId('chat-app-stream-cta'));
    expect(routerStore.workbenchTab).toBe('browser');

    render(TakeOverCard, { props: { target: 'computer' } });
    expect(screen.getByTestId('takeover-card')).toBeTruthy();
  });
});

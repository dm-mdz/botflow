import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import { connStore } from '../bindings/conn.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ToolsPluginsPane from '../components/workbench/tools/ToolsPluginsPane.svelte';
import { mockRpcTransport } from './test_harness';

function seedProjectsAndBots(): void {
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'p1',
      name: '核心项目',
      description: '',
      workspacePath: '/p1',
      archived: false,
      managerBotId: 101,
      stages: [],
      homeModulesOrder: [],
    },
    {
      id: 2,
      projUid: 'p2',
      name: '数据项目',
      description: '',
      workspacePath: '/p2',
      archived: false,
      managerBotId: 201,
      stages: [],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.bots = [
    {
      id: 101,
      projId: 1,
      groupId: null,
      name: '架构师',
      role: '架构',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      reasoningTier: 'high',
      permMode: 'default',
      isManager: true,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      execDeviceId: 'dev-1',
      bindEpoch: 1,
      extraDirs: [],
    },
    {
      id: 102,
      projId: 1,
      groupId: null,
      name: '测试员',
      role: '测试',
      vendor: 'codex',
      model: 'gpt-6.2-sol',
      reasoningTier: 'high',
      permMode: 'default',
      isManager: false,
      sortOrder: 1,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      execDeviceId: 'dev-1',
      bindEpoch: 1,
      extraDirs: [],
    },
    {
      id: 201,
      projId: 2,
      groupId: null,
      name: '分析员',
      role: '分析',
      vendor: 'claude',
      model: 'claude-sonnet-4-5',
      reasoningTier: 'medium',
      permMode: 'default',
      isManager: true,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      execDeviceId: 'dev-1',
      bindEpoch: 1,
      extraDirs: [],
    },
  ];
}

// BF-495 (03_LLD §2.3 #18):
// Old expectation: rendered orphaned McpAssignCard (per-Bot MCP assignment) and checked mcp-assets-empty / mcp-assign-toggle-*.
// New expectation: MCP is strictly global in ToolsPluginsPane/McpConnectionsSection (syncing acct.asset.upsert & acct.asset.delete, zero McpAssignCard), while SkillsSubPane handles per-project / per-Bot role scoping.
describe('BF-495: Global MCP sync & per-role Skills scoping in ToolsPluginsPane', () => {
  it('syncs global MCP connections via acct.asset.list / upsert / delete without per-Bot McpAssignCard', async () => {
    seedProjectsAndBots();
    connStore.status = 'connected';
    const backendAssets: Array<{
      id: number;
      kind: string;
      name: string;
      source: string;
      spec_json?: string;
    }> = [];
    let nextId = 50;
    const upsertCalls: Array<Record<string, unknown>> = [];
    const deletedIds: number[] = [];

    mockRpcTransport(async (req) => {
      const body =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      const params = body.params ?? {};
      if (req.method === 'acct.asset.list') {
        return { ok: true, result: { items: backendAssets.map((a) => ({ ...a })) } };
      }
      if (req.method === 'acct.asset.upsert') {
        upsertCalls.push(params);
        const name = String(params.name ?? '');
        const kind = String(params.kind ?? 'mcp');
        const hit = backendAssets.find((a) => a.name === name && a.kind === kind);
        if (hit) {
          hit.spec_json = String(params.spec_json ?? '{}');
          return { ok: true, result: { ok: true, id: hit.id } };
        }
        const id = nextId++;
        backendAssets.push({ id, kind, name, source: 'user', spec_json: String(params.spec_json ?? '{}') });
        return { ok: true, result: { ok: true, id } };
      }
      if (req.method === 'acct.asset.delete') {
        const delId = Number(params.asset_id ?? params.id ?? 0);
        deletedIds.push(delId);
        const idx = backendAssets.findIndex((a) => a.id === delId);
        if (idx >= 0) backendAssets.splice(idx, 1);
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(ToolsPluginsPane, { projId: 1 });
    await waitFor(() => {
      expect(screen.getByTestId('mcp-connections-empty')).toBeTruthy();
    });
    expect(screen.queryByTestId('mcp-assign-card')).toBeNull();
    expect(screen.queryByTestId('mcp-assets-empty')).toBeNull();

    // Add global MCP connection -> triggers acct.asset.upsert
    await fireEvent.click(screen.getByTestId('tools-add-mcp-btn'));
    await fireEvent.input(screen.getByPlaceholderText(/MCP 名称/), { target: { value: 'github-mcp' } });
    await fireEvent.input(screen.getByPlaceholderText(/启动命令或服务 URL/), {
      target: { value: 'npx -y @modelcontextprotocol/server-github' },
    });
    await fireEvent.click(screen.getByRole('button', { name: '保存连接' }));

    await waitFor(() => {
      expect(screen.getByText('github-mcp')).toBeTruthy();
      expect(
        upsertCalls.some((p) => {
          if (p.kind !== 'mcp' || p.name !== 'github-mcp') return false;
          const spec = JSON.parse(String(p.spec_json ?? '{}')) as Record<string, unknown>;
          return spec.transport === 'stdio' && spec.command === 'npx' && Array.isArray(spec.args);
        }),
      ).toBe(true);
    });
    // Allow persist async idMap write-back (coreAssetId = 50) to commit before remount & removal
    await new Promise((r) => setTimeout(r, 10));

    // BF-525 (§0.2 #6): Remounting ToolsPluginsPane restores persisted spec_json without wiping
    view.unmount();
    const view2 = render(ToolsPluginsPane, { projId: 1 });
    await waitFor(() => {
      expect(screen.getByText('github-mcp')).toBeTruthy();
    });

    // Remove global MCP connection -> triggers acct.asset.delete(asset_id=50) and restores empty state
    await fireEvent.click(screen.getByRole('button', { name: '移除' }));
    await waitFor(() => {
      expect(deletedIds).toContain(50);
      expect(screen.getByTestId('mcp-connections-empty')).toBeTruthy();
    });
    view2.unmount();
  });

  it('mounts SkillsSubPane with per-project / per-Bot role assignment and syncs skill upsert via RPC', async () => {
    seedProjectsAndBots();
    connStore.status = 'connected';
    const upsertCalls: Array<Record<string, unknown>> = [];

    mockRpcTransport(async (req) => {
      const body =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      if (req.method === 'acct.asset.list') {
        return { ok: true, result: { items: [] } };
      }
      if (req.method === 'acct.asset.upsert') {
        upsertCalls.push(body.params ?? {});
        return { ok: true, result: { ok: true, id: 61 } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(ToolsPluginsPane, { projId: 1 });
    await fireEvent.click(screen.getByTestId('tools-nav-skills'));
    expect(screen.getByTestId('tools-skills-pane')).toBeTruthy();

    // Add a skill and assign it to a specific role Bot (102: 测试员)
    await fireEvent.click(screen.getByTestId('tools-add-skill-btn'));
    await fireEvent.input(screen.getByPlaceholderText(/技能名称/), { target: { value: 'qa-smoke' } });
    await fireEvent.input(screen.getByPlaceholderText(/触发条件与规则简述/), {
      target: { value: '仅测试岗执行冒烟规范' },
    });
    await fireEvent.click(screen.getByRole('button', { name: '保存技能' }));

    await waitFor(() => {
      expect(screen.getByText('qa-smoke')).toBeTruthy();
      expect(upsertCalls.some((p) => p.kind === 'skill' && p.name === 'qa-smoke')).toBe(true);
    });

    const assignSelect = screen.getByLabelText('分配技能 qa-smoke') as HTMLSelectElement;
    await fireEvent.change(assignSelect, { target: { value: '102' } });
    expect(assignSelect.value).toBe('102');
    view.unmount();
  });
});

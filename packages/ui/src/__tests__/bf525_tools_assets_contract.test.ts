import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { connStore } from '../bindings/conn.svelte';
import { mcpNoticeStore } from '../bindings/mcp_notice.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import ToolsPluginsPane from '../components/workbench/tools/ToolsPluginsPane.svelte';
import {
  buildMcpSpecJson,
  importMcpEntriesToC,
  mergeAssetsFromC,
} from '../components/workbench/tools/tools_c_sync';
import {
  createDefaultToolsState,
  normalizeStdioCommandArgs,
  parseClaudeDesktopMcpJson,
  redactMcpHeaders,
  splitShellCommand,
  type McpConnectionItem,
} from '../components/workbench/tools/tools_data';
import { mockRpcTransport } from './test_harness';

describe('BF-525 UI: single-asset upsert, shell split, secret redaction, prompt mode & MCP chat notice', () => {
  it('TC-L1-10: single-item toggle only upserts the modified asset without wiping other or malformed assets', async () => {
    connStore.status = 'connected';
    const upsertCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      const body =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      if (req.method === 'acct.asset.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                id: 10,
                kind: 'mcp',
                name: 'good-mcp',
                spec_json: JSON.stringify({
                  transport: 'stdio',
                  enabled: true,
                  command: 'npx',
                  args: ['-y', '@mcp/good'],
                  custom_keep: 'preserve-me',
                }),
              },
              {
                id: 11,
                kind: 'mcp',
                name: 'legacy-broken-mcp',
                spec_json: '{bad_json_do_not_wipe',
              },
            ],
          },
        };
      }
      if (req.method === 'acct.asset.upsert') {
        upsertCalls.push(body.params ?? {});
        return { ok: true, result: { ok: true, id: body.params?.id ?? 99 } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(ToolsPluginsPane, { projId: 1 });
    await waitFor(() => {
      expect(screen.getByText('good-mcp')).toBeTruthy();
      expect(screen.getByText('legacy-broken-mcp')).toBeTruthy();
    });

    // Toggle only the first item (good-mcp)
    const enableBtns = screen.getAllByRole('button', { name: '已启用' });
    await fireEvent.click(enableBtns[0]!);

    await waitFor(() => expect(upsertCalls).toHaveLength(1));
    expect(upsertCalls[0]!.name).toBe('good-mcp');
    const savedSpec = JSON.parse(String(upsertCalls[0]!.spec_json)) as Record<string, unknown>;
    expect(savedSpec.enabled).toBe(false);
    expect(savedSpec.custom_keep).toBe('preserve-me');
    expect('scope' in savedSpec).toBe(false);
    // Malformed legacy-broken-mcp was NEVER touched
    expect(upsertCalls.some((c) => c.name === 'legacy-broken-mcp')).toBe(false);
    view.unmount();
  });

  it('TC-L1-11: splits quoted stdio shell commands, redacts sensitive HTTP headers & deduplicates local MCP import', async () => {
    const split = splitShellCommand('npx -y @mcp/server --dir "/path/with space"');
    expect(split).toEqual({
      command: 'npx',
      args: ['-y', '@mcp/server', '--dir', '/path/with space'],
    });

    const httpSpec = buildMcpSpecJson({
      id: 'm2',
      name: 'remote-http',
      command: 'https://mcp.internal/v1',
      url: 'https://mcp.internal/v1',
      headers: { Authorization: 'Bearer sk-secret-123', 'X-App': 'botflow' },
      transport: 'http',
      projId: 'all',
      scope: 'all',
      enabled: true,
      source: 'custom',
    });
    expect(httpSpec).toMatchObject({
      transport: 'http',
      enabled: true,
      url: 'https://mcp.internal/v1',
    });
    const masked = redactMcpHeaders(httpSpec.headers as Record<string, string>);
    expect(masked.Authorization).not.toContain('sk-secret-123');
    expect(masked['X-App']).toBe('botflow');

    // Merge legacy type:"sse" compatibility
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.asset.list') {
        return {
          ok: true,
          result: {
            items: [
              { id: 21, kind: 'mcp', name: 'sse-legacy', spec_json: '{"type":"sse","url":"https://sse.test","enabled":true}' },
            ],
          },
        };
      }
      if (req.method === 'acct.asset.upsert') {
        return { ok: true, result: { ok: true, id: 77 } };
      }
      return { ok: true, result: { ok: true } };
    });
    const merged = await mergeAssetsFromC(createDefaultToolsState());
    expect(merged?.mcpList[0]?.transport).toBe('sse');
    expect(merged?.mcpList[0]?.url).toBe('https://sse.test');

    // Deduplicated import persists only new entries and writes back coreAssetId
    const existing: McpConnectionItem[] = [
      { id: 'e1', name: 'dup-mcp', command: 'npx a', transport: 'stdio', projId: 'all', scope: 'all', enabled: true, source: 'local' },
    ];
    const incoming: McpConnectionItem[] = [
      { id: 'n1', name: 'dup-mcp', command: 'npx b', transport: 'stdio', projId: 'all', scope: 'all', enabled: true, source: 'claude' },
      { id: 'n2', name: 'fresh-mcp', command: 'npx c', transport: 'stdio', projId: 'all', scope: 'all', enabled: true, source: 'claude' },
    ];
    const res = await importMcpEntriesToC(incoming, existing);
    expect(res.skippedNames).toEqual(['dup-mcp']);
    expect(res.addedItems).toHaveLength(1);
    expect(res.addedItems[0]?.coreAssetId).toBe(77);
  });

  it('TC-L1-14 & TC-L1-15: supports Prompt system_append toggle and renders 1-line MCP reload notice in ChatPane without force-killing active turn', async () => {
    connStore.status = 'connected';
    const upsertCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      const body =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      if (req.method === 'acct.asset.list') return { ok: true, result: { items: [] } };
      if (req.method === 'acct.asset.upsert') {
        upsertCalls.push(body.params ?? {});
        return { ok: true, result: { ok: true, id: 88 } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(ToolsPluginsPane, { projId: 1 });
    await fireEvent.click(screen.getByTestId('tools-nav-prompts'));
    await fireEvent.click(screen.getByRole('button', { name: '+ 新建提示词' }));
    await fireEvent.input(screen.getByPlaceholderText('提示词标题'), { target: { value: '安全规范' } });
    await fireEvent.input(screen.getByPlaceholderText('输入系统提示词正文…'), {
      target: { value: '严禁泄露密钥' },
    });
    await fireEvent.click(screen.getByTestId('prompt-mode-system-checkbox'));
    await fireEvent.click(screen.getByRole('button', { name: '创建提示词' }));

    await waitFor(() => {
      expect(upsertCalls.some((c) => c.kind === 'prompt' && c.name === '安全规范')).toBe(true);
    });
    const pCall = upsertCalls.find((c) => c.kind === 'prompt' && c.name === '安全规范')!;
    expect(JSON.parse(String(pCall.spec_json))).toMatchObject({
      mode: 'system_append',
      content: '严禁泄露密钥',
    });
    view.unmount();

    // TC-L1-15: ChatPane renders 1-line notice when mcpNoticeStore is dirty
    workspaceStore.projects = [
      { id: 1, projUid: 'p1', name: 'P1', description: '', workspacePath: '/p1', archived: false, managerBotId: 10, stages: [], homeModulesOrder: [] },
    ];
    workspaceStore.bots = [
      { id: 10, projId: 1, groupId: null, name: 'Mgr', role: '管理', vendor: 'claude', model: 'claude-sonnet-4-5', reasoningTier: 'medium', permMode: 'default', isManager: true, sortOrder: 0, hidden: false, pinned: false, handoffSummary: '', execDeviceId: 'dev-1', bindEpoch: 1, extraDirs: [] },
    ];
    chatStore.conversations = [
      { id: 100, projId: 1, title: 'Mgr', isGroup: false, memberBotIds: [10], dissolved: false, unreadCount: 0 },
    ];
    mcpNoticeStore.markDirty();
    const chatView = render(ChatPane, { projId: 1, convId: 100 });
    expect(screen.getByTestId('chat-mcp-updated-notice').textContent).toContain(
      'MCP 配置已更新，新会话或点击重启引擎生效',
    );
    expect(screen.getByTestId('chat-mcp-restart-btn')).toBeTruthy();
    mcpNoticeStore.dismiss();
    chatView.unmount();
  });

  it('QA-W2-03: stdio MCP survives cold restart + repeated toggles without doubling args, and heals legacy polluted command', async () => {
    connStore.status = 'connected';
    const dbRows: Array<{ id: number; kind: string; name: string; spec_json: string }> = [];
    let nextId = 300;
    mockRpcTransport(async (req) => {
      const body =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      const params = body.params ?? {};
      if (req.method === 'acct.asset.list') {
        return { ok: true, result: { items: dbRows.map((r) => ({ ...r })) } };
      }
      if (req.method === 'acct.asset.upsert') {
        const name = String(params.name ?? '');
        const kind = String(params.kind ?? 'mcp');
        const hit = dbRows.find((r) => r.name === name && r.kind === kind);
        if (hit) {
          hit.spec_json = String(params.spec_json ?? '{}');
          return { ok: true, result: { ok: true, id: hit.id } };
        }
        const id = nextId++;
        dbRows.push({ id, kind, name, spec_json: String(params.spec_json ?? '{}') });
        return { ok: true, result: { ok: true, id } };
      }
      return { ok: true, result: { ok: true } };
    });

    // 1. Create stdio MCP via UI form
    const view1 = render(ToolsPluginsPane, { projId: 1 });
    await fireEvent.click(screen.getByTestId('tools-add-mcp-btn'));
    await fireEvent.input(screen.getByPlaceholderText(/MCP 名称/), { target: { value: 'w2-stdio-mcp' } });
    await fireEvent.input(screen.getByPlaceholderText(/启动命令或服务 URL/), {
      target: { value: 'npx -y @mcp/demo' },
    });
    await fireEvent.click(screen.getByRole('button', { name: '保存连接' }));
    await waitFor(() => expect(dbRows).toHaveLength(1));
    expect(JSON.parse(dbRows[0]!.spec_json)).toMatchObject({
      transport: 'stdio',
      enabled: true,
      command: 'npx',
      args: ['-y', '@mcp/demo'],
    });
    view1.unmount();

    // 2. Cold restart hydration -> UI displays single "npx -y @mcp/demo" (no doubling)
    const view2 = render(ToolsPluginsPane, { projId: 1 });
    await waitFor(() => expect(screen.getByText('w2-stdio-mcp')).toBeTruthy());
    const cmdCode2 = view2.container.querySelector('.bf-cmd');
    expect(cmdCode2?.textContent).toBe('npx -y @mcp/demo');

    // 3. Toggle disabled -> written spec_json stays pure command="npx", args=["-y","@mcp/demo"]
    await fireEvent.click(screen.getByRole('button', { name: '已启用' }));
    await waitFor(() => expect(JSON.parse(dbRows[0]!.spec_json).enabled).toBe(false));
    expect(JSON.parse(dbRows[0]!.spec_json)).toMatchObject({
      transport: 'stdio',
      enabled: false,
      command: 'npx',
      args: ['-y', '@mcp/demo'],
    });
    view2.unmount();

    // 4. Second cold restart + toggle enabled -> still 100% idempotent
    const view3 = render(ToolsPluginsPane, { projId: 1 });
    await waitFor(() => expect(screen.getByText('w2-stdio-mcp')).toBeTruthy());
    expect(view3.container.querySelector('.bf-cmd')?.textContent).toBe('npx -y @mcp/demo');
    await fireEvent.click(screen.getByRole('button', { name: '已停用' }));
    await waitFor(() => expect(JSON.parse(dbRows[0]!.spec_json).enabled).toBe(true));
    expect(JSON.parse(dbRows[0]!.spec_json)).toMatchObject({
      command: 'npx',
      args: ['-y', '@mcp/demo'],
    });
    view3.unmount();

    // 5. Defensive normalization heals legacy polluted DB rows & Claude Desktop imports without corrupting space paths
    expect(normalizeStdioCommandArgs('npx -y @mcp/demo', ['-y', '@mcp/demo'])).toEqual({
      command: 'npx',
      args: ['-y', '@mcp/demo'],
    });
    expect(normalizeStdioCommandArgs('npx -y @mcp/demo -y @mcp/demo', ['-y', '@mcp/demo'])).toEqual({
      command: 'npx',
      args: ['-y', '@mcp/demo'],
    });
    expect(normalizeStdioCommandArgs('/Applications/My Tool/mcp', ['--stdio'])).toEqual({
      command: '/Applications/My Tool/mcp',
      args: ['--stdio'],
    });
    const healedSpec = buildMcpSpecJson({
      id: 'polluted',
      name: 'polluted-mcp',
      command: 'npx -y @mcp/demo',
      args: ['-y', '@mcp/demo'],
      transport: 'stdio',
      projId: 'all',
      scope: 'all',
      enabled: true,
      source: 'local',
    });
    expect(healedSpec).toMatchObject({ command: 'npx', args: ['-y', '@mcp/demo'] });

    const claudeImported = parseClaudeDesktopMcpJson(
      JSON.stringify({ mcpServers: { demo: { command: 'npx', args: ['-y', '@mcp/demo'] } } }),
      'all',
      'all',
    );
    expect(claudeImported[0]).toMatchObject({ command: 'npx', args: ['-y', '@mcp/demo'] });
  });
});

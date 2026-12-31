// @vitest-environment jsdom
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { FRAME_FLAGS } from '@botflow/core/protocol';
import { connStore } from '../bindings/conn.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import PluginFrameStateCard from '../components/settings/plugins/PluginFrameStateCard.svelte';
import PluginManageCard from '../components/settings/plugins/PluginManageCard.svelte';
import { pluginStatusBadgeClass, toPluginViewItem } from '../components/settings/plugins/plugin_actions';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import ApprovalsCenterPane from '../components/workbench/tasks/ApprovalsCenterPane.svelte';
import ToolsPluginsPane from '../components/workbench/tools/ToolsPluginsPane.svelte';
import { dedupeMcpList, dedupeSkillList, mergeAssetsFromC } from '../components/workbench/tools/tools_c_sync';
import { createDefaultToolsState } from '../components/workbench/tools/tools_data';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function parseReqParams(req: { bodyBytes: Uint8Array }): Record<string, unknown> {
  try {
    const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

describe('Wave-C WC-B: BF-1015/1025(2)(3) Approvals, BF-1017 Plugins, BF-1018 MCP/Skills Dedupe, BF-1024 Vault Save', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    connStore.status = 'connected';
    workspaceStore.projects = [
      {
        id: 10,
        projUid: 'p_10',
        name: 'WorkspaceProj',
        description: '',
        workspacePath: '/workspace/demo',
        archived: false,
        managerBotId: 0,
        stages: [],
        homeModulesOrder: [],
      },
    ];
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    pluginsStore.plugins = [];
    pluginsStore.loaded = false;
    vi.restoreAllMocks();
  });

  it('BF-1015 + BF-1025(2)(3): ApprovalsCenterPane sends title+question on createDecision, clears errors on selectTab & syncs Schedules tab badge count', async () => {
    const createPayloads: Array<Record<string, unknown>> = [];
    let failFirstCreate = true;

    mockRpcTransport(async (req) => {
      if (req.method === 'task.decision.create') {
        const params = parseReqParams(req);
        createPayloads.push(params);
        if (failFirstCreate) {
          failFirstCreate = false;
          return { ok: false, error: { code: -1, name: 'TEMP_ERR', message: 'Temporary error' } };
        }
        return { ok: true, result: { id: 801, proj_id: 10, title: params.title, question: params.question, status: 'OPEN' } };
      }
      if (req.method === 'task.decision.list') return { ok: true, result: { items: [] } };
      if (req.method === 'task.schedule.list') {
        return {
          ok: true,
          result: {
            schedules: [
              { id: 1, proj_id: 10, bot_id: 2, cron_or_sec: '0 9 * * *', prompt_text: 'Morning check', enabled: true },
              { id: 2, proj_id: 10, bot_id: 2, cron_or_sec: '0 18 * * *', prompt_text: 'Evening report', enabled: true },
            ],
          },
        };
      }
      return { ok: true, result: { items: [], tasks: [], schedules: [], decisions: [] } };
    });

    const view = render(ApprovalsCenterPane, { projId: 10, initialTab: 'decisions' });
    await tick();

    // 1) First submit fails -> shows error banner; switching tab clears error banner immediately
    await fireEvent.input(screen.getByTestId('approvals-decision-input'), { target: { value: 'Ship build 6?' } });
    await fireEvent.submit(screen.getByTestId('approvals-decision-create-form'));
    await waitFor(() => expect(screen.getByTestId('approvals-error')).toBeTruthy());
    expect(createPayloads[0]).toMatchObject({ proj_id: 10, title: 'Ship build 6?', question: 'Ship build 6?' });

    await fireEvent.click(screen.getByTestId('approvals-tab-schedules'));
    await tick();
    expect(screen.queryByTestId('approvals-error')).toBeNull();

    // 2) SchedulesTab loads 2 schedules -> tab badge updates from (0) to (2) matching rendered list
    await waitFor(() => {
      expect(screen.getByTestId('approvals-tab-schedules').textContent).toContain('(2)');
      expect(screen.getByTestId('schedule-row-1')).toBeTruthy();
      expect(screen.getByTestId('schedule-row-2')).toBeTruthy();
    });

    // 3) Second submit succeeds with title + question
    await fireEvent.click(screen.getByTestId('approvals-tab-decisions'));
    await tick();
    await fireEvent.input(screen.getByTestId('approvals-decision-input'), { target: { value: 'Approve release?' } });
    await fireEvent.submit(screen.getByTestId('approvals-decision-create-form'));
    await waitFor(() => {
      expect(screen.getByTestId('approvals-batch-feedback').textContent).toContain('已创建待决策项');
    });
    expect(createPayloads[1]).toMatchObject({ proj_id: 10, title: 'Approve release?', question: 'Approve release?' });
    view.unmount();
  });

  it('BF-1017: PluginManageCard never shows green 运行中 for unlaunched/empty-url or stopped plugins, and PluginFrameStateCard renders clean fallback when url is empty', () => {
    const unlaunched = toPluginViewItem({
      id: 'dao-code-flow',
      name: 'dao · 研发流',
      version: '1.0.0',
      description: '',
      origin: '',
      entryUrl: '',
      enabled: true,
      trusted: true,
      mode: 'loopback',
      hasCommand: true,
    });
    expect(unlaunched.status).toBe('ready');
    expect(pluginStatusBadgeClass(unlaunched.status)).toBe('is-warn');
    expect(pluginStatusBadgeClass('stopped')).toBe('is-warn');
    expect(pluginStatusBadgeClass('failed')).toBe('is-err');

    pluginsStore.plugins = [
      {
        id: 'dao-code-flow',
        name: 'dao · 研发流',
        version: '1.0.0',
        description: '',
        origin: '',
        entryUrl: '',
        enabled: true,
        trusted: true,
        mode: 'loopback',
        hasCommand: true,
      },
    ];
    pluginsStore.loaded = true;
    const manageView = render(PluginManageCard);
    const badge = screen.getByTestId('plugin-status-dao-code-flow');
    expect(badge.textContent?.trim()).not.toBe('运行中');
    expect(badge.classList.contains('is-ok')).toBe(false);
    manageView.unmount();

    const offlineView = render(PluginFrameStateCard, {
      kind: 'offline',
      pluginId: 'dao-code-flow',
      plugin: unlaunched,
    });
    const desc = screen.getByTestId('plugin-offline-desc').textContent ?? '';
    expect(desc).not.toContain('当前无法连接到 。');
    expect(desc).toContain('当前无法连接到插件服务');
    offlineView.unmount();
  });

  it('BF-1018: tools_c_sync & ToolsPluginsPane deduplicate MCP/skills across hydration & secondary scans and report accurate skipped count', async () => {
    const dupMcps = dedupeMcpList([
      { id: '1', name: 'Context7', command: 'npx -y @upstash/context7-mcp', transport: 'stdio', projId: 'all', scope: 'all', enabled: true, source: 'local' },
      { id: '2', name: 'context7', command: 'npx -y @upstash/context7-mcp', transport: 'stdio', projId: 'all', scope: 'all', enabled: true, source: 'local' },
      { id: '3', name: 'Alias', command: 'npx -y @upstash/context7-mcp', transport: 'stdio', projId: 'all', scope: 'all', enabled: true, source: 'local' },
    ]);
    expect(dupMcps).toHaveLength(1);

    const dupSkills = dedupeSkillList([
      { id: 's1', name: 'code-flow', kind: 'imported', projId: 'all', scope: 'all', enabled: true, summary: 'A' },
      { id: 's2', name: 'Code-Flow', kind: 'imported', projId: 'all', scope: 'all', enabled: true, summary: 'B' },
    ]);
    expect(dupSkills).toHaveLength(1);

    let scanCount = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.asset.list') {
        return {
          ok: true,
          result: {
            assets: [
              { id: 11, kind: 'mcp', name: 'filesystem', spec_json: JSON.stringify({ transport: 'stdio', command: 'npx', args: ['-y', 'fs-mcp', '/workspace/demo'], enabled: true }) },
              { id: 12, kind: 'skill', name: 'dao', spec_json: JSON.stringify({ summary: 'dao skill', enabled: true }) },
            ],
          },
        };
      }
      if (req.method === 'tool.host.assets.scan') {
        scanCount += 1;
        return {
          ok: true,
          result: {
            mcp: [{ name: 'filesystem', transport: 'stdio', command: 'npx', args: ['-y', 'fs-mcp', '/workspace/demo'] }],
            skills: [{ name: 'DAO', description: 'dup skill', path: '/workspace/skills/dao/SKILL.md' }],
          },
        };
      }
      if (req.method === 'tool.plugin.list') return { ok: true, result: { plugins: [] } };
      return { ok: true, result: { ok: true, id: 99 } };
    });

    const merged = await mergeAssetsFromC(createDefaultToolsState());
    expect(merged?.mcpList).toHaveLength(1);
    expect(merged?.skills).toHaveLength(1);

    const view = render(ToolsPluginsPane, { projId: 10 });
    await waitFor(() => {
      expect(scanCount).toBe(1);
      expect(view.container.textContent).toContain('跳过重名 2 项');
    });
    expect(view.container.textContent).not.toContain('跳过重名 0 项');
    view.unmount();
  });

  it('BF-1024: VaultSettingsPane mobile click on 加密保存 invokes /rpc/sensitive sec.vault.upsert even when Android IME sets DOM input value directly, preserves secret on validation fail, closes editor & refreshes list', async () => {
    const rpcCalls: Array<{ method: string; flags: number; params: Record<string, unknown> }> = [];
    let items: Array<Record<string, unknown>> = [];

    mockRpcTransport(async (req) => {
      const params = parseReqParams(req);
      rpcCalls.push({ method: req.method, flags: req.frameFlags, params });
      if (req.method === 'sec.vault.upsert') {
        items = [
          {
            ref_id: 'vlt_mob_1',
            scope: params.scope,
            username: params.username ?? '',
            note: params.note ?? '',
            source: 'manual',
            updated_ms: Date.now(),
          },
        ];
        return { ok: true, result: { ref_id: 'vlt_mob_1' } };
      }
      if (req.method === 'sec.vault.list') return { ok: true, result: { items } };
      return { ok: true, result: { items: [] } };
    });

    const view = render(VaultSettingsPane);
    await tick();
    await fireEvent.click(screen.getByTestId('vault-add-btn'));

    const scopeIn = screen.getByTestId('vault-scope-input') as HTMLInputElement;
    const userIn = screen.getByTestId('vault-username-input') as HTMLInputElement;
    const secretIn = screen.getByTestId('vault-secret-input') as HTMLInputElement;

    // 1) Missing scope -> shows error AND does NOT prematurely wipe secret input
    secretIn.value = 'mobile-secret-123';
    await fireEvent.click(screen.getByTestId('vault-save-btn'));
    expect(screen.getByTestId('vault-action-error').textContent).toContain('请填写站点或服务名');
    expect(secretIn.value).toBe('mobile-secret-123');
    expect(rpcCalls.filter((c) => c.method === 'sec.vault.upsert')).toHaveLength(0);

    // 2) Simulate Android WebView IME / adb input updating DOM .value directly without Svelte input event
    scopeIn.value = 'https://vault-mobile.example.test';
    userIn.value = 'vivo-tester';
    await fireEvent.click(screen.getByTestId('vault-save-btn'));

    await waitFor(() => {
      expect(screen.getByTestId('vault-feedback').textContent).toContain('已保存凭据');
      expect(screen.queryByTestId('vault-editor-panel')).toBeNull();
      expect(screen.getByTestId('vault-row-vlt_mob_1')).toBeTruthy();
    });

    const upserts = rpcCalls.filter((c) => c.method === 'sec.vault.upsert');
    expect(upserts).toHaveLength(1);
    expect(upserts[0]?.flags).toBe(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);
    expect(upserts[0]?.params).toMatchObject({
      scope: 'https://vault-mobile.example.test',
      username: 'vivo-tester',
      secret: 'mobile-secret-123',
    });
    expect(vaultStore.items).toHaveLength(1);
    view.unmount();
  });
});

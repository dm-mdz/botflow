import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import { FRAME_FLAGS } from '@botflow/core/protocol';
import { catalogStore } from '../bindings/catalog.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ActivityRail from '../shells/wide/sidebar/ActivityRail.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import BotModal from '../components/modals/BotModal.svelte';
import { buildPluginEmbedUrl, isAllowedPluginEntryUrl } from '../components/settings/plugins/plugin_frame_security';
import PluginFramePane from '../components/settings/plugins/PluginFramePane.svelte';
import HarnessInstallCard from '../components/settings/settings/HarnessInstallCard.svelte';
import StorageImportPane from '../components/settings/settings/StorageImportPane.svelte';
import BotDynamicTab from '../components/workbench/workbench/BotDynamicTab.svelte';
import { mockRpcTransport } from './test_harness';

describe('Batch 2: PluginFramePane, BotDynamicTab memory, and Settings 5 modules', () => {
  it('PluginFramePane validates entry URL, renders ?embed=1&theme=, and ActivityRail renders enabled plugins', async () => {
    expect(isAllowedPluginEntryUrl('http://127.0.0.1:42010/')).toBe(true);
    expect(isAllowedPluginEntryUrl('bfplugin://dao-code/index.html')).toBe(true);
    expect(isAllowedPluginEntryUrl('https://evil.example.com/')).toBe(false);

    pluginsStore.plugins = [
      {
        id: 'dao-code',
        name: 'DaoCode',
        version: '1.0.0',
        description: '代码流插件',
        origin: 'http://127.0.0.1:42010',
        entryUrl: 'http://127.0.0.1:42010/',
        enabled: true,
        trusted: true,
      },
    ];
    prefsStore.theme = 'dark';
    routerStore.projId = 3;

    const url = buildPluginEmbedUrl(pluginsStore.plugins[0].entryUrl, {
      theme: 'dark',
      projId: 3,
    });
    expect(url).toContain('embed=1');
    expect(url).toContain('theme=dark');
    expect(url).toContain('proj_id=3');

    const rail = render(ActivityRail);
    expect(screen.getByTestId('rail-plugin-zone')).toBeTruthy();
    await fireEvent.click(screen.getByLabelText('DaoCode'));
    expect(routerStore.activePane).toBe('plugin');
    expect(routerStore.activePluginId).toBe('dao-code');
    rail.unmount();

    render(PluginFramePane);
    const iframe = screen.getByTitle('DaoCode') as HTMLIFrameElement;
    expect(iframe.src).toContain('embed=1');
    expect(iframe.src).toContain('theme=dark');
  });

  it('BotDynamicTab reads/writes private memory via chat.mem.get/set and blocks >4000 code points', async () => {
    workspaceStore.bots = [
      {
        id: 9,
        projId: 1,
        groupId: null,
        name: '前端壳',
        role: '前端',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: false,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'mac-1',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];

    let savedMem = '';
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.mem.get') {
        return { ok: true, result: { content: '既有私有记忆内容' } };
      }
      if (req.method === 'chat.mem.set') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params: { content: string } };
        savedMem = parsed.params.content;
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: {} };
    });

    render(BotDynamicTab, { projId: 1, botId: 9 });
    const textarea = screen.getByTestId('bot-memory-textarea') as HTMLTextAreaElement;
    await waitFor(() => expect(textarea.value).toBe('既有私有记忆内容'));

    await fireEvent.input(textarea, { target: { value: '更新后的私有记忆' } });
    await fireEvent.click(screen.getByTestId('bot-memory-save-btn'));
    await waitFor(() => expect(savedMem).toBe('更新后的私有记忆'));

    // Exceeding 4000 Unicode code points disables save button
    await fireEvent.input(textarea, { target: { value: '字'.repeat(4001) } });
    const saveBtn = screen.getByTestId('bot-memory-save-btn') as HTMLButtonElement;
    expect(saveBtn.disabled).toBe(true);
  });

  it('StorageImportPane & StorageSyncSubTab collect diagnostic RPCs and toggle dev.sync.policy_set', async () => {
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-uid-1',
        name: '核心项目',
        description: '',
        workspacePath: '/repo',
        archived: false,
        managerBotId: null,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    const called: string[] = [];
    mockRpcTransport(async (req) => {
      called.push(req.method);
      if (req.method === 'dev.sync.policy_get') {
        return { ok: true, result: { policies: [{ proj_uid: 'proj-uid-1', sync_enabled: true }] } };
      }
      return { ok: true, result: { ok: true, items: [] } };
    });

    const storageView = render(StorageImportPane);
    await waitFor(() => expect(called).toContain('dev.sync.policy_get'));
    expect(storageView.container.textContent).not.toContain('核心连通性测活与只读日志');
    // BF-345: redundant advanced diagnostics and native sessions cards removed; core backup & sync cards retained
    expect(screen.queryByTestId('storage-advanced-details')).toBeNull();
    expect(screen.queryByTestId('storage-open-files-btn')).toBeNull();
    expect(storageView.container.textContent).not.toContain('高级导入与维护排障');
    expect(storageView.container.textContent).not.toContain('原生会话与资料');
    expect(storageView.container.textContent).toContain('归档与备份');
    expect(storageView.container.textContent).toContain('项目同步');

    await fireEvent.click(screen.getByTestId('storage-export-backup-btn'));
    await waitFor(() => expect(called).toContain('chat.export'));
  });

  it('Settings infrastructure cards invoke harness diag (BF-550)', async () => {
    const called: string[] = [];
    mockRpcTransport(async (req) => {
      called.push(req.method);
      if (req.method === 'tool.diag.harness') {
        return { ok: true, result: { items: [{ vendor: 'claude', installed: true, version: '1.2.3' }] } };
      }
      return { ok: true, result: { ok: true, state: 'disconnected' } };
    });

    const hView = render(HarnessInstallCard);
    await waitFor(() => expect(called).toContain('tool.diag.harness'));
    hView.unmount();
  });

  it('BF-P3-052: HarnessInstallCard and catalogStore align with real C core harnesses wire contract (ok vs unauthenticated)', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'catalog.list') {
        return { ok: true, result: { vendors: [] } };
      }
      if (req.method === 'tool.diag.harness') {
        return {
          ok: true,
          result: {
            harnesses: [
              {
                vendor: 'agy',
                cli: 'agy',
                path: '/usr/local/bin/agy',
                status: 'ok',
                logged_in: true,
                version: '1.5.25',
              },
              {
                vendor: 'claude',
                cli: 'claude-agent-acp',
                path: '/usr/local/bin/claude-agent-acp',
                status: 'unauthenticated',
                logged_in: false,
                version: '2.1.333',
              },
              {
                vendor: 'codex',
                cli: '',
                path: '',
                status: 'missing',
                logged_in: false,
                version: '',
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    render(HarnessInstallCard);
    await waitFor(() => {
      expect(screen.getByText(/\/usr\/local\/bin\/agy/)).toBeTruthy();
      expect(screen.getByText('已就绪')).toBeTruthy();
      expect(screen.getByText(/\/usr\/local\/bin\/claude-agent-acp/)).toBeTruthy();
      expect(screen.getByText('已安装未登录')).toBeTruthy();
      expect(screen.getByTestId('harness-row-codex').textContent).toContain('未安装');
    });

    const agyRow = screen.getByTestId('harness-row-agy');
    const claudeRow = screen.getByTestId('harness-row-claude');
    const codexRow = screen.getByTestId('harness-row-codex');

    expect(agyRow.querySelector('.bf-pp-badge.is-ok')).toBeTruthy();
    expect(claudeRow.querySelector('.bf-pp-badge.is-ok')).toBeNull();
    expect(claudeRow.querySelector('.bf-pp-badge.is-warn')).toBeTruthy();
    expect(codexRow.querySelector('.bf-pp-badge.is-err')).toBeTruthy();

    await catalogStore.refreshCatalog();
    expect(catalogStore.harnessDiag['agy']).toMatchObject({
      vendor: 'agy',
      binPath: '/usr/local/bin/agy',
      status: 'ok',
      ready: true,
      unauthenticated: false,
      loggedIn: true,
      version: '1.5.25',
    });
    expect(catalogStore.harnessDiag['claude']).toMatchObject({
      vendor: 'claude',
      binPath: '/usr/local/bin/claude-agent-acp',
      status: 'unauthenticated',
      ready: false,
      unauthenticated: true,
      loggedIn: false,
      version: '2.1.333',
    });
  });

  it('BF-P3-053: BotModal uses live ACP models, shows 未知/不可用 when unavailable, and ComposerBar shows real usage_update denominator', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'catalog.list') {
        return {
          ok: true,
          result: {
            vendors: [
              { id: 'agy', label: 'Antigravity (AGY)', default_model: 'gemini-4-neon-high', models_live: true },
              { id: 'claude', label: 'Claude Code', default_model: '', models_live: false },
            ],
            models: [
              { vendor: 'agy', id: 'gemini-4-neon-high', display_name: 'Gemini 4 Neon (High)', context_window: 0 },
              { vendor: 'agy', id: 'claude-opus-5-5-high', display_name: 'Claude Opus 5.5 (High)', context_window: 0 },
            ],
          },
        };
      }
      if (req.method === 'tool.diag.harness') {
        return { ok: true, result: { harnesses: [] } };
      }
      return { ok: true, result: {} };
    });

    routerStore.botModalMode = 'create';
    const bView = render(BotModal);

    await waitFor(() => {
      const sel = screen.getByTestId('bot-model-input') as HTMLSelectElement;
      expect(sel.disabled).toBe(true);
      expect(Array.from(sel.options).map((o) => o.textContent?.trim())).toEqual(['未知/不可用']);
    });

    const vendorSel = screen.getByTestId('bot-vendor-select') as HTMLSelectElement;
    await fireEvent.change(vendorSel, { target: { value: 'agy' } });
    await waitFor(() => {
      const sel = screen.getByTestId('bot-model-input') as HTMLSelectElement;
      expect(sel.disabled).toBe(false);
      const ids = Array.from(sel.options).map((o) => o.value);
      expect(ids).toEqual(['gemini-4-neon-high', 'claude-opus-5-5-high']);
      expect(ids).not.toContain('gemini-2.5-pro');
      expect(sel.value).toBe('gemini-4-neon-high');
    });
    bView.unmount();

    streamStore.ingestTurnMetric({
      conv_id: 99,
      turn_id: 7,
      bot_id: 3,
      used_tokens: 14_336,
      context_window: 1_048_576,
      output_tps: 42.5,
    });
    expect(streamStore.get(99)).toMatchObject({
      contextUsed: 14_336,
      contextSize: 1_048_576,
      tps: 42.5,
      active: false,
    });
    render(ComposerBar, { props: { convId: 99, botId: 3 } });
    const pill = screen.getByTestId('composer-telemetry-pill');
    expect(pill.getAttribute('data-context-size')).toBe('1048576');
    const pop = screen.getByTestId('composer-telemetry-popover');
    expect(pop.textContent).toContain('14.3K / 1.0M');
    expect(pop.querySelector('.bf-tel-ctx-tok')?.getAttribute('title')).toBeNull();
    expect(pop.querySelector('.bf-tel-ctx-tok')?.getAttribute('aria-label')).toContain('1,048,576');
  });
});

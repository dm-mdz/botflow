import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { acctUsageStore } from '../stores/acct_usage.svelte';
import { catalogStore } from '../stores/catalog.svelte';
import { prefsStore } from '../stores/prefs.svelte';
import { normalizeSettingsTab } from '../stores/router.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import BotModelSubTab from '../view/settings/BotModelSubTab.svelte';
import BrowserAclCard from '../view/settings/BrowserAclCard.svelte';
import HarnessInstallCard from '../view/settings/HarnessInstallCard.svelte';
import PrefsSettingsPane from '../view/settings/PrefsSettingsPane.svelte';
import ProxyPoolPane from '../view/settings/ProxyPoolPane.svelte';
import SecuritySettingsPane from '../view/settings/SecuritySettingsPane.svelte';
import StorageImportPane from '../view/settings/StorageImportPane.svelte';
import SettingsModal from '../view/settings/SettingsModal.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-512: Settings UI decluttering & progressive disclosure', () => {
  afterEach(() => {
    prefsStore.setLang('zh-CN');
    acctUsageStore.proxyEnabled = false;
    acctUsageStore.proxyConfig = {
      enabled: false,
      listening: false,
      listenPort: 0,
      defaultCbFails: 3,
      defaultCbCooldownMs: 30000,
      failoverOn429: true,
      failoverOn5xx: true,
      maxFailoverHops: 2,
    };
    acctUsageStore.proxyUpstreams = [];
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    catalogStore.harnessDiag = {};
    catalogStore.liveModelsByVendor = {};
  });

  it('1. PrefsSettingsPane folds low-frequency desktop checkboxes & shortcuts by default while keeping appearance & process fold mode visible', () => {
    mockRpcTransport(async () => ({ ok: true, result: { enabled: false } }));
    const view = render(PrefsSettingsPane);

    expect(screen.getByTestId('settings-language-select')).toBeTruthy();
    expect(screen.getByTestId('settings-process-fold-mode')).toBeTruthy();

    const advFold = screen.getByTestId('prefs-advanced-behavior-fold') as HTMLDetailsElement;
    expect(advFold.tagName).toBe('DETAILS');
    expect(advFold.open).toBe(false);
    expect(advFold.textContent).toContain('输入时检查拼写');
    expect(advFold.textContent).toContain('显示管理者虚拟伙伴');
    expect(advFold.textContent).toContain('关闭窗口时最小化到系统托盘');

    const shortcutsFold = screen.getByTestId('prefs-shortcuts-fold') as HTMLDetailsElement;
    expect(shortcutsFold.open).toBe(false);
    view.unmount();
  });

  it('2. ProxyPoolPane collapses params & upstreams into a single header card when OFF, and auto-saves & expands upstreams with folded advanced params when toggled ON', async () => {
    const sent: Array<{ method: string; enabled?: boolean }> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'proxy.config.set') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
          params?: { enabled?: boolean };
        };
        sent.push({ method: req.method, enabled: body.params?.enabled });
        return { ok: true, result: { ok: true } };
      }
      if (req.method === 'proxy.status') {
        return { ok: true, result: { enabled: false, listening: false, listen_port: 0 } };
      }
      if (req.method === 'proxy.upstream.list') {
        return { ok: true, result: { upstreams: [] } };
      }
      return { ok: true, result: {} };
    });

    const view = render(ProxyPoolPane, { activeVendor: 'claude' });
    await waitFor(() => {
      expect(screen.getByTestId('proxy-listening-badge').textContent).toContain('已停用');
    });

    // When OFF: neither upstream list card nor advanced params fold is rendered
    expect(screen.queryByTestId('proxy-upstreams-card')).toBeNull();
    expect(screen.queryByTestId('proxy-advanced-fold')).toBeNull();

    // Toggle ON -> auto-saves, reveals upstreams card, keeps advanced routing params collapsed by default
    await fireEvent.click(screen.getByTestId('proxy-enabled-checkbox'));
    await waitFor(() => {
      expect(sent).toContainEqual({ method: 'proxy.config.set', enabled: true });
      expect(screen.getByTestId('proxy-upstreams-card')).toBeTruthy();
    });
    const advFold = screen.getByTestId('proxy-advanced-fold') as HTMLDetailsElement;
    expect(advFold.tagName).toBe('DETAILS');
    expect(advFold.open).toBe(false);
    view.unmount();
  });

  it('3. HarnessInstallCard renders compact 1-line collapsible engine rows & collapses env check when 0 conflicts (auto-opens on conflicts)', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.diag.harness') {
        return {
          ok: true,
          result: {
            harnesses: [
              {
                vendor: 'claude',
                exe_name: 'claude-agent-acp',
                path: '/usr/local/bin/claude-agent-acp',
                status: 'ok',
                version: '2.1.0',
              },
              {
                vendor: 'codex',
                exe_name: 'codex-acp',
                path: '',
                status: 'missing',
                version: '-',
              },
            ],
          },
        };
      }
      if (req.method === 'acct.env.check') {
        return { ok: true, result: { conflicts: [] } };
      }
      return { ok: true, result: {} };
    });

    const hClean = render(HarnessInstallCard);
    await waitFor(() => expect(screen.getByTestId('harness-row-claude')).toBeTruthy());

    const claudeRow = screen.getByTestId('harness-row-claude') as HTMLDetailsElement;
    expect(claudeRow.tagName).toBe('DETAILS');
    expect(claudeRow.open).toBe(false);

    const envClean = screen.getByTestId('harness-env-section') as HTMLDetailsElement;
    expect(envClean.tagName).toBe('DETAILS');
    expect(envClean.open).toBe(false);
    hClean.unmount();

    // When env conflicts exist, env check auto-expands
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.diag.harness') return { ok: true, result: { harnesses: [] } };
      if (req.method === 'acct.env.check') {
        return {
          ok: true,
          result: { conflicts: [{ name: 'ANTHROPIC_BASE_URL', source: 'shell' }] },
        };
      }
      return { ok: true, result: {} };
    });
    const hWarn = render(HarnessInstallCard);
    await waitFor(() => {
      const envWarn = screen.getByTestId('harness-env-section') as HTMLDetailsElement;
      expect(envWarn.open).toBe(true);
    });
    hWarn.unmount();
  });

  it('4. BotModelSubTab collapses chat picker visible models section by default with shown/total summary', () => {
    catalogStore.harnessDiag = {
      claude: {
        vendor: 'claude',
        binPath: '/usr/local/bin/claude',
        installed: true,
        loggedIn: true,
        enabled: true,
        ready: true,
        unauthenticated: false,
        version: '2.1.0',
        status: 'ok',
      },
    };
    catalogStore.liveModelsByVendor = {
      claude: [
        { id: 'claude-sonnet-4-5', display_name: 'Claude Sonnet 4.5' },
        { id: 'claude-opus-4-1', display_name: 'Claude Opus 4.1' },
      ],
    };

    const view = render(BotModelSubTab, { projId: null });
    const visFold = screen.getByTestId('model-visibility-section') as HTMLDetailsElement;
    expect(visFold.tagName).toBe('DETAILS');
    expect(visFold.open).toBe(false);
    expect(screen.getByTestId('model-visibility-count').textContent).toContain('2/2');
    view.unmount();
  });

  it('5. BrowserAclCard & SecuritySettingsPane collapse ACL when 0 rules, auto-open when rules > 0, and omit remote-control toggle', async () => {
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p1',
        name: 'Alpha',
        description: '',
        workspacePath: '/tmp/alpha',
        archived: false,
        managerBotId: null,
        stages: [],
        homeModulesOrder: [],
      },
    ];

    // 0 rules -> collapsed by default
    mockRpcTransport(async () => ({ ok: true, result: { rules: [] } }));
    const emptySec = render(SecuritySettingsPane, { projId: 1 });
    await waitFor(() => expect(screen.getByTestId('acl-rule-count').textContent).toContain('0'));
    const emptyFold = screen.getByTestId('browser-acl-fold') as HTMLDetailsElement;
    expect(emptyFold.open).toBe(false);
    expect(emptySec.container.textContent).not.toContain('允许本机桌面远程控制');
    emptySec.unmount();

    // > 0 rules -> auto-opens
    mockRpcTransport(async () => ({
      ok: true,
      result: {
        rules: [{ id: 5, proj_id: 1, mode: 'whitelist', pattern: 'https://docs.dev/*', enabled: true }],
      },
    }));
    const filled = render(BrowserAclCard, { projId: 1 });
    await waitFor(() => {
      const filledFold = screen.getByTestId('browser-acl-fold') as HTMLDetailsElement;
      expect(filledFold.open).toBe(true);
    });
    filled.unmount();
  });

  it('6. SettingsModal exposes 6 tabs without Direct Connect and normalizeSettingsTab("network") falls back to prefs (BF-579)', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { nodes: [] } }));

    expect(normalizeSettingsTab('network')).toBe('prefs');
    const view = render(SettingsModal, { open: true, initialSection: 'prefs' });
    expect(screen.queryByTestId('settings-nav-network')).toBeNull();
    expect(screen.queryByTestId('direct-connect-card')).toBeNull();
    expect(view.container.querySelectorAll('.bf-nav .bf-nb')).toHaveLength(6);
    expect(view.container.textContent).not.toContain('允许本机桌面远程控制');
    view.unmount();
  });

  it('7. StorageImportPane & StorageSyncSubTab collapse Project Sync by default with enabled/total count', async () => {
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-1',
        name: 'Proj 1',
        description: '',
        workspacePath: '/repo/1',
        archived: false,
        managerBotId: null,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    mockRpcTransport(async () => ({
      ok: true,
      result: { policies: [{ proj_uid: 'proj-1', sync_enabled: true }] },
    }));

    const view = render(StorageImportPane);
    await waitFor(() => {
      expect(screen.getByTestId('storage-sync-count').textContent).toContain('1/1');
    });
    const syncFold = screen.getByTestId('storage-sync-subtab') as HTMLDetailsElement;
    expect(syncFold.tagName).toBe('DETAILS');
    expect(syncFold.open).toBe(false);
    view.unmount();
  });
});

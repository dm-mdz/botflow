import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { connStore } from '../bindings/conn.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { normalizeSettingsTab, routerStore } from '../bindings/router.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import BotModelSubTab from '../components/settings/settings/BotModelSubTab.svelte';
import BrowserAclCard from '../components/settings/settings/BrowserAclCard.svelte';
import HarnessInstallCard from '../components/settings/settings/HarnessInstallCard.svelte';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import ProxyPoolPane from '../components/settings/settings/ProxyPoolPane.svelte';
import SecuritySettingsPane from '../components/settings/settings/SecuritySettingsPane.svelte';
import StorageImportPane from '../components/settings/settings/StorageImportPane.svelte';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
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
    expect(screen.queryByTestId('prefs-rail-side-group')).toBeNull();
    expect(screen.queryByTestId('app-version-update-card')).toBeNull();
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
    expect(screen.queryByTestId('cua-sidecar-card')).toBeNull();
    expect(screen.queryByTestId('cua-refresh-btn')).toBeNull();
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

  it('6. SettingsModal exposes 5 tabs without Direct Connect or standalone Accounts and normalizeSettingsTab routes network->prefs & accounts/proxy->permissions (BF-579/BF-1198)', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { nodes: [] } }));

    expect(normalizeSettingsTab('network')).toBe('prefs');
    expect(normalizeSettingsTab('accounts')).toBe('permissions');
    expect(normalizeSettingsTab('proxy')).toBe('permissions');
    const view = render(SettingsModal, { open: true, initialSection: 'prefs' });
    expect(screen.queryByTestId('settings-nav-network')).toBeNull();
    expect(screen.queryByTestId('settings-nav-accounts')).toBeNull();
    expect(screen.queryByTestId('direct-connect-card')).toBeNull();
    expect(view.container.querySelectorAll('.bf-nav .bf-nb')).toHaveLength(5);
    expect(view.container.textContent).not.toContain('允许本机桌面远程控制');
    expect(screen.getByTestId('settings-app-version')).toBeTruthy();
    expect(screen.queryByTestId('app-version-update-card')).toBeNull();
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

  it('8. BF-861: renders AppVersionUpdateCard ONLY in mobile portrait, enforces 4-step typography tokens & removes raw <strong> headings', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { enabled: false } }));

    // Wide desktop hides duplicate AppVersionUpdateCard; explicit mobile portrait renders it
    const desktopView = render(PrefsSettingsPane, { showVersionCard: false });
    expect(screen.queryByTestId('app-version-update-card')).toBeNull();
    desktopView.unmount();

    const mobileView = render(PrefsSettingsPane, { showVersionCard: true });
    expect(screen.getByTestId('app-version-update-card')).toBeTruthy();
    mobileView.unmount();

    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    const sharedCss = fsMod.readFileSync('src/components/settings/settings/settings_shared.css', 'utf8');
    expect(sharedCss).toContain('--bf-st-fs-title: 0.94rem;');
    expect(sharedCss).toContain('--bf-st-fs-card: 0.84rem;');
    expect(sharedCss).toContain('--bf-st-fs-body: 0.8125rem;');
    expect(sharedCss).toContain('--bf-st-fs-caption: 0.75rem;');
    expect(sharedCss).toContain('.bf-st-card-title');
    expect(sharedCss).toContain('.bf-st-h');
    expect(sharedCss).toContain('.bf-st-btn');
    expect(sharedCss).toContain('.bf-st-hint');
    expect(sharedCss).toContain('.bf-st-fold-hint');
    expect(sharedCss).toMatch(/\.bf-st-stack\s*\{[^}]*font-size:\s*var\(--bf-st-fs-body\)/s);

    const modalCss = fsMod.readFileSync('src/components/settings/settings/settings_modal.css', 'utf8');
    expect(modalCss).toMatch(/\.bf-set\s+\.bf-cnt\s*\{[^}]*font-size:\s*var\(--bf-st-fs-body/s);

    const settingsSveltePaths = [
      'src/components/settings/settings/SecuritySettingsPane.svelte',
      'src/components/settings/settings/PrefsSettingsPane.svelte',
      'src/components/settings/settings/SettingsModal.svelte',
      'src/components/settings/settings/BrowserAclCard.svelte',
      'src/components/settings/settings/BotModelProjectSection.svelte',
      'src/components/settings/settings/HarnessEnvConflictFold.svelte',
      'src/components/settings/settings/ProxyPoolPane.svelte',
      'src/components/settings/settings/ProxyUpstreamForm.svelte',
      'src/components/settings/settings/ClientDiagCard.svelte',
      'src/components/settings/settings/BotExecPermsPane.svelte',
      'src/components/settings/settings/BotModelVisibilitySection.svelte',
      'src/components/settings/settings/ClusterPrimaryDevicesCard.svelte',
      'src/components/settings/settings/ClusterPrimaryConfirmModal.svelte',
      'src/components/settings/settings/AppVersionUpdateCard.svelte',
      'src/components/settings/settings/StorageImportPane.svelte',
      'src/components/settings/settings/StorageSyncSubTab.svelte',
      'src/components/settings/settings/HarnessInstallCard.svelte',
      'src/components/settings/settings/ProxyConfigCard.svelte',
      'src/components/settings/settings/VaultSettingsPane.svelte',
    ];
    for (const relPath of settingsSveltePaths) {
      const src = fsMod.readFileSync(relPath, 'utf8');
      expect(src, `${relPath} must not use raw <strong> headings`).not.toMatch(/<strong[\s>]/);
      expect(src.split('\n').length, `${relPath} <= 400L`).toBeLessThanOrEqual(400);
      const styleMatch = src.match(/<style[^>]*>([\s\S]*?)<\/style>/);
      if (styleMatch) {
        for (const line of styleMatch[1].split('\n')) {
          if (!line.includes('font-size:')) continue;
          expect(line, `${relPath} stray scoped font-size: ${line.trim()}`).toMatch(
            /font-size:\s*var\(--bf-st-fs-(title|card|body|caption)/,
          );
        }
      }
    }

    for (const cssFile of [
      'settings_shared.css',
      'settings_modal.css',
      'bot_budget_env.css',
      'bot_model_table.css',
      'harness_install_card.css',
      'proxy_pool.css',
      'vault_settings_pane.css',
      'voice_asr_card.css',
    ]) {
      const css = fsMod.readFileSync(`src/components/settings/settings/${cssFile}`, 'utf8');
      for (const line of css.split('\n')) {
        if (!line.includes('font-size:')) continue;
        if (line.includes('1.2rem')) continue; // close icon glyph
        expect(line, `${cssFile} stray font-size: ${line.trim()}`).toMatch(/var\(--bf-st-fs-(title|card|body|caption)/);
      }
    }
  });

  it('9. Portrait mobile single-tap opens Settings detail on first click and stays open across routerStore.settingsTab & vaultStore.version updates (#4416)', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { rules: [], items: [], nodes: [] } }));
    const origMatchMedia = window.matchMedia;
    const prevSettingsOpen = routerStore.settingsOpen;
    const prevSettingsTab = routerStore.settingsTab;
    const prevConnStatus = connStore.status;
    try {
      Object.defineProperty(window, 'matchMedia', {
        configurable: true,
        writable: true,
        value: (query: string) => ({
          matches: query.includes('max-width: 640px'),
          media: query,
          onchange: null,
          addEventListener: () => {},
          removeEventListener: () => {},
          addListener: () => {},
          removeListener: () => {},
          dispatchEvent: () => false,
        }),
      });

      connStore.status = 'connected';
      routerStore.settingsTab = 'prefs';
      routerStore.settingsOpen = true;

      const view = render(SettingsModal);
      const modal = screen.getByTestId('settings-modal');
      expect(modal.getAttribute('data-mobile-view')).toBe('menu');

      // Single click on Security menu item -> immediate menu -> detail transition
      await fireEvent.click(screen.getByTestId('settings-nav-security'));
      await tick();
      expect(routerStore.settingsTab).toBe('security');
      expect(modal.getAttribute('data-mobile-view')).toBe('detail');
      expect(screen.getByTestId('settings-security-pane')).toBeTruthy();

      // Background vaultStore.version bump & connStore status update must NOT snap back to menu
      vaultStore.version += 1;
      connStore.status = 'reconnecting';
      await tick();
      connStore.status = 'connected';
      await tick();
      expect(modal.getAttribute('data-mobile-view')).toBe('detail');
      expect(screen.getByTestId('settings-security-pane')).toBeTruthy();

      // Closing and re-opening resets cleanly to menu while initializing activeSection from routerStore.settingsTab
      routerStore.settingsOpen = false;
      await tick();
      routerStore.settingsTab = 'vault';
      routerStore.settingsOpen = true;
      await tick();
      expect(screen.getByTestId('settings-modal').getAttribute('data-mobile-view')).toBe('menu');
      expect(screen.getByTestId('settings-nav-vault').classList.contains('is-active')).toBe(true);
      view.unmount();
    } finally {
      routerStore.settingsOpen = prevSettingsOpen;
      routerStore.settingsTab = prevSettingsTab;
      connStore.status = prevConnStatus;
      Object.defineProperty(window, 'matchMedia', {
        configurable: true,
        writable: true,
        value: origMatchMedia,
      });
    }
  });
});

import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { ZH_TO_EN } from '../lib/i18n/i18n_dict';
import { accountStore } from '../bindings/account.svelte';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import TitleBar from '../components/common/TitleBar.svelte';
import FilesPane from '../components/workbench/files/FilesPane.svelte';
import SecureStoreModal from '../components/modals/SecureStoreModal.svelte';
import PluginFrameHeader from '../components/settings/plugins/PluginFrameHeader.svelte';
import PluginManageCard from '../components/settings/plugins/PluginManageCard.svelte';
import { toPluginViewItem } from '../components/settings/plugins/plugin_actions';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import ProfileMenu from '../shells/wide/sidebar/ProfileMenu.svelte';
import TasksPane from '../components/workbench/tasks/TasksPane.svelte';
import ToolsPluginsPane from '../components/workbench/tools/ToolsPluginsPane.svelte';
import UsagePane from '../components/settings/usage/UsagePane.svelte';
import BotDevicesTab from '../components/workbench/workbench/BotDevicesTab.svelte';
import { mockRpcTransport } from './test_harness';

const CJK_RE = /[\u4e00-\u9fff]/;

function assertNoUntranslatedCjk(
  container: HTMLElement,
  label: string,
  allowNativeLangName = false,
): void {
  const raw = container.textContent ?? '';
  const text = allowNativeLangName ? raw.replace(/简体中文/g, '') : raw;
  const matches = text.match(/[\u4e00-\u9fff][^\n\r\t]{0,30}/g) ?? [];
  expect(matches, `[${label}] untranslated CJK found in English mode`).toEqual([]);
}

describe('BF-350: i18n completeness gate & English DOM zero-CJK verification', () => {
  afterEach(() => {
    prefsStore.setLang('zh-CN');
    routerStore.settingsOpen = false;
    routerStore.settingsTab = 'prefs';
    routerStore.secureStoreTodoId = null;
    todosStore.items = [];
    pluginsStore.plugins = [];
    pluginsStore.loaded = false;
    vaultStore.items = [];
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    clusterStore.nodes = [];
    connStore.status = 'offline';
  });

  it('static gate: 100% of t(...) CJK keys in src/ exist in ZH_TO_EN with valid English translations', async () => {
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readdirSync: (p: string, opts: { withFileTypes: true }) => Array<{
        name: string;
        isDirectory: () => boolean;
      }>;
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    const pathMod = (await import(/* @vite-ignore */ ['node', 'path'].join(':'))) as {
      join: (...parts: string[]) => string;
    };

    // 1. Validate every entry in ZH_TO_EN itself has non-empty non-CJK English text
    const badDictValues: string[] = [];
    for (const [key, val] of Object.entries(ZH_TO_EN)) {
      if (typeof val !== 'string' || val.trim().length === 0 || CJK_RE.test(val)) {
        badDictValues.push(`${key} => ${val}`);
      }
    }
    expect(badDictValues, 'ZH_TO_EN entries must be non-empty English without CJK').toEqual([]);

    // 2. Recursively scan src/ for all t('...') / t("...") CJK keys
    const skipDirs = new Set(['__tests__', 'gen', 'i18n']);
    const files: string[] = [];
    function walk(dir: string): void {
      for (const ent of fsMod.readdirSync(dir, { withFileTypes: true })) {
        if (ent.isDirectory()) {
          if (!skipDirs.has(ent.name)) walk(pathMod.join(dir, ent.name));
          continue;
        }
        if (ent.name.endsWith('.svelte') || ent.name.endsWith('.ts')) {
          files.push(pathMod.join(dir, ent.name));
        }
      }
    }
    walk('src');
    expect(files.length).toBeGreaterThan(50);

    const keyRe = /(?<![A-Za-z0-9_$.])t\s*\(\s*(['"])((?:\\.|(?!\1).)+)\1/g;
    const missing: string[] = [];
    const seen = new Set<string>();
    for (const fp of files) {
      const content = fsMod.readFileSync(fp, 'utf8');
      for (const m of content.matchAll(keyRe)) {
        const rawKey = (m[2] ?? '').replace(/\\'/g, "'").replace(/\\"/g, '"');
        if (!CJK_RE.test(rawKey) || seen.has(rawKey)) continue;
        seen.add(rawKey);
        const mapped = ZH_TO_EN[rawKey];
        if (!mapped || mapped.trim().length === 0 || CJK_RE.test(mapped)) {
          missing.push(`${fp}: ${rawKey}`);
        }
      }
    }
    expect(seen.size).toBeGreaterThan(500);
    expect(missing, 'Missing or untranslated t(...) keys in ZH_TO_EN').toEqual([]);
    expect(ZH_TO_EN['dao · 运营流']).toBe('dao · Ops Flow');
    expect(ZH_TO_EN['dao · 原则治理']).toBe('dao · Governance');
    expect('互聊' in ZH_TO_EN).toBe(false);
  });

  // BF-484 (03_LLD §2.3 #2):
  // Old expectation: SettingsModal had 6 tabs and BotExecPermsPane had nested budget/delegate subtabs.
  // New expectation: SettingsModal has 7 tabs (including standalone 'security' tab) and BotExecPermsPane directly renders BotModelSubTab; zero untranslated CJK in en-US mode across all 7 tabs.
  it('DOM gate: SettingsModal renders zero untranslated CJK across all 7 tabs and subtabs in en-US mode', async () => {
    prefsStore.setLang('en-US');
    connStore.status = 'connected';
    mockRpcTransport(async () => ({ ok: true, result: { items: [], rules: [], tools: [], assets: [], turns: [], budgets: [] } }));

    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-alpha',
        name: 'Alpha Workspace',
        description: 'Main workspace',
        workspacePath: '/workspace/alpha',
        managerBotId: 10,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 10,
        projId: 1,
        groupId: null,
        name: 'LeadBot',
        role: 'Architect',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
        reasoningTier: 'high',
        permMode: 'default',
        isManager: true,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-local',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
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
      codex: {
        vendor: 'codex',
        binPath: '/usr/local/bin/codex',
        installed: true,
        loggedIn: false,
        enabled: true,
        ready: false,
        unauthenticated: true,
        version: '0.9.0',
        status: 'unauthenticated',
      },
    };
    acctUsageStore.providers = [];
    vaultStore.items = [
      {
        ref_id: 'vault_1',
        scope: 'https://github.com',
        username: 'dev',
        source: 'manual',
        note: 'Git token',
        updated_ms: Date.now(),
        last_used_ms: 0,
      },
    ];
    routerStore.settingsOpen = true;
    routerStore.settingsTab = 'prefs';

    const view = render(SettingsModal);

    // Tab 1: General & Appearance (allow native script option '简体中文' in language select)
    assertNoUntranslatedCjk(view.container, 'SettingsModal:prefs', true);

    // Tab 2: Models & Permissions (BF-1198: unified Bot Config + API Proxy Pool + Local Engines; standalone Accounts tab removed)
    expect(screen.queryByTestId('settings-nav-accounts')).toBeNull();
    await fireEvent.click(screen.getByTestId('settings-nav-permissions'));
    assertNoUntranslatedCjk(view.container, 'SettingsModal:permissions:bots');
    expect(screen.queryByTestId('accounts-tab-direct')).toBeNull();
    expect(screen.getByTestId('accounts-tab-proxy')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('accounts-tab-proxy'));
    assertNoUntranslatedCjk(view.container, 'SettingsModal:permissions:proxy');
    await fireEvent.click(screen.getByTestId('accounts-tab-harness'));
    assertNoUntranslatedCjk(view.container, 'SettingsModal:permissions:harness');

    // Tab 3: Security (BF-484: workspace dir + browser ACL; no remote-control UI toggle)
    await fireEvent.click(screen.getByTestId('settings-nav-security'));
    assertNoUntranslatedCjk(view.container, 'SettingsModal:security');

    // Tab 4: Password Vault (BF-579 + BF-1198: 5 tabs total)
    expect(screen.queryByTestId('settings-nav-network')).toBeNull();
    await fireEvent.click(screen.getByTestId('settings-nav-vault'));
    assertNoUntranslatedCjk(view.container, 'SettingsModal:vault');

    // Tab 6: Data & Backup
    await fireEvent.click(screen.getByTestId('settings-nav-storage'));
    assertNoUntranslatedCjk(view.container, 'SettingsModal:storage');

    view.unmount();
  });

  it('DOM gate: ProfileMenu, TitleBar, BotDevicesTab, Plugins, SecureStoreModal, Tools, Usage, Tasks, Files render zero CJK in en-US mode', () => {
    prefsStore.setLang('en-US');
    connStore.status = 'connected';
    mockRpcTransport(async () => ({ ok: true, result: { items: [], tools: [], assets: [], turns: [], budgets: [] } }));

    accountStore.enrolled = true;
    accountStore.accountName = 'Alex';
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-alpha',
        name: 'Alpha Workspace',
        description: 'Main workspace',
        workspacePath: '/workspace/alpha',
        managerBotId: 10,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 10,
        projId: 1,
        groupId: null,
        name: 'LeadBot',
        role: 'Architect',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
        reasoningTier: 'high',
        permMode: 'default',
        isManager: true,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-local',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
    clusterStore.nodes = [
      {
        deviceId: 'dev-local',
        name: 'MacStudio',
        platform: 'darwin',
        osLabel: 'macOS',
        deviceFormFactor: 'desktop',
        roleTier: 10,
        online: true,
        isLocal: true,
        isPrimary: true,
        rttMs: 1,
        headless: false,
        remoteControlAllowed: true,
        addrLan: '192.168.1.10',
        harnessCaps: { claude: { enabled: true } },
      },
      {
        deviceId: 'dev-off',
        name: 'BuildServer',
        platform: 'linux',
        osLabel: 'Linux',
        deviceFormFactor: 'desktop',
        roleTier: 20,
        online: false,
        isLocal: false,
        isPrimary: false,
        rttMs: 0,
        headless: true,
        remoteControlAllowed: false,
        addrLan: '192.168.1.20',
        harnessCaps: {},
      },
    ];
    const daoManifest = {
      id: 'dao-code-flow',
      name: 'dao · 研发流',
      version: '1.0.0',
      description: 'Code workflow workbench',
      origin: 'http://127.0.0.1:18080',
      entryUrl: 'http://127.0.0.1:18080',
      mode: 'loopback' as const,
      healthPath: '/api/health',
      hasCommand: true,
      icon: 'dao-code',
      enabled: true,
      trusted: true,
    };
    pluginsStore.plugins = [daoManifest];
    pluginsStore.loaded = true;
    todosStore.items = [
      {
        id: 'ss-1',
        kind: 'secure_store',
        title: 'GitHub Login',
        detail: 'Need password',
        projId: 1,
        convId: 1,
        botId: 10,
        botName: 'LeadBot',
        vaultKey: 'github_com',
        scopePattern: 'https://github.com',
        username: 'dev',
        createdAtMs: Date.now(),
      },
    ];
    routerStore.secureStoreTodoId = 'ss-1';

    const pm = render(ProfileMenu, {
      open: true,
      companionEnabled: true,
      onClose: () => {},
      onToggleCompanion: () => {},
      onOpenSettings: () => {},
    });
    assertNoUntranslatedCjk(pm.container, 'ProfileMenu');
    pm.unmount();

    const tb = render(TitleBar, { title: 'Alpha Workspace', sidebarOpen: true, workbenchOpen: true, showWorkbenchToggle: true });
    assertNoUntranslatedCjk(tb.container, 'TitleBar');
    tb.unmount();

    const dev = render(BotDevicesTab, { botId: 10 });
    assertNoUntranslatedCjk(dev.container, 'BotDevicesTab');
    dev.unmount();

    const pmg = render(PluginManageCard);
    // Plugin manifest name 'dao · 研发流' is data, test translated chrome around it
    const pmgText = (pmg.container.textContent ?? '').replace(/dao · 研发流/g, '');
    expect(pmgText.match(/[\u4e00-\u9fff]+/g) ?? [], 'PluginManageCard chrome').toEqual([]);
    pmg.unmount();

    const pfh = render(PluginFrameHeader, {
      plugin: toPluginViewItem(daoManifest),
      isOnline: true,
      isOffline: false,
      onRefresh: () => {},
      onOpenExternal: () => {},
    });
    assertNoUntranslatedCjk(pfh.container, 'PluginFrameHeader');
    pfh.unmount();

    const ssm = render(SecureStoreModal);
    assertNoUntranslatedCjk(ssm.container, 'SecureStoreModal');
    ssm.unmount();

    const tools = render(ToolsPluginsPane, { projId: 1 });
    assertNoUntranslatedCjk(tools.container, 'ToolsPluginsPane');
    tools.unmount();

    const usage = render(UsagePane, { projId: 1 });
    assertNoUntranslatedCjk(usage.container, 'UsagePane');
    usage.unmount();

    const tasks = render(TasksPane, { projId: 1 });
    assertNoUntranslatedCjk(tasks.container, 'TasksPane');
    tasks.unmount();

    const files = render(FilesPane, { projId: 1 });
    assertNoUntranslatedCjk(files.container, 'FilesPane');
    files.unmount();
  });
});

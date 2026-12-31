import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { rpcClient } from '../rpc/client';
import { connStore } from '../bindings/conn.svelte';
import { routerStore } from '../bindings/router.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import ActivityRail from '../shells/wide/sidebar/ActivityRail.svelte';
import WorkbenchPane from '../components/workbench/workbench/WorkbenchPane.svelte';

async function readText(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

async function existsUiPath(relPath: string): Promise<boolean> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    existsSync: (p: string) => boolean;
  };
  return fsMod.existsSync(relPath);
}

function makeProject(id: number, name: string) {
  return {
    id,
    projUid: `proj-${id}`,
    name,
    description: '',
    workspacePath: '/tmp/demo',
    managerBotId: 2,
    archived: false,
    stages: [],
    homeModulesOrder: [],
  };
}

function makeBot(id: number, projId: number, name: string): BotItem {
  return normalizeBot({
    id,
    proj_id: projId,
    name,
    role: 'worker',
    vendor: 'codex',
    model: 'gpt-5',
    reasoning_tier: 'medium',
    perm_mode: 'default',
    vault_fill_mask: 0,
  });
}

// Real C11 4616 (sec.grant.list) wire shape from bf_rpc_dispatch_core_sub.c:374-388: NO `id` field!
interface RealC11GrantRow {
  proj_id: number;
  bot_id: number;
  tool: string;
  pattern: string;
}

function createReal4616Rows(): RealC11GrantRow[] {
  return [
    { proj_id: 1, bot_id: 2, tool: 'shell', pattern: 'git status' },
    { proj_id: 1, bot_id: 2, tool: 'file_write', pattern: 'docs/*' },
  ];
}

function installRealGrantMock(initialRows: RealC11GrantRow[]) {
  let rows = [...initialRows];
  const calls: Array<{ method: string; params: Record<string, unknown> }> = [];
  const spy = vi
    .spyOn(rpcClient, 'call')
    .mockImplementation(async (method: string, params?: Record<string, unknown>) => {
      const p = (params ?? {}) as Record<string, unknown>;
      calls.push({ method, params: p });
      if (method === 'sec.grant.list') {
        const filterProj = Number(p.proj_id ?? 0);
        const items =
          filterProj > 0 ? rows.filter((r) => r.proj_id === filterProj) : [...rows];
        return { items: items.map((r) => ({ ...r })) };
      }
      if (method === 'sec.grant.revoke') {
        // Mirror bf_rpc_dispatch_core_sub.c:455-463 exact branch
        const idNum = Number(p.id ?? 0);
        const tool = String(p.tool ?? '');
        const pattern = String(p.pattern ?? '');
        const projId = Number(p.proj_id ?? 0);
        const botId = Number(p.bot_id ?? 0);
        if (idNum > 0 && tool === '') {
          // By-id branch is NOT used for real 4616 rows lacking id
          return { ok: true };
        }
        rows = rows.filter(
          (r) =>
            !(
              r.proj_id === projId &&
              r.bot_id === botId &&
              r.tool === tool &&
              r.pattern === pattern
            ),
        );
        return { ok: true };
      }
      if (method === 'sec.vault.list') {
        return { items: [] };
      }
      return { ok: true };
    });
  return { spy, calls, getRows: () => rows };
}

describe('BF-765 (R6): Real C11 4616/4617 grant wire & selective revoke (no id field)', () => {
  beforeEach(() => {
    cleanup();
    connStore.status = 'connected';
    routerStore.projId = 1;
    routerStore.convId = 101;
    routerStore.workbenchOpen = true;
    routerStore.workbenchTab = 'dynamic';
    workspaceStore.projects = [makeProject(1, 'BotFlow')];
    workspaceStore.bots = [makeBot(2, 1, 'AlphaBot')];
    vaultStore.reset();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('WorkbenchPane omits Vault tab per S1226-200321, VaultSettingsPane omits delegate sub-tab (BF-876) & retired VaultDelegateTab/grant_parser are deleted (T1-FE-S1A)', async () => {
    installRealGrantMock(createReal4616Rows());

    const wb = render(WorkbenchPane, { props: { projId: 1, activeBot: workspaceStore.bots[0] } });
    expect(screen.queryByTestId('wb-pill-vault')).toBeNull();
    expect(screen.getByTestId('wb-pill-dynamic')).toBeTruthy();
    expect(screen.getByTestId('wb-pill-library')).toBeTruthy();
    expect(screen.getByTestId('wb-pill-computer')).toBeTruthy();
    wb.unmount();

    const vsp = render(VaultSettingsPane);
    expect(screen.getByTestId('vault-table')).toBeTruthy();
    expect(screen.getByTestId('vault-lease-policy-banner').textContent).toContain('30 分钟');
    expect(screen.queryByTestId('vsp-subtab-delegate')).toBeNull();
    vsp.unmount();

    expect(await existsUiPath('src/components/workbench/workbench/VaultDelegateTab.svelte')).toBe(false);
    expect(await existsUiPath('src/components/workbench/workbench/grant_parser.ts')).toBe(false);
  });
});

describe('P2: ActivityRail QuotaPopover opens accounts settings tab & ProfileMenu opens prefs tab', () => {
  beforeEach(() => {
    cleanup();
    vi.restoreAllMocks();
    routerStore.settingsOpen = false;
    routerStore.settingsTab = 'prefs';
    vi.spyOn(rpcClient, 'call').mockResolvedValue({});
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('passes accounts from QuotaPopover manage-accounts button and prefs from ProfileMenu settings button', async () => {
    const onOpenSettings = vi.fn();
    render(ActivityRail, { props: { onOpenSettings } });

    await fireEvent.click(screen.getByTestId('rail-quota-btn'));
    await waitFor(() => expect(screen.getByTestId('quota-manage-accounts-btn')).toBeTruthy());
    await fireEvent.click(screen.getByTestId('quota-manage-accounts-btn'));
    expect(onOpenSettings).toHaveBeenCalledWith('accounts');

    await fireEvent.click(screen.getByTestId('rail-user-btn'));
    await waitFor(() => expect(screen.getByTestId('profile-settings-btn')).toBeTruthy());
    await fireEvent.click(screen.getByTestId('profile-settings-btn'));
    expect(onOpenSettings).toHaveBeenCalledWith('prefs');
  });

  it('wires App.svelte onOpenSettings to forward requested tab to shell.openSettings', async () => {
    const appSrc = await readText('src/app/App.svelte');
    expect(appSrc).toContain("onOpenSettings={(tab) => shell.openSettings(tab ?? 'prefs')}");
    expect(await existsUiPath('src/components/workbench/workbench/VaultDelegateTab.svelte')).toBe(false);
  });
});

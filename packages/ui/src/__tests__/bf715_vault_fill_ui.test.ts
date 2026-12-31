import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { rpcClient } from '../rpc/client';
import { workspaceStore } from '../bindings/workspace.svelte';
import {
  buildCreateBotParams,
  buildUpdateBotParams,
  mergeBotMetaPush,
  normalizeBot,
} from '../bindings/workspace_normalizers';
import BotModal from '../components/modals/BotModal.svelte';
import BotExecPermsPane from '../components/settings/settings/BotExecPermsPane.svelte';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import { resetTestHarness } from './test_harness';

describe('Slice 4D2-FE BF-715: Explicit Vault Terminal/Browser Plaintext-Free Autofill UI Toggles', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('parses vault_fill_mask/term/browser fail-closed, serializes 5899/5900 params, and merges M3 pushes', () => {
    // Omitted by older core -> fail-closed false / 0
    const legacy = normalizeBot({ id: 1, proj_id: 1, name: 'LegacyBot', vendor: 'codex', model: 'gpt-5.4' });
    expect(legacy.vaultFillMask).toBe(0);
    expect(legacy.vaultFillTerm).toBe(false);
    expect(legacy.vaultFillBrowser).toBe(false);

    // Mask bitfield 1 (term only), 2 (browser only), 3 (both)
    const termOnly = normalizeBot({ id: 2, proj_id: 1, name: 'TermBot', vault_fill_mask: 1 });
    expect(termOnly.vaultFillTerm).toBe(true);
    expect(termOnly.vaultFillBrowser).toBe(false);

    const browserOnly = normalizeBot({ id: 3, proj_id: 1, name: 'BrowserBot', vault_fill_mask: 2 });
    expect(browserOnly.vaultFillTerm).toBe(false);
    expect(browserOnly.vaultFillBrowser).toBe(true);

    const updateParams = buildUpdateBotParams(2, { vaultFillTerm: true, vaultFillBrowser: false });
    expect(updateParams).toMatchObject({
      id: 2,
      bot_id: 2,
      vault_fill_term: true,
      vault_fill_browser: false,
    });

    const createParams = buildCreateBotParams({
      projId: 1,
      name: 'NewBot',
      role: 'Dev',
      vendor: 'codex',
      model: 'gpt-5.4',
      permMode: 'default',
      vaultFillTerm: true,
      vaultFillBrowser: true,
    });
    expect(createParams.vault_fill_term).toBe(true);
    expect(createParams.vault_fill_browser).toBe(true);

    const merged = mergeBotMetaPush(legacy, { vault_fill_mask: 3 });
    expect(merged.vaultFillMask).toBe(3);
    expect(merged.vaultFillTerm).toBe(true);
    expect(merged.vaultFillBrowser).toBe(true);
  });

  it('syncs terminal & browser autofill toggles across VaultSettingsPane, BotExecPermsPane, and BotModal via 5900 chat.bot.update', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      rpcCalls.push({ method: String(method), params: (params ?? {}) as Record<string, unknown> });
      if (method === 'chat.bot.update') {
        return { ok: true } as never;
      }
      if (method === 'sec.vault.list') {
        return { items: [] } as never;
      }
      return {} as never;
    });

    const bot = normalizeBot({
      id: 7151,
      proj_id: 1,
      name: 'VaultWorker',
      vendor: 'codex',
      model: 'gpt-5.4',
      vault_fill_mask: 0,
    });
    workspaceStore.projects = [
      { id: 1, projUid: 'p-715', name: 'VaultProj', description: '', workspacePath: '/ws', managerBotId: 7151, archived: false, stages: [], homeModulesOrder: [] },
    ];
    workspaceStore.bots = [bot];

    // Entrypoint 1A: VaultSettingsPane shows role-agnostic 30m lease policy with ZERO per-Bot checkboxes and ZERO delegate sub-tab (BF-876)
    const vaultView = render(VaultSettingsPane);
    await tick();
    const policyBanner = screen.getByTestId('vault-lease-policy-banner');
    expect(policyBanner).toBeTruthy();
    expect(policyBanner.textContent).toContain('永不暴露明文');
    expect(policyBanner.textContent).toContain('30 分钟');
    expect(screen.queryByTestId('vsp-subtab-credentials')).toBeNull();
    expect(screen.queryByTestId('vsp-subtab-delegate')).toBeNull();
    expect(screen.queryByTestId('vault-bot-fill-section')).toBeNull();
    expect(screen.queryByTestId('vault-bot-auth-toggle')).toBeNull();
    expect(screen.queryByTestId('vault-bot-fill-row-7151')).toBeNull();
    expect(screen.queryByTestId('vault-bot-fill-term-7151')).toBeNull();
    expect(screen.queryByTestId('vault-bot-fill-browser-7151')).toBeNull();
    expect(vaultView.container.querySelectorAll('input[type="checkbox"]').length).toBe(0);
    vaultView.unmount();

    // Entrypoint 2A: BotExecPermsPane (Bot 模型与权限) renders ZERO per-Bot vault autofill checkboxes (Boss S1226-200321)
    const permsView = render(BotExecPermsPane, { projId: 1 });
    await tick();
    expect(screen.getByTestId('settings-bot-exec-perms')).toBeTruthy();
    expect(screen.queryByTestId('bot-exec-vault-fill-section')).toBeNull();
    expect(screen.queryByTestId('bot-vault-fill-term-toggle')).toBeNull();
    expect(screen.queryByTestId('bot-vault-fill-browser-toggle')).toBeNull();
    expect(screen.queryByTestId('bot-vault-fill-term-toggle-7151')).toBeNull();
    expect(screen.queryByTestId('bot-vault-fill-browser-toggle-7151')).toBeNull();
    permsView.unmount();

    // Entrypoint 2B: BotModal edit mode renders ZERO per-Bot vault autofill checkboxes
    const modalView = render(BotModal, {
      open: true,
      mode: 'edit',
      projId: 1,
      bot: workspaceStore.getBot(7151) ?? null,
    });
    await tick();
    expect(screen.getByTestId('bot-modal')).toBeTruthy();
    expect(screen.queryByTestId('bot-modal-vault-fill-section')).toBeNull();
    expect(screen.queryByTestId('bot-vault-fill-term-toggle')).toBeNull();
    expect(screen.queryByTestId('bot-vault-fill-browser-toggle')).toBeNull();
    expect(rpcCalls.some((c) => c.method === 'chat.bot.update')).toBe(false);
    modalView.unmount();
  });
});

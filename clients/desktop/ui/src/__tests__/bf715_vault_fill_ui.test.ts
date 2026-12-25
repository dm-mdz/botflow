import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { rpcClient } from '../rpc/client';
import { workspaceStore } from '../stores/workspace.svelte';
import {
  buildCreateBotParams,
  buildUpdateBotParams,
  mergeBotMetaPush,
  normalizeBot,
} from '../stores/workspace_normalizers';
import BotModal from '../view/modals/BotModal.svelte';
import BotExecPermsPane from '../view/settings/BotExecPermsPane.svelte';
import VaultSettingsPane from '../view/settings/VaultSettingsPane.svelte';
import VaultDelegateTab from '../view/workbench/VaultDelegateTab.svelte';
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

  it('syncs terminal & browser autofill toggles across VaultSettingsPane, VaultDelegateTab, BotExecPermsPane, and BotModal via 5900 chat.bot.update', async () => {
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

    // Entrypoint 1A: VaultSettingsPane (BF-747 default-collapsed bot autofill toggle + live count pill)
    const vaultView = render(VaultSettingsPane);
    await tick();
    expect(screen.getByTestId('vault-bot-fill-section').textContent).toContain('AI 永远无法读取密码明文');
    const authToggle = screen.getByTestId('vault-bot-auth-toggle');
    expect(authToggle.getAttribute('aria-expanded')).toBe('false');
    expect(screen.getByTestId('vault-bot-auth-count').textContent?.trim()).toBe('已授权 0 / 1 位');
    expect(screen.queryByTestId('vault-bot-fill-row-7151')).toBeNull();
    expect(screen.queryByTestId('vault-bot-fill-term-7151')).toBeNull();

    // Expanding reveals rows & checkboxes and updates authorized count pill on toggle
    await fireEvent.click(authToggle);
    expect(authToggle.getAttribute('aria-expanded')).toBe('true');
    expect(screen.getByTestId('vault-bot-fill-row-7151')).toBeTruthy();
    const termToggle = screen.getByTestId('vault-bot-fill-term-7151') as HTMLInputElement;
    expect(termToggle.checked).toBe(false);
    await fireEvent.click(termToggle);
    await waitFor(() => {
      expect(
        rpcCalls.some(
          (c) =>
            c.method === 'chat.bot.update' &&
            c.params.bot_id === 7151 &&
            c.params.vault_fill_term === true,
        ),
      ).toBe(true);
    });
    expect(workspaceStore.getBot(7151)?.vaultFillTerm).toBe(true);
    expect(screen.getByTestId('vault-bot-auth-count').textContent?.trim()).toBe('已授权 1 / 1 位');

    // Clicking again collapses cleanly back to aria-expanded="false"
    await fireEvent.click(authToggle);
    expect(authToggle.getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('vault-bot-fill-row-7151')).toBeNull();
    vaultView.unmount();

    // Entrypoint 1B: VaultDelegateTab sees updated reactive state & toggles browser fill
    const delView = render(VaultDelegateTab, { projId: 1 });
    await tick();
    expect((screen.getByTestId('delegate-bot-fill-term-7151') as HTMLInputElement).checked).toBe(true);
    await fireEvent.click(screen.getByTestId('delegate-bot-fill-browser-7151'));
    await waitFor(() => {
      expect(
        rpcCalls.some(
          (c) =>
            c.method === 'chat.bot.update' &&
            c.params.bot_id === 7151 &&
            c.params.vault_fill_browser === true,
        ),
      ).toBe(true);
    });
    expect(workspaceStore.getBot(7151)?.vaultFillBrowser).toBe(true);
    delView.unmount();

    // Entrypoint 2A: BotExecPermsPane reflects both toggles via bot-vault-fill-*-toggle
    const permsView = render(BotExecPermsPane, { projId: 1 });
    await tick();
    expect((screen.getByTestId('bot-vault-fill-term-toggle') as HTMLInputElement).checked).toBe(true);
    expect((screen.getByTestId('bot-vault-fill-browser-toggle') as HTMLInputElement).checked).toBe(true);
    await fireEvent.click(screen.getByTestId('bot-vault-fill-term-toggle'));
    await waitFor(() => {
      expect(workspaceStore.getBot(7151)?.vaultFillTerm).toBe(false);
    });
    permsView.unmount();

    // Entrypoint 2B: BotModal edit mode initializes & preserves both toggles
    const modalView = render(BotModal, {
      open: true,
      mode: 'edit',
      projId: 1,
      bot: workspaceStore.getBot(7151) ?? null,
    });
    await tick();
    expect((screen.getByTestId('bot-vault-fill-term-toggle') as HTMLInputElement).checked).toBe(false);
    expect((screen.getByTestId('bot-vault-fill-browser-toggle') as HTMLInputElement).checked).toBe(true);
    modalView.unmount();
  });
});

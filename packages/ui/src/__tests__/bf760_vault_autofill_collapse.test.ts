import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { rpcClient } from '../rpc/client';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import { BotVaultAutofillSection } from '../components/common/vault_autofill';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import { resetTestHarness } from './test_harness';

describe('BF-760: Unified default-collapsed BotVaultAutofillSection across Settings, Workbench Delegate, and Phone export', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'sec.vault.list' || method === 'sec.grant.list') return { items: [] } as never;
      return { ok: true } as never;
    });
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('defaults to collapsed (aria-expanded=false) with exact authorized X/Y pill in phone variant and excludes retired bots', async () => {
    const bots = [
      normalizeBot({ id: 101, proj_id: 1, name: 'Director', vault_fill_mask: 1 }),
      normalizeBot({ id: 102, proj_id: 1, name: 'Worker', vault_fill_mask: 0 }),
      normalizeBot({ id: 103, proj_id: 1, name: 'Retired', vault_fill_mask: 3, retired_ms: 1700000000000 }),
    ];
    const onToggle = vi.fn();
    render(BotVaultAutofillSection, {
      bots,
      variant: 'phone',
      sectionTestId: 'phone-vault-fill-section',
      toggleTestId: 'phone-vault-auth-toggle',
      countTestId: 'phone-vault-auth-count',
      rowTestIdPrefix: 'phone-vault-fill',
      onToggle,
    });
    await tick();

    const toggle = screen.getByTestId('phone-vault-auth-toggle');
    expect(toggle.getAttribute('aria-expanded')).toBe('false');
    expect(screen.getByTestId('phone-vault-auth-count').textContent?.trim()).toBe('已授权 1 / 2 位');
    expect(screen.queryByTestId('phone-vault-fill-row-101')).toBeNull();
    expect(screen.queryByTestId('phone-vault-fill-row-103')).toBeNull();

    await fireEvent.click(toggle);
    expect(toggle.getAttribute('aria-expanded')).toBe('true');
    expect(screen.getByTestId('phone-vault-fill-row-101')).toBeTruthy();
    expect(screen.getByTestId('phone-vault-fill-row-102')).toBeTruthy();
    expect(screen.queryByTestId('phone-vault-fill-row-103')).toBeNull();

    await fireEvent.click(screen.getByTestId('phone-vault-fill-browser-102'));
    expect(onToggle).toHaveBeenCalledWith(expect.objectContaining({ id: 102 }), 'vaultFillBrowser', true);
  });

  it('omits per-Bot pre-check autofill sections from VaultSettingsPane per S1226-200321 and displays 30m lease policy with 0 emoji', async () => {
    workspaceStore.bots = [
      normalizeBot({ id: 201, proj_id: 5, name: 'Alpha', vault_fill_mask: 2 }),
      normalizeBot({ id: 202, proj_id: 5, name: 'Beta', vault_fill_mask: 0 }),
    ];

    const settings = render(VaultSettingsPane);
    await tick();
    expect(screen.queryByTestId('vault-bot-auth-toggle')).toBeNull();
    expect(screen.queryByTestId('vault-bot-fill-section')).toBeNull();
    expect(screen.queryByTestId('vault-bot-fill-row-201')).toBeNull();
    expect(screen.getByTestId('vault-lease-policy-banner').textContent).toContain('30 分钟');
    settings.unmount();
  });
});

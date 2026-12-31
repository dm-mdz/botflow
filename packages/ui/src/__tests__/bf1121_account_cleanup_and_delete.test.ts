import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  ACCOUNTS_VAULT_V2_KEY,
  PAIRED_PRIMARY_V1_KEY,
  resetRuntimeCoreCredentials,
  serializeAccountsVaultV2,
  type AccountVaultV2,
} from '@botflow/core/transport';
import { accountStore } from '../bindings/account.svelte';
import { connStore } from '../bindings/conn.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import AccountListSection from '../components/modals/AccountListSection.svelte';
import AccountLoginModal from '../components/modals/AccountLoginModal.svelte';
import { rpcClient } from '../rpc/client';
import { accountVaultBridge, getCoreEndpoints } from '../rpc/host_bridge';
import { pushRouter } from '../rpc/push_router';

function installMobileVaultHost(
  initial: Record<string, string>,
  bootEndpoints?: { apiBaseUrl: string; wsUrl: string; authToken: string },
): Map<string, string> {
  const store = new Map<string, string>(Object.entries(initial));
  (window as { bfHost?: unknown }).bfHost = {
    isControlOnly: true,
    apiBaseUrl: bootEndpoints?.apiBaseUrl ?? 'http://192.168.50.7:41680',
    wsUrl: bootEndpoints?.wsUrl ?? 'ws://192.168.50.7:41680/ws',
    authToken: bootEndpoints?.authToken ?? 'tok_live',
    primaryDeviceName: 'Mac mini',
    nativeSecureStorageGet: vi.fn(async (key: string) => store.get(key) ?? null),
    nativeSecureStorageSet: vi.fn(async (key: string, val: string) => {
      store.set(key, val);
      return { ok: true };
    }),
  };
  return store;
}

describe('BF-1121: Saved account dedupe, zombie-free deletion, 1-tap prune & EN i18n parity', () => {
  beforeEach(() => {
    resetRuntimeCoreCredentials();
    delete (window as { bfHost?: unknown }).bfHost;
    prefsStore.setLang('zh-CN');
    connStore.status = 'offline';
    accountStore.enrolled = true;
    accountStore.accountName = 'Boss Primary';
    accountStore.activeAccountId = 'acct_live';
    accountStore.accountCount = 1;
    accountStore.groupTagPrefix = 'acct_live:';
    accountStore.pairingToken = '';
    accountStore.lastSwitchError = null;
    accountStore.pendingDrainSwitch = null;
    accountStore.switching = false;
    accountStore.accounts = [];
    accountStore.mobileVaultAccounts = [];
  });

  afterEach(() => {
    resetRuntimeCoreCredentials();
    prefsStore.setLang('zh-CN');
    delete (window as { bfHost?: unknown }).bfHost;
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  });

  it('mobile V1-only vault delete migrates & wipes v2/v1/token keys without silent no-op', async () => {
    const store = installMobileVaultHost({
      [PAIRED_PRIMARY_V1_KEY]: JSON.stringify({
        apiBaseUrl: 'http://192.168.50.7:41680',
        wsUrl: 'ws://192.168.50.7:41680/ws',
        authToken: 'tok_v1_only',
        primaryDeviceId: 'dev_legacy',
        primaryDeviceName: 'Legacy Mac',
      }),
    });

    const vaultBefore = await accountVaultBridge.readAccountsVaultV2();
    expect(vaultBefore?.accounts.map((a) => a.accountId)).toEqual(['acct_dev_legacy']);

    const after = await accountVaultBridge.deleteAccountVaultV2Entry('acct_dev_legacy');
    expect(after.accounts).toHaveLength(0);
    expect(after.activeAccountId).toBe('');
    expect(store.get(PAIRED_PRIMARY_V1_KEY)).toBe('');
    expect(store.get('bf_auth_token')).toBe('');
    expect(JSON.parse(store.get(ACCOUNTS_VAULT_V2_KEY) ?? '{}').accounts).toEqual([]);
  });

  it('mobile delete of LAST active account clears runtime creds, disconnects push, and prevents zombie resurrection on listAccounts()', async () => {
    const vault: AccountVaultV2 = {
      version: 2,
      activeAccountId: 'acct_live',
      accounts: [
        {
          accountId: 'acct_live',
          label: 'Boss Primary',
          apiBaseUrl: 'http://192.168.50.7:41680',
          wsUrl: 'ws://192.168.50.7:41680/ws',
          authToken: 'tok_live',
          groupTagPrefix: 'acct_live:',
          lastUsedAtMs: 1700000000000,
        },
      ],
    };
    const store = installMobileVaultHost(
      { [ACCOUNTS_VAULT_V2_KEY]: serializeAccountsVaultV2(vault) },
      { apiBaseUrl: 'http://192.168.50.7:41680', wsUrl: 'ws://192.168.50.7:41680/ws', authToken: 'tok_boot_stale' },
    );
    accountStore.activeAccountId = 'acct_live';
    accountStore.mobileVaultAccounts = [...vault.accounts];

    const stopSpy = vi.spyOn(pushRouter, 'stop').mockImplementation(() => undefined);
    const disconnectSpy = vi.spyOn(rpcClient, 'disconnectPush').mockImplementation(() => undefined);
    const fetchSpy = vi.fn();
    vi.stubGlobal('fetch', fetchSpy);

    const ok = await accountStore.removeAccount('acct_live');
    expect(ok).toBe(true);
    expect(stopSpy).toHaveBeenCalledTimes(1);
    expect(disconnectSpy).toHaveBeenCalledTimes(1);
    expect(accountStore.activeAccountId).toBe('');
    expect(accountStore.enrolled).toBe(false);
    expect(accountStore.mobileVaultAccounts).toHaveLength(0);
    expect(getCoreEndpoints()).toEqual({ apiBaseUrl: '', wsUrl: '', authToken: '' });
    expect(store.get('bf_auth_token')).toBe('');

    // Re-listing accounts MUST NOT call stale boot endpoint or resurrect the deleted account!
    const listed = await accountStore.listAccounts();
    expect(listed).toEqual([]);
    expect(fetchSpy).not.toHaveBeenCalled();
    expect(accountStore.mobileVaultAccounts).toHaveLength(0);
  });

  it('mobile AccountListSection shows host:port subtitle and 1-tap prune deletes all inactive accounts while preserving active', async () => {
    const vault: AccountVaultV2 = {
      version: 2,
      activeAccountId: 'acct_live',
      accounts: [
        {
          accountId: 'acct_live',
          label: 'Boss Live',
          primaryDeviceName: 'Mac mini',
          apiBaseUrl: 'http://192.168.50.7:41680',
          wsUrl: 'ws://192.168.50.7:41680/ws',
          authToken: 'tok_live',
          groupTagPrefix: 'acct_live:',
          lastUsedAtMs: 1700000003000,
        },
        {
          accountId: 'acct_test1',
          label: 'Old Test 1',
          primaryDeviceName: 'Mac mini',
          apiBaseUrl: 'http://192.168.50.7:45931',
          wsUrl: 'ws://192.168.50.7:45931/ws',
          authToken: 'tok_old1',
          groupTagPrefix: 'acct_test1:',
          lastUsedAtMs: 1700000001000,
        },
        {
          accountId: 'acct_test2',
          label: 'Old Test 2',
          primaryDeviceName: 'Mac mini',
          apiBaseUrl: 'http://192.168.50.7:45396',
          wsUrl: 'ws://192.168.50.7:45396/ws',
          authToken: 'tok_old2',
          groupTagPrefix: 'acct_test2:',
          lastUsedAtMs: 1700000002000,
        },
      ],
    };
    const store = installMobileVaultHost({ [ACCOUNTS_VAULT_V2_KEY]: serializeAccountsVaultV2(vault) });
    accountStore.activeAccountId = 'acct_live';
    accountStore.mobileVaultAccounts = [...vault.accounts];

    const onNotice = vi.fn();
    render(AccountListSection, { onNotice });

    // Host:port subtitle distinguishes dead test ports from live port
    expect(screen.getByTestId('account-row-acct_live').textContent).toContain('Mac mini · 192.168.50.7:41680');
    expect(screen.getByTestId('account-row-acct_test1').textContent).toContain('Mac mini · 192.168.50.7:45931');

    // 1-tap prune requires inline confirm
    const pruneBtn = screen.getByTestId('account-prune-inactive-btn');
    expect(pruneBtn.textContent).toContain('清理未用账号 (2)');
    await fireEvent.click(pruneBtn);
    expect(accountStore.mobileVaultAccounts).toHaveLength(3);

    await fireEvent.click(screen.getByTestId('account-prune-confirm-btn'));
    await vi.waitFor(() => expect(accountStore.mobileVaultAccounts).toHaveLength(1));
    expect(accountStore.mobileVaultAccounts[0]?.accountId).toBe('acct_live');
    expect(onNotice).toHaveBeenCalledWith('已清理 2 个未用账号');
    const persisted = JSON.parse(store.get(ACCOUNTS_VAULT_V2_KEY) ?? '{}') as AccountVaultV2;
    expect(persisted.accounts.map((a) => a.accountId)).toEqual(['acct_live']);
  });

  it('desktop AccountListSection shows error + inline vault unlock on BF_SEC_E_VAULT_LOCKED, wipes passphrase, unlocks & retries', async () => {
    accountStore.activeAccountId = 'acct_work';
    accountStore.accounts = [
      { account_id: 'acct_work', label: 'Work', email_or_handle: 'w@test', group_tag_prefix: 'acct_work:', auth_epoch: 1, is_active: true },
      { account_id: 'acct_stale', label: 'Stale', email_or_handle: 's@test', group_tag_prefix: 'acct_stale:', auth_epoch: 1, is_active: false },
    ];
    let locked = true;
    const removeSpy = vi.spyOn(accountStore, 'removeAccount').mockImplementation(async () => {
      if (locked) throw new Error('BF_SEC_E_VAULT_LOCKED (-205003): vault locked');
      accountStore.accounts = accountStore.accounts.filter((a) => a.account_id !== 'acct_stale');
      return true;
    });
    const unlockSpy = vi.spyOn(accountStore, 'unlockVault').mockImplementation(async () => {
      locked = false;
      return true;
    });
    const onNotice = vi.fn();

    render(AccountListSection, { onNotice });
    await fireEvent.click(screen.getByTestId('account-remove-btn-acct_stale'));
    await fireEvent.click(screen.getByTestId('account-remove-confirm-acct_stale'));

    const errEl = await screen.findByTestId('account-remove-error');
    expect(errEl.textContent).toContain('保险箱已锁定');
    const passInput = screen.getByTestId('account-vault-unlock-input') as HTMLInputElement;
    passInput.value = 'master-pass-1234';

    await fireEvent.submit(screen.getByTestId('account-vault-unlock-box'));
    await vi.waitFor(() => expect(onNotice).toHaveBeenCalledWith('已移除该账号'));
    expect(passInput.value).toBe('');
    expect(unlockSpy).toHaveBeenCalledWith('master-pass-1234');
    expect(removeSpy).toHaveBeenCalledTimes(2);
    expect(removeSpy).toHaveBeenLastCalledWith('acct_stale', { confirmAccountName: 'Stale', passphrase: 'master-pass-1234' });
  });

  it('desktop removeAccount handles restart_required without firing ack_cleanup/listAccounts into dying WS', async () => {
    const wipeSpy = vi.fn(async () => ({ ok: true, wipedPartitions: ['p1'] }));
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: false, wipeAccountPartitions: wipeSpy };
    accountStore.activeAccountId = 'acct_work';
    accountStore.accounts = [
      { account_id: 'acct_work', label: 'Work', email_or_handle: 'w@test', group_tag_prefix: 'acct_work:', auth_epoch: 1, is_active: true },
    ];
    const reconnectSpy = vi.spyOn(rpcClient, 'reconnectNow').mockImplementation(() => undefined);
    const listSpy = vi.spyOn(accountStore, 'listAccounts');
    const sentLinkIds: number[] = [];
    vi.stubGlobal('fetch', vi.fn(async (_url: string, init?: RequestInit) => {
      const bodyStr = init?.body instanceof Uint8Array ? new TextDecoder().decode(init.body) : String(init?.body ?? '{}');
      sentLinkIds.push((JSON.parse(bodyStr) as { linkId: number }).linkId);
      return new Response(JSON.stringify({ ok: true, result: { ok: true, restart_required: true } }), { status: 200 });
    }));

    const ok = await accountStore.removeAccount('acct_work', { confirmAccountName: 'Work' });
    expect(ok).toBe(true);
    expect(sentLinkIds).toEqual([6444]);
    expect(wipeSpy).toHaveBeenCalledWith('acct_work');
    expect(reconnectSpy).toHaveBeenCalledTimes(1);
    expect(listSpy).not.toHaveBeenCalled();
    expect(accountStore.activeAccountId).toBe('');
  });

  it('Apple QC #93530 Finding 2: AccountLoginModal renders 100% English strings in EN locale (0 Chinese leakage)', () => {
    prefsStore.setLang('en-US');
    accountStore.enrolled = true;
    accountStore.accountName = 'Boss English';
    accountStore.activeAccountId = 'acct_work';
    accountStore.accounts = [
      { account_id: 'acct_work', label: 'Boss English', email_or_handle: 'boss@example.test', group_tag_prefix: 'acct_work:', auth_epoch: 1, is_active: true },
    ];

    render(AccountLoginModal, { open: true, onClose: vi.fn() });
    const modal = screen.getByTestId('account-login-modal');
    const text = modal.textContent ?? '';
    expect(text).toContain('BotFlow Account');
    expect(text).toContain('Auto-Join Enabled');
    expect(text).toContain('Change Avatar');
    expect(text).toContain('Sign Out');
    expect(text).not.toContain('BotFlow 账号');
    expect(text).not.toContain('同账号自动入组已开启');
    expect(text).not.toContain('更换头像');
    expect(text).not.toContain('退出登录');
  });

  it('QA R1230-083603 P1-3: Desktop removeInactiveAccounts fails closed (0 deletions) when activeAccountId and is_active are empty', async () => {
    accountStore.activeAccountId = '';
    accountStore.accounts = [
      { account_id: 'acct_a', label: 'Account A', email_or_handle: 'a@test', group_tag_prefix: 'acct_a:', auth_epoch: 1, is_active: false },
      { account_id: 'acct_b', label: 'Account B', email_or_handle: 'b@test', group_tag_prefix: 'acct_b:', auth_epoch: 1, is_active: false },
    ];
    const removeSpy = vi.spyOn(accountStore, 'removeAccount');

    const res = await accountStore.removeInactiveAccounts();
    expect(res).toEqual({ removed: 0, failed: 0 });
    expect(removeSpy).not.toHaveBeenCalled();
    expect(accountStore.accounts).toHaveLength(2);
  });

  it('QA R1230-083603 P1-5: AccountListSection hides [Switch] button while confirming remove so 360px/375px rows never crush', async () => {
    accountStore.activeAccountId = 'acct_work';
    accountStore.accounts = [
      { account_id: 'acct_work', label: 'Work Primary', email_or_handle: 'work@example.test', group_tag_prefix: 'acct_work:', auth_epoch: 1, is_active: true },
      { account_id: 'acct_other', label: 'Very Long Secondary Account Name', email_or_handle: 'secondary@example.test', group_tag_prefix: 'acct_other:', auth_epoch: 1, is_active: false },
    ];

    render(AccountListSection, {});
    expect(screen.getByTestId('account-switch-btn-acct_other')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('account-remove-btn-acct_other'));
    expect(screen.queryByTestId('account-switch-btn-acct_other')).toBeNull();
    expect(screen.getByTestId('account-remove-confirm-acct_other')).toBeTruthy();
    expect(screen.getByTestId('account-remove-cancel-acct_other')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('account-remove-cancel-acct_other'));
    expect(screen.getByTestId('account-switch-btn-acct_other')).toBeTruthy();
  });

  it('QA R1230-084844 P1-R2-1: .bf-alm-sub ellipsis is scoped strictly to .bf-alm-acct-meta .bf-alm-sub so QR card & login modal subtitles wrap cleanly', async () => {
    const fs = await import('node:fs');
    const path = await import('node:path');
    const css = fs.readFileSync(
      path.resolve(process.cwd(), 'src/components/modals/account_login_modal.css'),
      'utf8',
    );
    const bareMatch = css.match(/(?:^|\n)\.bf-alm-sub\s*\{([^}]*)\}/);
    expect(bareMatch?.[1]).toBeTruthy();
    expect(bareMatch?.[1]).not.toContain('white-space: nowrap');
    expect(bareMatch?.[1]).not.toContain('text-overflow: ellipsis');
    const scopedMatch = css.match(/\.bf-alm-acct-meta\s+\.bf-alm-sub\s*\{([^}]*)\}/);
    expect(scopedMatch?.[1]).toContain('text-overflow: ellipsis');
    expect(scopedMatch?.[1]).toContain('white-space: nowrap');
  });
});

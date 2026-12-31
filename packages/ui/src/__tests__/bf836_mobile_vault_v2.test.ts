import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  ACCOUNTS_VAULT_V2_KEY, PAIRED_PRIMARY_V1_KEY, type AccountVaultV2Entry,
} from '@botflow/core/transport';
import { handleAppPairSuccess } from '../app/app_viewport_hooks';
import { accountStore } from '../bindings/account.svelte';
import { connStore } from '../bindings/conn.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import AccountLoginModal from '../components/modals/AccountLoginModal.svelte';
import {
  ACCOUNT_RPC_LINK_IDS, accountVaultBridge, getCoreEndpoints, resetRuntimeCoreCredentials,
  setRuntimeCoreCredentials,
} from '../rpc/host_bridge';

function makeVaultEntry(id: string, port: number): AccountVaultV2Entry {
  return {
    accountId: id,
    label: `Primary ${id}`,
    apiBaseUrl: `http://127.0.0.1:${port}`,
    wsUrl: `ws://127.0.0.1:${port}/ws`,
    authToken: `tok_${id}`,
    primaryDeviceId: `dev_${id}`,
    primaryDeviceName: `Host ${id}`,
    groupTagPrefix: `${id}:`,
    lastUsedAtMs: 1700000000000,
  };
}

describe('BF-836 Mobile OS-enclave bf_accounts_vault_v2, group_tag fail-closed & 6441 active-only fencing', () => {
  const enclave = new Map<string, string>();

  beforeEach(() => {
    enclave.clear();
    resetRuntimeCoreCredentials();
    draftsStore.setAccountScope('acct_mob_a');
    accountStore.activeAccountId = 'acct_mob_a';
    accountStore.accounts = [];
    accountStore.mobileVaultAccounts = [];
    accountStore.lastSwitchError = null;
    (window as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      apiBaseUrl: 'http://127.0.0.1:41681',
      wsUrl: 'ws://127.0.0.1:41681/ws',
      authToken: 'tok_acct_mob_a',
      nativeSecureStorageGet: vi.fn(async (key: string) => enclave.get(key) ?? null),
      nativeSecureStorageSet: vi.fn(async (key: string, val: string) => {
        enclave.set(key, val);
        return { ok: true };
      }),
    };
  });

  afterEach(() => {
    cleanup();
    resetRuntimeCoreCredentials();
    connStore.status = 'offline';
    routerStore.pairGuideOpen = false;
    routerStore.accountLoginOpen = false;
    delete (window as { bfHost?: unknown }).bfHost;
    delete (window as { __bfTabletApplyCredentials?: unknown }).__bfTabletApplyCredentials;
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  });

  it('switches Mobile multi-Primary via bf_accounts_vault_v2, updates v1 compat mirror, and fences 6441 active-only', async () => {
    await accountVaultBridge.upsertAccountVaultV2(makeVaultEntry('acct_mob_a', 41681), true);
    await accountVaultBridge.upsertAccountVaultV2(makeVaultEntry('acct_mob_b', 41682), false);

    workspaceStore.projects = [{
      id: 9, projUid: 'p-mob-a', name: 'MobA', description: '', workspacePath: '/opt/mob-a',
      archived: false, managerBotId: 1, stages: [], homeModulesOrder: [],
    }];
    draftsStore.setText(55, 'mob-a draft');

    vi.stubGlobal('fetch', vi.fn(async (url: string, init?: RequestInit) => {
      const req = JSON.parse(String(init?.body ?? '{}')) as { linkId: number };
      expect(req.linkId).toBe(ACCOUNT_RPC_LINK_IDS['dev.account.list']);
      expect(url).toContain('41682');
      return new Response(JSON.stringify({
        ok: true,
        result: {
          active_account_id: 'acct_mob_b',
          account_count: 1,
          group_tag_prefix: 'acct_mob_b:',
          auth_epoch: 4,
          accounts: [
            { account_id: 'acct_mob_b', label: 'Primary B', group_tag_prefix: 'acct_mob_b:', auth_epoch: 4, is_active: true },
            { account_id: 'acct_mob_other', label: 'Should Be Fenced', group_tag_prefix: 'acct_mob_other:', auth_epoch: 1, is_active: false },
          ],
        },
      }), { status: 200 });
    }));

    const outcome = await accountStore.switchAccount('acct_mob_b');
    expect(outcome.ok).toBe(true);
    expect(accountStore.activeAccountId).toBe('acct_mob_b');
    // 6441 active-only fencing on Mobile drops non-active accounts
    expect(accountStore.accounts.map((a) => a.account_id)).toEqual(['acct_mob_b']);
    // 12-store purge cleared Account A workspace & isolated drafts
    expect(workspaceStore.projects).toEqual([]);
    expect(draftsStore.get(55).text).toBe('');
    // bf_accounts_vault_v2 & bf_paired_primary_v1 compat mirror both point to acct_mob_b
    const v2 = JSON.parse(enclave.get(ACCOUNTS_VAULT_V2_KEY) ?? '{}') as { activeAccountId?: string };
    const v1 = JSON.parse(enclave.get(PAIRED_PRIMARY_V1_KEY) ?? '{}') as { apiBaseUrl?: string; authToken?: string };
    expect(v2.activeAccountId).toBe('acct_mob_b');
    expect(v1.apiBaseUrl).toBe('http://127.0.0.1:41682');
    expect(v1.authToken).toBe('tok_acct_mob_b');
  });

  it('fails closed on group_tag mismatch, rolls back AccountSessionBarrier, and restores Account A credentials untouched', async () => {
    await accountVaultBridge.upsertAccountVaultV2(makeVaultEntry('acct_mob_a', 41681), true);
    await accountVaultBridge.upsertAccountVaultV2(makeVaultEntry('acct_mob_b', 41682), false);
    setRuntimeCoreCredentials({
      apiBaseUrl: 'http://127.0.0.1:41681',
      wsUrl: 'ws://127.0.0.1:41681/ws',
      authToken: 'tok_acct_mob_a',
    });
    accountStore.sessionBarrier.commitIdentity({ accountId: 'acct_mob_a', groupTagPrefix: 'acct_mob_a:', authEpoch: 1 });
    workspaceStore.projects = [{
      id: 7, projUid: 'p-stay', name: 'StayIntact', description: '', workspacePath: '/opt/stay',
      archived: false, managerBotId: 1, stages: [], homeModulesOrder: [],
    }];
    const epochBefore = accountStore.sessionBarrier.sessionEpoch;

    // Host responds with WRONG group_tag_prefix -> must refuse switch fail-closed!
    vi.stubGlobal('fetch', vi.fn(async () => new Response(JSON.stringify({
      ok: true,
      result: { active_account_id: 'acct_evil', group_tag_prefix: 'acct_evil:', auth_epoch: 9, accounts: [] },
    }), { status: 200 })));

    const outcome = await accountStore.switchAccount('acct_mob_b');
    expect(outcome.ok).toBe(false);
    expect(outcome.error_code).toBe('GROUP_TAG_MISMATCH');
    expect(accountStore.activeAccountId).toBe('acct_mob_a');
    expect(accountStore.sessionBarrier.sessionEpoch).toBeGreaterThan(epochBefore);
    expect(accountStore.sessionBarrier.currentIdentity.accountId).toBe('acct_mob_a');
    expect(getCoreEndpoints().apiBaseUrl).toBe('http://127.0.0.1:41681');
    expect(getCoreEndpoints().authToken).toBe('tok_acct_mob_a');
    expect(workspaceStore.projects).toHaveLength(1);
  });

  it('removes Mobile account locally from OS-enclave vault without invoking Desktop 6444 RPC', async () => {
    await accountVaultBridge.upsertAccountVaultV2(makeVaultEntry('acct_mob_a', 41681), true);
    await accountVaultBridge.upsertAccountVaultV2(makeVaultEntry('acct_mob_b', 41682), false);
    const fetchSpy = vi.fn();
    vi.stubGlobal('fetch', fetchSpy);

    const ok = await accountStore.removeAccount('acct_mob_b');
    expect(ok).toBe(true);
    expect(fetchSpy).not.toHaveBeenCalled();
    expect(accountStore.mobileVaultAccounts.map((a) => a.accountId)).toEqual(['acct_mob_a']);
  });

  it('P1-FE2-836-1 & 3: natural 2-primary handleAppPairSuccess + listAccounts saves BOTH canonical primaries without duplicating provisional entries and updates bf_auth_token + __bfTabletApplyCredentials', async () => {
    const appliedCreds: Array<Record<string, unknown>> = [];
    (window as { __bfTabletApplyCredentials?: (c: Record<string, unknown>) => void }).__bfTabletApplyCredentials = (c) => {
      appliedCreds.push({ ...c });
    };
    vi.spyOn(controlPrimaryRedirector, 'switchControlHostEndpoint').mockResolvedValue(true as never);
    const fakeCoordinator = {
      syncProjectData: vi.fn(async () => undefined),
      bootstrapCoreData: vi.fn(async () => undefined),
      scheduleSyncAppliedRefresh: vi.fn(),
      startCoreConnections: vi.fn(),
      markPushStarted: vi.fn(),
      dispose: vi.fn(),
    };

    // 1) Enroll Primary A naturally via handleAppPairSuccess -> writes provisional entry + bf_auth_token
    handleAppPairSuccess({
      ok: true,
      apiBaseUrl: 'http://127.0.0.1:44222',
      wsUrl: 'ws://127.0.0.1:44222/ws',
      authToken: 'tok_alpha_real',
      accountName: 'acct_alpha',
      primaryDeviceId: 'dev_pri_a',
      primaryDeviceName: 'WinPriA',
    }, fakeCoordinator);
    await waitFor(() => expect(enclave.get(ACCOUNTS_VAULT_V2_KEY)).toBeTruthy());
    expect(enclave.get('bf_auth_token')).toBe('tok_alpha_real');
    expect(appliedCreds.at(-1)?.apiBaseUrl).toBe('http://127.0.0.1:44222');

    // Connected 6441 dev.account.list on Primary A enriches provisional -> canonical (0 duplicates!)
    vi.stubGlobal('fetch', vi.fn(async (url: string) => {
      if (url.includes('44222')) {
        return new Response(JSON.stringify({
          ok: true,
          result: {
            active_account_id: 'acct_dff8a177eb43e6b1',
            accounts: [
              { account_id: 'acct_dff8a177eb43e6b1', label: 'acct_alpha', group_tag_prefix: 'd31148dd', auth_epoch: 1, is_active: true },
            ],
          },
        }), { status: 200 });
      }
      return new Response(JSON.stringify({
        ok: true,
        result: {
          active_account_id: 'acct_793383a5e9a22721',
          accounts: [
            { account_id: 'acct_793383a5e9a22721', label: 'acct_beta', group_tag_prefix: '28a39356', auth_epoch: 1, is_active: true },
          ],
        },
      }), { status: 200 });
    }));
    await accountStore.listAccounts();
    expect(accountStore.mobileVaultAccounts).toHaveLength(1);
    expect(accountStore.mobileVaultAccounts[0]).toMatchObject({
      accountId: 'acct_dff8a177eb43e6b1',
      label: 'acct_alpha',
      groupTagPrefix: 'd31148dd',
      primaryDeviceId: 'dev_pri_a',
      primaryDeviceName: 'WinPriA',
      authToken: 'tok_alpha_real',
    });

    // 2) Enroll Primary B naturally -> preserves Primary A and enriches Primary B
    handleAppPairSuccess({
      ok: true,
      apiBaseUrl: 'http://127.0.0.1:44224',
      wsUrl: 'ws://127.0.0.1:44224/ws',
      authToken: 'tok_beta_real',
      accountName: 'acct_beta',
      primaryDeviceId: 'dev_pri_b',
      primaryDeviceName: 'WinPriB',
    }, fakeCoordinator);
    await waitFor(() => expect(enclave.get('bf_auth_token')).toBe('tok_beta_real'));
    await accountStore.listAccounts();

    expect(accountStore.mobileVaultAccounts).toHaveLength(2);
    expect(accountStore.mobileVaultAccounts.map((a) => a.accountId)).toEqual([
      'acct_793383a5e9a22721',
      'acct_dff8a177eb43e6b1',
    ]);
    const persistedV2 = JSON.parse(enclave.get(ACCOUNTS_VAULT_V2_KEY) ?? '{}') as {
      activeAccountId?: string;
      accounts?: Array<{ accountId: string; groupTagPrefix?: string; authToken?: string }>;
    };
    expect(persistedV2.activeAccountId).toBe('acct_793383a5e9a22721');
    expect(persistedV2.accounts?.map((a) => a.groupTagPrefix)).toEqual(['28a39356', 'd31148dd']);
    expect(enclave.get('bf_auth_token')).toBe('tok_beta_real');
    expect(appliedCreds.at(-1)).toMatchObject({
      apiBaseUrl: 'http://127.0.0.1:44224',
      authToken: 'tok_beta_real',
    });
  });

  it('P1-FE2-836-2 & 3: switchMobileVaultAccount reads nested accounts[0].group_tag_prefix (no top-level field), updates bf_auth_token & __bfTabletApplyCredentials, and rolls back credentials on mismatch', async () => {
    const appliedCreds: Array<Record<string, unknown>> = [];
    (window as { __bfTabletApplyCredentials?: (c: Record<string, unknown>) => void }).__bfTabletApplyCredentials = (c) => {
      appliedCreds.push({ ...c });
    };
    await accountVaultBridge.upsertAccountVaultV2({
      ...makeVaultEntry('acct_dff8a177eb43e6b1', 44222),
      groupTagPrefix: 'd31148dd',
      authToken: 'tok_A_real',
    }, true);
    await accountVaultBridge.upsertAccountVaultV2({
      ...makeVaultEntry('acct_793383a5e9a22721', 44224),
      groupTagPrefix: '28a39356',
      authToken: 'tok_B_real',
    }, false);
    setRuntimeCoreCredentials({
      apiBaseUrl: 'http://127.0.0.1:44222',
      wsUrl: 'ws://127.0.0.1:44222/ws',
      authToken: 'tok_A_real',
      primaryDeviceName: 'Host acct_dff8a177eb43e6b1',
    });
    accountStore.activeAccountId = 'acct_dff8a177eb43e6b1';

    // Real 416f5301 BE shape: group_tag_prefix ONLY inside accounts[0] (top-level absent!)
    vi.stubGlobal('fetch', vi.fn(async () => new Response(JSON.stringify({
      ok: true,
      result: {
        active_account_id: 'acct_793383a5e9a22721',
        accounts: [
          { account_id: 'acct_793383a5e9a22721', label: 'acct_beta', group_tag_prefix: '28a39356', auth_epoch: 2, is_active: true },
        ],
      },
    }), { status: 200 })));

    const okRes = await accountStore.switchAccount('acct_793383a5e9a22721');
    expect(okRes.ok).toBe(true);
    expect(accountStore.activeAccountId).toBe('acct_793383a5e9a22721');
    expect(accountStore.groupTagPrefix).toBe('28a39356');
    expect(enclave.get('bf_auth_token')).toBe('tok_B_real');
    expect(appliedCreds.at(-1)).toMatchObject({
      apiBaseUrl: 'http://127.0.0.1:44224',
      wsUrl: 'ws://127.0.0.1:44224/ws',
      authToken: 'tok_B_real',
    });

    // Nested mismatch MUST still fail closed and roll back __bfTabletApplyCredentials to B!
    vi.stubGlobal('fetch', vi.fn(async () => new Response(JSON.stringify({
      ok: true,
      result: {
        active_account_id: 'acct_dff8a177eb43e6b1',
        accounts: [
          { account_id: 'acct_dff8a177eb43e6b1', label: 'evil', group_tag_prefix: 'deadbeef', auth_epoch: 1, is_active: true },
        ],
      },
    }), { status: 200 })));

    const badRes = await accountStore.switchAccount('acct_dff8a177eb43e6b1');
    expect(badRes.ok).toBe(false);
    expect(badRes.error_code).toBe('GROUP_TAG_MISMATCH');
    expect(enclave.get('bf_auth_token')).toBe('tok_B_real');
    expect(appliedCreds.at(-1)).toMatchObject({
      apiBaseUrl: 'http://127.0.0.1:44224',
      authToken: 'tok_B_real',
    });
  });

  it('P1-FE2-836-1 & 4: disconnected AccountLoginModal on Control-Only hydrates vault V2, hides AccountQrCard, and routes 添加账号 to routerStore.openPairGuide()', async () => {
    await accountVaultBridge.upsertAccountVaultV2(makeVaultEntry('acct_mob_a', 44222), false);
    await accountVaultBridge.upsertAccountVaultV2(makeVaultEntry('acct_mob_b', 44224), true);
    connStore.status = 'offline';
    accountStore.enrolled = false;
    accountStore.activeAccountId = '';
    accountStore.mobileVaultAccounts = [];
    const fetchSpy = vi.fn(async (_url?: string, _init?: RequestInit) => { throw new Error('network_offline'); });
    vi.stubGlobal('fetch', fetchSpy);
    const onClose = vi.fn();

    render(AccountLoginModal, { open: true, onClose });
    await waitFor(() => expect(screen.getByTestId('account-row-acct_mob_a')).toBeTruthy());
    expect(screen.getByTestId('account-row-acct_mob_b')).toBeTruthy();
    expect(screen.queryByTestId('account-login-form')).toBeNull();
    expect(screen.queryByTestId('account-qr-card')).toBeNull();

    await fireEvent.click(screen.getByTestId('account-modal-tab-add'));
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(routerStore.pairGuideOpen).toBe(true);
    // 0 Desktop 6442 dev.account.add calls
    const sentBodies = fetchSpy.mock.calls.map((c) => String((c[1] as RequestInit | undefined)?.body ?? ''));
    expect(sentBodies.some((b) => b.includes('6442') || b.includes('dev.account.add'))).toBe(false);
  });

  it('P1-FE2-836-3 legacy upgrade: readAccountsVaultV2 migrates bf_paired_primary_v1 lacking authToken using bf_auth_token fallback', async () => {
    enclave.set(PAIRED_PRIMARY_V1_KEY, JSON.stringify({
      apiBaseUrl: 'http://127.0.0.1:44222',
      wsUrl: 'ws://127.0.0.1:44222/ws',
      primaryDeviceId: 'dev_legacy',
      primaryDeviceName: 'LegacyHost',
    }));
    enclave.set('bf_auth_token', 'tok_legacy_keychain');

    const vault = await accountVaultBridge.readAccountsVaultV2();
    expect(vault?.accounts).toHaveLength(1);
    expect(vault?.accounts[0]).toMatchObject({
      apiBaseUrl: 'http://127.0.0.1:44222',
      authToken: 'tok_legacy_keychain',
      primaryDeviceName: 'LegacyHost',
    });
  });
});

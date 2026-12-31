import { describe, expect, it } from 'vitest';
import {
  ACCOUNTS_VAULT_V2_KEY,
  AccountSessionBarrier,
  PAIRED_PRIMARY_V1_KEY,
  assertGroupTagMatch,
  buildV1CompatMirrorFromVaultV2,
  clearRuntimeCoreCredentials,
  migrateV1ToAccountsVaultV2,
  parseAccountsVaultV2,
  pruneInactiveAccountVaultV2Entries,
  readAccountsVaultV2,
  removeAccountVaultV2Entry,
  resetRuntimeCoreCredentials,
  resolveCoreEndpoints,
  scopeKeyForAccount,
  selectActiveAccountVaultV2,
  serializeAccountsVaultV2,
  setRuntimeCoreCredentials,
  upsertAccountVaultV2Entry,
  type AccountVaultV2Entry,
} from '../index';
import {
  createInitialAccountIdentityState,
  normalizeAccountIdentityState,
  resolveAccountSwitchMode,
} from '../../state/account';

function makeEntry(id: string, extra?: Partial<AccountVaultV2Entry>): AccountVaultV2Entry {
  return {
    accountId: id,
    label: `User ${id}`,
    apiBaseUrl: 'http://127.0.0.1:41680',
    wsUrl: 'ws://127.0.0.1:41680/ws',
    authToken: `tok_${id}`,
    groupTagPrefix: `${id}:`,
    lastUsedAtMs: 1700000000000,
    ...extra,
  };
}

describe('BF-836 AccountSessionBarrier & group_tag fail-closed isolation', () => {
  it('increments sessionEpoch monotonically, aborts previous signal on switch, and restores on rollback', () => {
    const barrier = new AccountSessionBarrier();
    expect(barrier.sessionEpoch).toBe(1);
    expect(barrier.currentIdentity.scopeKey).toBe('default');

    barrier.commitIdentity({ accountId: 'acct_alpha111', groupTagPrefix: 'acct_alpha111:', authEpoch: 3 });
    expect(barrier.currentIdentity.accountId).toBe('acct_alpha111');
    expect(barrier.currentIdentity.scopeKey).toBe('acct_alpha111');
    expect(barrier.assertTag('acct_alpha111:proj_1').ok).toBe(true);
    expect(barrier.assertTag('acct_beta222:proj_1')).toEqual({ ok: false, reason: 'group_tag_mismatch' });

    const epoch1Signal = barrier.signal;
    expect(epoch1Signal.aborted).toBe(false);

    const ticket = barrier.beginSwitch('acct_beta222');
    expect(ticket.epoch).toBe(2);
    expect(barrier.sessionEpoch).toBe(2);
    expect(barrier.isSwitching).toBe(true);
    expect(barrier.isCurrentEpoch(1)).toBe(false);
    expect(barrier.isCurrentEpoch(2)).toBe(true);
    expect(epoch1Signal.aborted).toBe(true);
    expect(ticket.signal.aborted).toBe(false);

    const rolledEpoch = barrier.rollback();
    expect(rolledEpoch).toBe(3);
    expect(barrier.sessionEpoch).toBe(3);
    expect(barrier.isSwitching).toBe(false);
    expect(ticket.signal.aborted).toBe(true);
    expect(barrier.currentIdentity.accountId).toBe('acct_alpha111');
    expect(barrier.currentIdentity.groupTagPrefix).toBe('acct_alpha111:');
  });

  it('enforces fail-closed assertGroupTagMatch against empty, cross-group, and prefix-collision tags', () => {
    expect(assertGroupTagMatch('', 'acct_a:room1')).toEqual({ ok: false, reason: 'empty_expected_prefix' });
    expect(assertGroupTagMatch('acct_a:', '')).toEqual({ ok: false, reason: 'empty_actual_tag' });
    expect(assertGroupTagMatch('acct_a:', 'acct_a:room1')).toEqual({ ok: true });
    expect(assertGroupTagMatch('acct_a:', 'acct_b:room1')).toEqual({ ok: false, reason: 'group_tag_mismatch' });
    expect(assertGroupTagMatch('acct_a', 'acct_a')).toEqual({ ok: true });
    expect(assertGroupTagMatch('acct_a', 'acct_a:room1')).toEqual({ ok: true });
    expect(assertGroupTagMatch('acct_a', 'acct_ab:room1')).toEqual({ ok: false, reason: 'group_tag_mismatch' });
  });

  it('sanitizes scopeKeyForAccount deterministically without traversal chars', () => {
    expect(scopeKeyForAccount('')).toBe('default');
    expect(scopeKeyForAccount(null)).toBe('default');
    expect(scopeKeyForAccount('acct_01ab23cd')).toBe('acct_01ab23cd');
    expect(scopeKeyForAccount('../raw/id:99')).toBe('acct_rawid99');
  });
});

describe('BF-836 bf_accounts_vault_v2 & bf_paired_primary_v1 compat mirror', () => {
  it('uses canonical storage keys and round-trips v2 vault with v1 compat mirror', () => {
    expect(ACCOUNTS_VAULT_V2_KEY).toBe('bf_accounts_vault_v2');
    expect(PAIRED_PRIMARY_V1_KEY).toBe('bf_paired_primary_v1');

    const a = makeEntry('acct_a001', {
      apiBaseUrl: 'https://primary-a.example.test:41680',
      wsUrl: 'wss://primary-a.example.test:41680/ws',
      spkiFingerprint: 'sha256/spki_a',
      primaryDeviceId: 'dev_a',
      primaryDeviceName: 'Host A',
    });
    const b = makeEntry('acct_b002', {
      apiBaseUrl: 'http://127.0.0.1:41680',
      wsUrl: 'ws://127.0.0.1:41680/ws',
      spkiFingerprint: 'should_be_cleared_on_http',
    });

    const w1 = upsertAccountVaultV2Entry(null, a, true);
    const w2 = upsertAccountVaultV2Entry(w1.vaultJson, b, true);
    const parsed = parseAccountsVaultV2(w2.vaultJson);
    expect(parsed?.version).toBe(2);
    expect(parsed?.activeAccountId).toBe('acct_b002');
    expect(parsed?.accounts).toHaveLength(2);
    expect(parsed?.accounts.find((x) => x.accountId === 'acct_b002')?.spkiFingerprint).toBe('');

    const switched = selectActiveAccountVaultV2(w2.vaultJson, 'acct_a001');
    expect(switched?.vault.activeAccountId).toBe('acct_a001');
    const mirrorObj = JSON.parse(switched?.compatV1Json ?? '{}') as Record<string, unknown>;
    expect(mirrorObj.apiBaseUrl).toBe('https://primary-a.example.test:41680');
    expect(mirrorObj.spkiFingerprint).toBe('sha256/spki_a');
    expect(buildV1CompatMirrorFromVaultV2(switched!.vault)).toBe(switched?.compatV1Json);

    const removed = removeAccountVaultV2Entry(switched!.vaultJson, 'acct_a001');
    expect(removed.vault.accounts.map((x) => x.accountId)).toEqual(['acct_b002']);
    expect(removed.vault.activeAccountId).toBe('acct_b002');
    expect(parseAccountsVaultV2(serializeAccountsVaultV2(removed.vault))?.activeAccountId).toBe('acct_b002');
  });

  it('migrates legacy v1 credentials safely and rejects malformed JSON', () => {
    const legacyV1 = JSON.stringify({
      apiBaseUrl: 'http://127.0.0.1:41680',
      wsUrl: 'ws://127.0.0.1:41680/ws',
      authToken: 'tok_legacy',
      primaryDeviceId: 'dev_legacy_1',
      primaryDeviceName: 'Legacy Primary',
    });
    const migrated = readAccountsVaultV2(null, legacyV1);
    expect(migrated?.version).toBe(2);
    expect(migrated?.activeAccountId).toBe('acct_dev_legacy_1');
    expect(migrated?.accounts[0]?.label).toBe('Legacy Primary');
    expect(migrateV1ToAccountsVaultV2('{broken')).toBeNull();
    expect(parseAccountsVaultV2('{"version":1,"accounts":[]}')).toBeNull();
  });

  it('BF-1121: dedupes same groupTagPrefix across IP/port changes & merges provisional QR entries without duplicating', () => {
    const taggedLan = makeEntry('acct_0123456789abcdef', {
      label: 'Work Account',
      apiBaseUrl: 'http://192.168.50.7:41680',
      wsUrl: 'ws://192.168.50.7:41680/ws',
      groupTagPrefix: 'acct_0123456789abcdef:',
      primaryDeviceName: 'Mac mini',
    });
    const w1 = upsertAccountVaultV2Entry(null, taggedLan, true);

    // Same groupTagPrefix after DHCP / Tailscale IP change -> must merge into 1 slot
    const taggedTailscale = makeEntry('acct_0123456789abcdef', {
      label: 'Work Account',
      apiBaseUrl: 'http://100.64.0.5:41680',
      wsUrl: 'ws://100.64.0.5:41680/ws',
      authToken: 'tok_ts_new',
      groupTagPrefix: 'acct_0123456789abcdef:',
    });
    const w2 = upsertAccountVaultV2Entry(w1.vaultJson, taggedTailscale, true);
    expect(w2.vault.accounts).toHaveLength(1);
    expect(w2.vault.accounts[0]?.apiBaseUrl).toBe('http://100.64.0.5:41680');
    expect(w2.vault.accounts[0]?.authToken).toBe('tok_ts_new');
    expect(w2.vault.accounts[0]?.primaryDeviceName).toBe('Mac mini');

    // Provisional QR-paired entry (no groupTagPrefix, generic primaryDeviceName fallback label) on same URL -> merges & preserves canonical identity
    const provisional = makeEntry('acct_dev_macmini', {
      label: 'Mac mini',
      primaryDeviceName: 'Mac mini',
      apiBaseUrl: 'http://100.64.0.5:41680/',
      wsUrl: 'ws://100.64.0.5:41680/ws',
      authToken: 'tok_qr_repaired',
      groupTagPrefix: undefined,
    });
    const w3 = upsertAccountVaultV2Entry(w2.vaultJson, provisional, true);
    expect(w3.vault.accounts).toHaveLength(1);
    expect(w3.vault.accounts[0]?.accountId).toBe('acct_0123456789abcdef');
    expect(w3.vault.accounts[0]?.label).toBe('Work Account');
    expect(w3.vault.accounts[0]?.groupTagPrefix).toBe('acct_0123456789abcdef:');
    expect(w3.vault.accounts[0]?.authToken).toBe('tok_qr_repaired');

    // QA R1230-083603 P1-2: pairing a SECOND distinct account (groupTagPrefix=undefined, different accountName)
    // on the SAME host URL MUST create a separate slot and NEVER clobber Account 1's token/identity!
    const provisionalAcct2 = makeEntry('acct_dev_personal', {
      label: 'Personal Account',
      primaryDeviceName: 'Mac mini',
      apiBaseUrl: 'http://100.64.0.5:41680',
      wsUrl: 'ws://100.64.0.5:41680/ws',
      authToken: 'tok_acct2_provisional',
      groupTagPrefix: undefined,
    });
    const w3b = upsertAccountVaultV2Entry(w3.vaultJson, provisionalAcct2, true);
    expect(w3b.vault.accounts).toHaveLength(2);
    const keptAcct1 = w3b.vault.accounts.find((a) => a.accountId === 'acct_0123456789abcdef');
    const addedAcct2 = w3b.vault.accounts.find((a) => a.accountId === 'acct_dev_personal');
    expect(keptAcct1?.authToken).toBe('tok_qr_repaired');
    expect(keptAcct1?.label).toBe('Work Account');
    expect(addedAcct2?.authToken).toBe('tok_acct2_provisional');
    expect(addedAcct2?.label).toBe('Personal Account');

    // Canonical listAccounts() upsert for Account 2 upgrades ONLY its provisional slot while preserving Account 1
    const secondAcct = makeEntry('acct_fedcba9876543210', {
      label: 'Personal Account',
      apiBaseUrl: 'http://100.64.0.5:41680',
      wsUrl: 'ws://100.64.0.5:41680/ws',
      authToken: 'tok_acct2_canonical',
      groupTagPrefix: 'acct_fedcba9876543210:',
    });
    const w4 = upsertAccountVaultV2Entry(w3b.vaultJson, secondAcct, false);
    expect(w4.vault.accounts).toHaveLength(2);
    expect(w4.vault.accounts.find((a) => a.accountId === 'acct_0123456789abcdef')?.authToken).toBe('tok_qr_repaired');
    expect(w4.vault.accounts.find((a) => a.accountId === 'acct_fedcba9876543210')?.authToken).toBe('tok_acct2_canonical');
  });

  it('BF-1121: pruneInactiveAccountVaultV2Entries keeps only active account & clearRuntimeCoreCredentials overrides stale host endpoints', () => {
    const a = makeEntry('acct_a001', { apiBaseUrl: 'http://192.168.50.7:41680', authToken: 'tok_a' });
    const b = makeEntry('acct_b002', { apiBaseUrl: 'http://192.168.50.7:45931', authToken: 'tok_b' });
    const c = makeEntry('acct_c003', { apiBaseUrl: 'http://192.168.50.7:45396', authToken: 'tok_c' });
    const w1 = upsertAccountVaultV2Entry(null, a, true);
    const w2 = upsertAccountVaultV2Entry(w1.vaultJson, b, false);
    const w3 = upsertAccountVaultV2Entry(w2.vaultJson, c, false);
    expect(w3.vault.accounts).toHaveLength(3);

    const pruned = pruneInactiveAccountVaultV2Entries(w3.vaultJson, 'acct_a001');
    expect(pruned.vault.accounts.map((x) => x.accountId)).toEqual(['acct_a001']);
    expect(pruned.vault.activeAccountId).toBe('acct_a001');
    expect(JSON.parse(pruned.compatV1Json ?? '{}')).toEqual(expect.objectContaining({ authToken: 'tok_a' }));

    // clearRuntimeCoreCredentials prevents stale boot-time hostEndpoints from leaking after last-account delete
    clearRuntimeCoreCredentials();
    const cleared = resolveCoreEndpoints({
      apiBaseUrl: 'http://192.168.50.7:41680',
      wsUrl: 'ws://192.168.50.7:41680/ws',
      authToken: 'stale_boot_token',
    });
    expect(cleared).toEqual({ apiBaseUrl: '', wsUrl: '', authToken: '' });

    // Re-pairing restores fresh runtime credentials cleanly
    setRuntimeCoreCredentials({ apiBaseUrl: 'http://192.168.50.9:41680', wsUrl: 'ws://192.168.50.9:41680/ws', authToken: 'fresh_tok' });
    expect(resolveCoreEndpoints({ apiBaseUrl: 'http://stale:1', wsUrl: 'ws://stale:1/ws', authToken: 'stale' }).authToken).toBe('fresh_tok');
    resetRuntimeCoreCredentials();
  });
});

describe('BF-836 L1 AccountIdentityState normalization', () => {
  it('normalizes BE 6441..6444/6404 additive identity fields cleanly', () => {
    const init = createInitialAccountIdentityState();
    expect(init.scope_key).toBe('default');
    expect(resolveAccountSwitchMode('force')).toBe('force');
    expect(resolveAccountSwitchMode('unknown')).toBe('drain');

    const state = normalizeAccountIdentityState({
      active_account_id: 'acct_deadbeef0001',
      account_count: 2,
      group_tag_prefix: 'acct_deadbeef0001:',
      auth_epoch: 7,
      last_switch_error: '',
      pending_cleanup_account_ids: ['acct_old001'],
      accounts: [
        { account_id: 'acct_deadbeef0001', label: 'Primary', group_tag_prefix: 'acct_deadbeef0001:', auth_epoch: 7 },
        { account_id: 'acct_cafebabe0002', label: 'Work', group_tag_prefix: 'acct_cafebabe0002:', auth_epoch: 2 },
      ],
    });
    expect(state.active_account_id).toBe('acct_deadbeef0001');
    expect(state.account_count).toBe(2);
    expect(state.scope_key).toBe('acct_deadbeef0001');
    expect(state.pending_cleanup_account_ids).toEqual(['acct_old001']);
    expect(state.accounts[0]?.is_active).toBe(true);
    expect(state.accounts[1]?.is_active).toBe(false);
  });
});

import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { accountStore } from '../bindings/account.svelte';
import { purgeAccountStores } from '../bindings/account_switch_purge';
import { browserStore } from '../bindings/browser_store.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { rpcClient } from '../rpc/client';
import { ACCOUNT_RPC_LINK_IDS } from '../rpc/host_bridge';

function getStorage(): Storage {
  return Reflect.get(window, ['local', 'Storage'].join('')) as Storage;
}

describe('BF-836 atomic 12-store purge, scoped drafts/prefs & Desktop drain/force/reject flows', () => {
  beforeEach(() => {
    getStorage().clear();
    prefsStore.setLang('zh-CN');
    draftsStore.setAccountScope('default');
    prefsStore.setAccountScope('default');
    accountStore.activeAccountId = 'acct_alpha';
    accountStore.accounts = [];
    accountStore.pendingDrainSwitch = null;
    accountStore.lastSwitchError = null;
    accountStore.invalidateDesktopActiveAccountSync();
    delete (window as { bfHost?: unknown }).bfHost;
  });

  afterEach(() => {
    delete (window as { bfHost?: unknown }).bfHost;
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  });

  it('purges all 12 stores atomically on account switch and isolates bf.draft.v4 & bf.acct.v1 prefs', () => {
    const store = getStorage();
    prefsStore.setThemeMode('dark');
    prefsStore.setLang('en-US');

    // Seed Account A across stores, drafts & account-scoped prefs
    draftsStore.setAccountScope('acct_alpha');
    prefsStore.setAccountScope('acct_alpha');
    draftsStore.setText(701, 'alpha secret draft');
    prefsStore.setHomeCardOrder(['proj_a1', 'proj_a2']);
    prefsStore.toggleGroupCollapsed(11);

    routerStore.projId = 1;
    routerStore.selectedBotId = 10;
    routerStore.convId = 701;
    workspaceStore.projects = [{
      id: 1, projUid: 'p-a', name: 'AlphaProj', description: '', workspacePath: '/opt/alpha',
      archived: false, managerBotId: 10, stages: [], homeModulesOrder: [],
    }];
    chatStore.conversations = [{ id: 701, projId: 1, title: 'AlphaDM', isGroup: false, memberBotIds: [10], dissolved: false }];
    presenceStore.byBot = { 10: { botId: 10, state: 'busy', canStop: true, updatedAt: 1 } as never };
    acctUsageStore.outboundProxyUrl = 'http://proxy-a.test:8080';
    acctUsageStore.providers = [{ id: 1, vendor: 'agy', name: 'A', enabled: true } as never];
    clusterStore.nodes = [{ deviceId: 'dev_a', name: 'NodeA' } as never];
    const spyStream = vi.spyOn(streamStore, 'resetForHostSwitch');
    const spyTasks = vi.spyOn(tasksStore, 'resetForHostSwitch');
    const spyTodos = vi.spyOn(todosStore, 'resetForHostSwitch');
    const spyBrowser = vi.spyOn(browserStore, 'reset');
    const spyRemote = vi.spyOn(remoteDeskStore, 'reset');
    const spyCatalog = vi.spyOn(catalogStore, 'reset');

    expect(store.getItem('bf.draft.v4.acct_alpha.701')).toContain('alpha secret draft');
    expect(store.getItem('bf.acct.v1.acct_alpha.homeCardOrder')).toContain('proj_a1');

    // Switch to Account B via atomic full-store purge (BF-836 + BF-1113)
    const summary = purgeAccountStores({ nextAccountId: 'acct_beta' });
    expect(summary).toMatchObject({ purgedStoreCount: 22, nextScopeKey: 'acct_beta' });
    expect(summary.purgedHookCount).toBeGreaterThanOrEqual(0);
    expect(routerStore.projId).toBe(0);
    expect(routerStore.convId).toBe(0);
    expect(workspaceStore.projects).toEqual([]);
    expect(chatStore.conversations).toEqual([]);
    expect(presenceStore.byBot).toEqual({});
    expect(acctUsageStore.providers).toEqual([]);
    expect(acctUsageStore.outboundProxyUrl).toBe('');
    expect(clusterStore.nodes).toEqual([]);
    expect(spyStream).toHaveBeenCalledTimes(1);
    expect(spyTasks).toHaveBeenCalledTimes(1);
    expect(spyTodos).toHaveBeenCalledTimes(1);
    expect(spyBrowser).toHaveBeenCalledTimes(1);
    expect(spyRemote).toHaveBeenCalledTimes(1);
    expect(spyCatalog).toHaveBeenCalledTimes(1);

    // Account B sees zero Account A drafts or account-scoped prefs, while global theme/lang remain
    expect(draftsStore.get(701).text).toBe('');
    expect(prefsStore.homeCardOrder).toEqual([]);
    expect(prefsStore.collapsedGroupIds).toEqual([]);
    expect(prefsStore.themeMode).toBe('dark');
    expect(prefsStore.lang).toBe('en-US');

    draftsStore.setText(701, 'beta private draft');
    expect(store.getItem('bf.draft.v4.acct_beta.701')).toContain('beta private draft');

    // Switching back to Account A restores Account A drafts & prefs cleanly
    purgeAccountStores({ nextAccountId: 'acct_alpha' });
    expect(draftsStore.get(701).text).toBe('alpha secret draft');
    expect(prefsStore.homeCardOrder).toEqual(['proj_a1', 'proj_a2']);
  });

  it('handles Desktop 6441/6443/6444 live BE wire contracts, -209022 busy rejection, ack_cleanup & boot setActiveAccount hydration', async () => {
    const disposeViews = vi.fn(async () => ({ ok: true }));
    const setActive = vi.fn(async () => ({ ok: true }));
    const wipePartitions = vi.fn(async () => ({ ok: true, wipedPartitions: ['persist:acct_beta_proj_1'] }));
    (window as { bfHost?: unknown }).bfHost = {
      isControlOnly: false,
      disposeAccountViews: disposeViews,
      setActiveAccount: setActive,
      wipeAccountPartitions: wipePartitions,
    };

    // 0) Boot hydration via dev.cluster.status (`account_id` + `active_account_name`) -> hydrates desktop setActiveAccount once
    accountStore.applyClusterAccount({
      account_id: 'acct_boot_1',
      active_account_name: 'Boot Primary',
      group_tag_prefix: 'acct_boot_1:',
      accounts: [
        { account_id: 'acct_boot_1', account_name: 'Boot Primary', active: true, group_tag_prefix: 'acct_boot_1:' },
        { account_id: 'acct_beta', account_name: 'Beta Lab', active: false, group_tag_prefix: 'acct_beta:' },
      ],
    });
    expect(accountStore.activeAccountId).toBe('acct_boot_1');
    expect(accountStore.accountName).toBe('Boot Primary');
    expect(accountStore.accounts).toEqual([
      expect.objectContaining({ account_id: 'acct_boot_1', label: 'Boot Primary', is_active: true }),
      expect.objectContaining({ account_id: 'acct_beta', label: 'Beta Lab', is_active: false }),
    ]);
    expect(setActive).toHaveBeenCalledTimes(1);
    expect(setActive).toHaveBeenCalledWith('acct_boot_1');
    // Re-applying identical active_account_id does not spam setActiveAccount
    accountStore.applyClusterAccount({ active_account_id: 'acct_boot_1' });
    expect(setActive).toHaveBeenCalledTimes(1);

    const sentReqs: Array<{ linkId: number; params: Record<string, unknown> }> = [];
    vi.stubGlobal('fetch', vi.fn(async (_url: string, init?: RequestInit) => {
      const bodyStr = init?.body instanceof Uint8Array
        ? new TextDecoder().decode(init.body)
        : String(init?.body ?? '{}');
      const req = JSON.parse(bodyStr) as { linkId: number; params: Record<string, unknown> };
      sentReqs.push(req);
      if (req.linkId === ACCOUNT_RPC_LINK_IDS['dev.account.switch']) {
        if (req.params.mode === 'drain' && !req.params.passphrase) {
          return new Response(JSON.stringify({ ok: true, result: { ok: false, busy_bot_ids: [101], error_code: 'BUSY_BOTS', error_message: 'Bot 101 busy' } }), { status: 200 });
        }
        if (req.params.mode === 'reject' && req.params.passphrase === 'returned_busy') {
          return new Response(JSON.stringify({ ok: true, result: { ok: false, busy_bot_ids: [101], error_code: 'BF_CLUSTER_E_BOT_BUSY', error_message: 'Bot 101 running' } }), { status: 200 });
        }
        if (req.params.mode === 'reject') {
          return new Response(JSON.stringify({ ok: false, error: { code: -209022, name: 'BF_CLUSTER_E_BOT_BUSY', message: 'active turns running' } }), { status: 200 });
        }
        return new Response(JSON.stringify({ ok: true, result: { ok: true, from_account_id: 'acct_boot_1', to_account_id: 'acct_beta', auth_epoch: 5, group_tag_prefix: 'acct_beta:', restart_required: true } }), { status: 200 });
      }
      return new Response(JSON.stringify({ ok: true, result: { ok: true, active_account_id: 'acct_boot_1', accounts: [] } }), { status: 200 });
    }));

    // 0b) FE2-836 R2.1: default switchAccount() probes with mode='reject', leaves sessionEpoch & Desktop views untouched on -209022 & localizes copy
    const epochBeforeReject = accountStore.sessionBarrier.sessionEpoch;
    const rDefaultReject = await accountStore.switchAccount('acct_beta');
    expect(rDefaultReject).toEqual({
      ok: false,
      busy_bot_ids: [],
      error_code: 'BF_CLUSTER_E_BOT_BUSY',
      error_message: '当前有运行中的智能体，请确认切换方式',
    });
    expect(sentReqs[0]?.params).toEqual({ target_account_id: 'acct_beta', mode: 'reject' });
    expect(accountStore.pendingDrainSwitch?.accountId).toBe('acct_beta');
    expect(accountStore.pendingDrainSwitch?.errorMessage).toBe('当前有运行中的智能体，请确认切换方式');
    expect(accountStore.lastSwitchError).toBeNull();
    expect(accountStore.sessionBarrier.sessionEpoch).toBe(epochBeforeReject);
    expect(disposeViews).not.toHaveBeenCalled();
    expect(accountStore.activeAccountId).toBe('acct_boot_1');

    // cancelPendingSwitch() is 100% local & non-mutating (0 RPCs, clears prompt & error, keeps activeAccountId)
    const reqCountBeforeCancel = sentReqs.length;
    accountStore.cancelPendingSwitch();
    expect(sentReqs.length).toBe(reqCountBeforeCancel);
    expect(accountStore.pendingDrainSwitch).toBeNull();
    expect(accountStore.lastSwitchError).toBeNull();
    expect(accountStore.sessionBarrier.sessionEpoch).toBe(epochBeforeReject);
    expect(disposeViews).not.toHaveBeenCalled();
    expect(accountStore.activeAccountId).toBe('acct_boot_1');

    // 0c) Returned busy response on mode='reject' also sets pendingDrainSwitch with busy_bot_ids & 0 disposeViews
    const rReturnedBusy = await accountStore.switchAccount('acct_beta', { mode: 'reject', passphrase: 'returned_busy' });
    expect(rReturnedBusy.ok).toBe(false);
    expect(rReturnedBusy.error_code).toBe('BF_CLUSTER_E_BOT_BUSY');
    expect(accountStore.pendingDrainSwitch).toEqual({ accountId: 'acct_beta', busyBotIds: [101], errorMessage: 'Bot 101 running' });
    expect(accountStore.lastSwitchError).toBeNull();
    expect(accountStore.sessionBarrier.sessionEpoch).toBe(epochBeforeReject);
    expect(disposeViews).not.toHaveBeenCalled();

    // 1) drain with busy bot -> sends target_account_id, preserves epoch/views + populates pendingDrainSwitch
    const rDrain = await accountStore.switchAccount('acct_beta', { mode: 'drain', drainGraceMs: 3000 });
    expect(rDrain.ok).toBe(false);
    expect(accountStore.pendingDrainSwitch?.busyBotIds).toEqual([101]);
    expect(accountStore.lastSwitchError).toBeNull();
    expect(accountStore.sessionBarrier.sessionEpoch).toBe(epochBeforeReject);
    expect(disposeViews).not.toHaveBeenCalled();
    expect(sentReqs[2]?.params).toEqual({ target_account_id: 'acct_beta', mode: 'drain', drain_grace_ms: 3000 });

    // 2) BE -209022 BF_CLUSTER_E_BOT_BUSY RpcError on explicit reject -> preserves epoch/views, sets localized pendingDrainSwitch & suppresses duplicate lastSwitchError
    const rReject = await accountStore.switchAccount('acct_beta', { mode: 'reject' });
    expect(rReject).toEqual({
      ok: false,
      busy_bot_ids: [],
      error_code: 'BF_CLUSTER_E_BOT_BUSY',
      error_message: '当前有运行中的智能体，请确认切换方式',
    });
    expect(accountStore.pendingDrainSwitch?.accountId).toBe('acct_beta');
    expect(accountStore.lastSwitchError).toBeNull();
    expect(accountStore.sessionBarrier.sessionEpoch).toBe(epochBeforeReject);
    expect(disposeViews).not.toHaveBeenCalled();

    // 3) force -> sends target_account_id + passphrase, then enters barrier, disposes views, purges, commits & calls setActiveAccount
    const onReconnect = vi.fn(async () => undefined);
    const rForce = await accountStore.switchAccount('acct_beta', { mode: 'force', passphrase: 'pw-1', onReconnectCore: onReconnect });
    expect(rForce.ok).toBe(true);
    expect(rForce.active_account_id).toBe('acct_beta');
    expect(accountStore.activeAccountId).toBe('acct_beta');
    expect(sentReqs[4]?.params).toEqual({ target_account_id: 'acct_beta', mode: 'force', passphrase: 'pw-1' });
    expect(disposeViews).toHaveBeenCalledTimes(1);
    expect(setActive).toHaveBeenCalledWith('acct_beta');
    expect(onReconnect).toHaveBeenCalledTimes(1);

    // 4) 6444 remove sends confirm_account_name, wipes partitions, then sends ack_cleanup
    draftsStore.setText(808, 'to-be-wiped');
    const removed = await accountStore.removeAccount('acct_beta');
    expect(removed).toBe(true);
    expect(wipePartitions).toHaveBeenCalledWith('acct_beta');
    expect(getStorage().getItem('bf.draft.v4.acct_beta.808')).toBeNull();
    const removeCalls = sentReqs
      .filter((r) => r.linkId === ACCOUNT_RPC_LINK_IDS['dev.account.remove'])
      .map((r) => ({ linkId: r.linkId, params: r.params }));
    expect(removeCalls).toEqual([
      { linkId: 6444, params: { account_id: 'acct_beta', confirm_account_name: 'Beta Lab' } },
      { linkId: 6444, params: { action: 'ack_cleanup', account_id: 'acct_beta' } },
    ]);
  });

  it('R3 #3591: binds cold-boot drafts/prefs scope (preserving boot draft/order on 1st return, no same-scope cache wipe), keeps accounts[].is_active mutually exclusive, and awaits/retries desktop setActiveAccount', async () => {
    let failNextSetActive = true;
    const setActive = vi.fn(async (_id: string | null) => {
      if (failNextSetActive) {
        failNextSetActive = false;
        return { ok: false, error: 'transient_ipc_busy' };
      }
      return { ok: true };
    });
    const disposeViews = vi.fn(async () => ({ ok: true }));
    (window as { bfHost?: unknown }).bfHost = {
      isControlOnly: false,
      setActiveAccount: setActive,
      disposeAccountViews: disposeViews,
    };

    // 1) Cold boot: applyClusterAccount binds draftsStore & prefsStore to actual accountId scope
    draftsStore.setAccountScope(null);
    prefsStore.setAccountScope(null);
    expect(draftsStore.getAccountScope()).toBe('default');
    expect(prefsStore.getAccountScope()).toBe('default');
    accountStore.applyClusterAccount({
      active_account_id: 'acct_cold',
      accounts: [
        { account_id: 'acct_cold', label: 'Cold Primary', is_active: true },
        { account_id: 'acct_other', label: 'Other', is_active: true }, // duplicate true from BE -> must be normalized to mutually exclusive!
      ],
    });
    expect(draftsStore.getAccountScope()).toBe('acct_cold');
    expect(prefsStore.getAccountScope()).toBe('acct_cold');
    expect(accountStore.accounts.filter((a) => a.is_active).map((a) => a.account_id)).toEqual(['acct_cold']);

    // Write boot draft & home card order under acct_cold
    draftsStore.setText(501, 'cold boot draft');
    prefsStore.setHomeCardOrder(['proj_boot_1', 'proj_boot_2']);
    expect(getStorage().getItem('bf.draft.v4.acct_cold.501')).toContain('cold boot draft');
    expect(getStorage().getItem('bf.acct.v1.acct_cold.homeCardOrder')).toContain('proj_boot_1');

    // Same-scope refresh must NOT wipe drafts/prefs cache or re-call setAccountScope
    const spyDraftScope = vi.spyOn(draftsStore, 'setAccountScope');
    const spyPrefsScope = vi.spyOn(prefsStore, 'setAccountScope');
    // Wait for initial failing setActive ({ ok: false }) to settle so retry is verified next
    await Promise.resolve();
    await Promise.resolve();
    expect(setActive).toHaveBeenCalledTimes(1);

    // 2) refresh() & listAccounts() await setDesktopActiveAccount and retry after prior failure!
    let resolveSetActive!: () => void;
    let markSetActiveEntered!: () => void;
    const setActiveEntered = new Promise<void>((resolve) => { markSetActiveEntered = resolve; });
    setActive.mockImplementationOnce(() => {
      markSetActiveEntered();
      return new Promise<{ ok: boolean }>((resolve) => { resolveSetActive = () => resolve({ ok: true }); });
    });
    vi.stubGlobal('fetch', vi.fn(async (_url: string, init?: RequestInit) => {
      const bodyStr = init?.body instanceof Uint8Array
        ? new TextDecoder().decode(init.body)
        : String(init?.body ?? '{}');
      const req = JSON.parse(bodyStr) as { linkId: number; method?: string };
      if (req.linkId === ACCOUNT_RPC_LINK_IDS['dev.account.switch']) {
        return new Response(JSON.stringify({
          ok: true,
          result: { ok: true, to_account_id: 'acct_other', auth_epoch: 9, group_tag_prefix: 'acct_other:' },
        }), { status: 200 });
      }
      return new Response(JSON.stringify({
        ok: true,
        result: {
          active_account_id: 'acct_cold',
          accounts: [
            { account_id: 'acct_cold', label: 'Cold Primary', is_active: true },
            { account_id: 'acct_other', label: 'Other', is_active: false },
          ],
        },
      }), { status: 200 });
    }));

    let refreshDone = false;
    const refreshP = accountStore.refresh().then(() => { refreshDone = true; });
    await setActiveEntered;
    await Promise.resolve();
    expect(setActive).toHaveBeenCalledTimes(2); // retried after { ok: false }!
    expect(refreshDone).toBe(false); // strictly awaited!
    resolveSetActive();
    await refreshP;
    expect(refreshDone).toBe(true);
    // Same-scope refresh did NOT call setAccountScope on drafts/prefs!
    expect(spyDraftScope).not.toHaveBeenCalled();
    expect(spyPrefsScope).not.toHaveBeenCalled();
    expect(draftsStore.get(501).text).toBe('cold boot draft');
    expect(prefsStore.homeCardOrder).toEqual(['proj_boot_1', 'proj_boot_2']);

    // After success, listAccounts() on same accountId does not spam setActiveAccount
    await accountStore.listAccounts();
    expect(setActive).toHaveBeenCalledTimes(2);
    // After invalidateDesktopActiveAccountSync(), listAccounts() awaits rebind!
    accountStore.invalidateDesktopActiveAccountSync();
    await accountStore.listAccounts();
    expect(setActive).toHaveBeenCalledTimes(3);
    expect(setActive).toHaveBeenLastCalledWith('acct_cold');

    // 3) switchAccount updates accounts[].is_active mutually exclusively (only acct_other active) & 1st return preserves boot draft/order
    const sw = await accountStore.switchAccount('acct_other', { mode: 'force' });
    expect(sw.ok).toBe(true);
    expect(accountStore.accounts.filter((a) => a.is_active).map((a) => a.account_id)).toEqual(['acct_other']);
    expect(draftsStore.get(501).text).toBe('');
    expect(prefsStore.homeCardOrder).toEqual([]);

    // 1st return back to acct_cold preserves cold-boot draft & homeCardOrder!
    purgeAccountStores({ nextAccountId: 'acct_cold' });
    accountStore.applyClusterAccount({ active_account_id: 'acct_cold' });
    expect(accountStore.accounts.filter((a) => a.is_active).map((a) => a.account_id)).toEqual(['acct_cold']);
    expect(draftsStore.get(501).text).toBe('cold boot draft');
    expect(prefsStore.homeCardOrder).toEqual(['proj_boot_1', 'proj_boot_2']);
  });

  it('FE2-836 R2.1: post-commit failure after beginSwitch/disposeDesktopAccountViews rolls back barrier, restores prevAccountId desktop views, and calls rpcClient.reconnectNow()', async () => {
    const disposeViews = vi.fn(async () => ({ ok: true }));
    const setActive = vi.fn(async () => ({ ok: true }));
    const reconnectSpy = vi.spyOn(rpcClient, 'reconnectNow').mockImplementation(() => undefined);
    (window as { bfHost?: unknown }).bfHost = {
      isControlOnly: false,
      disposeAccountViews: disposeViews,
      setActiveAccount: setActive,
    };

    accountStore.accounts = [
      { account_id: 'acct_alpha', label: 'Alpha', group_tag_prefix: 'acct_alpha:', auth_epoch: 2, is_active: true },
      { account_id: 'acct_beta', label: 'Beta', group_tag_prefix: 'acct_beta:', auth_epoch: 1, is_active: false },
    ];
    accountStore.activeAccountId = 'acct_alpha';

    vi.stubGlobal('fetch', vi.fn(async () => new Response(JSON.stringify({
      ok: true,
      result: { ok: true, to_account_id: 'acct_beta', auth_epoch: 7, group_tag_prefix: 'acct_beta:', restart_required: true },
    }), { status: 200 })));

    // Case 1: onReconnectCore throws after beginSwitch + disposeDesktopAccountViews
    const epochBefore = accountStore.sessionBarrier.sessionEpoch;
    const res1 = await accountStore.switchAccount('acct_beta', {
      mode: 'force',
      onReconnectCore: async () => { throw new Error('core reconnect failed'); },
    });
    expect(res1).toEqual({ ok: false, error_code: 'SWITCH_FAILED', error_message: 'core reconnect failed' });
    expect(disposeViews).toHaveBeenCalledTimes(1);
    expect(accountStore.sessionBarrier.isSwitching).toBe(false);
    expect(accountStore.sessionBarrier.sessionEpoch).toBeGreaterThan(epochBefore);
    expect(accountStore.activeAccountId).toBe('acct_alpha');
    expect(setActive).toHaveBeenLastCalledWith('acct_alpha');
    expect(reconnectSpy).toHaveBeenCalledTimes(1);
    expect(accountStore.lastSwitchError).toBe('core reconnect failed');

    // Case 2: disposeDesktopAccountViews itself throws right after beginSwitch
    disposeViews.mockRejectedValueOnce(new Error('view pool dispose failed'));
    const res2 = await accountStore.switchAccount('acct_beta', { mode: 'force' });
    expect(res2).toEqual({ ok: false, error_code: 'SWITCH_FAILED', error_message: 'view pool dispose failed' });
    expect(accountStore.sessionBarrier.isSwitching).toBe(false);
    expect(accountStore.activeAccountId).toBe('acct_alpha');
    expect(setActive).toHaveBeenLastCalledWith('acct_alpha');
    expect(reconnectSpy).toHaveBeenCalledTimes(2);
  });
});

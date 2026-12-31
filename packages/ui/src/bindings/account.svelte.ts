import { AccountSessionBarrier, assertGroupTagMatch, clearRuntimeCoreCredentials, scopeKeyForAccount, type AccountVaultV2Entry } from '@botflow/core/transport';
import type { AccountSwitchMode } from '../../../core/state/account';
import { t } from '../lib/i18n/index.svelte';
import { rpcClient } from '../rpc/client';
import { accountVaultBridge, applyControlHostCredentials, callAccountRpc, getCoreEndpoints, getPrimaryDeviceName, isControlOnlyHost } from '../rpc/host_bridge';
import { pushRouter } from '../rpc/push_router';
import {
  DEFAULT_USER_PLUSH_LOOK, TARGET_AVATAR_IMAGE_B64_BYTES, enforceSingleActiveAccount,
  extractActiveTurnCount, extractBusyBotIds, extractObservedGroupTag, formatBusySwitchMessage,
  isAllowedAvatarMime, isBotBusyRpcError, normalizeSummaryList, parseAccountAvatar,
  serializeAccountImageAvatar, serializeAccountPlushAvatar,
  type AccountAvatarMime, type AccountAvatarSpec, type AccountSummaryItem,
  type AccountSwitchOutcome, type PendingDrainSwitchState,
} from './account_normalizers';
import { purgeAccountStores } from './account_switch_purge';
import { draftsStore } from './drafts.svelte';
import { prefsStore } from './prefs.svelte';
import { projectGroupsStore } from './project_groups.svelte';

export {
  DEFAULT_USER_PLUSH_LOOK, TARGET_AVATAR_IMAGE_B64_BYTES, isAllowedAvatarMime,
  parseAccountAvatar, serializeAccountImageAvatar, serializeAccountPlushAvatar,
  type AccountAvatarMime, type AccountAvatarSpec, type AccountSummaryItem,
  type AccountSwitchMode, type AccountSwitchOutcome, type PendingDrainSwitchState,
};

class AccountStore {
  readonly sessionBarrier = new AccountSessionBarrier();
  accountName = $state<string>('本地用户');
  enrolled = $state<boolean>(false);
  avatarJson = $state<string>('{}');
  pairingToken = $state<string>('');
  lastEnrollError = $state<string | null>(null);
  activeAccountId = $state<string>('');
  accountCount = $state<number>(0);
  groupTagPrefix = $state<string>('');
  authEpoch = $state<number>(0);
  lastSwitchError = $state<string | null>(null);
  pendingCleanupAccountIds = $state<string[]>([]);
  accounts = $state<AccountSummaryItem[]>([]);
  mobileVaultAccounts = $state<AccountVaultV2Entry[]>([]);
  switching = $state<boolean>(false);
  pendingDrainSwitch = $state<PendingDrainSwitchState | null>(null);
  private lastSyncedDesktopAccountId = '';
  private desktopSyncEpoch = 0;
  private desktopSyncInFlight: { accountId: string; promise: Promise<void> } | null = null;

  constructor() { rpcClient.setSessionBarrier(this.sessionBarrier); }
  get avatarSpec(): AccountAvatarSpec { return parseAccountAvatar(this.avatarJson); }

  invalidateDesktopActiveAccountSync(): void {
    this.desktopSyncEpoch += 1;
    this.lastSyncedDesktopAccountId = '';
    this.desktopSyncInFlight = null;
  }

  private syncDesktopActiveAccount(accountId: string): Promise<void> {
    if (isControlOnlyHost() || !accountId || accountId === this.lastSyncedDesktopAccountId) return Promise.resolve();
    if (this.desktopSyncInFlight?.accountId === accountId) return this.desktopSyncInFlight.promise;
    const syncEpoch = this.desktopSyncEpoch;
    const run = accountVaultBridge.setDesktopActiveAccount(accountId)
      .then((res) => { if (syncEpoch === this.desktopSyncEpoch && res?.ok !== false && this.activeAccountId === accountId) this.lastSyncedDesktopAccountId = accountId; })
      .catch(() => { if (syncEpoch === this.desktopSyncEpoch && this.lastSyncedDesktopAccountId === accountId) this.lastSyncedDesktopAccountId = ''; })
      .finally(() => { if (this.desktopSyncInFlight?.promise === run) this.desktopSyncInFlight = null; });
    this.desktopSyncInFlight = { accountId, promise: run };
    return run;
  }

  applyClusterAccount(raw: Record<string, unknown>): void {
    const acct = (raw.account && typeof raw.account === 'object' ? raw.account : raw) as Record<string, unknown>;
    const nameRaw = acct.account_name ?? acct.accountName ?? raw.account_name ?? raw.accountName ?? raw.active_account_name;
    if (typeof nameRaw === 'string' && nameRaw.trim()) this.accountName = nameRaw.trim();
    if (typeof (acct.enrolled ?? raw.enrolled) === 'boolean') this.enrolled = Boolean(acct.enrolled ?? raw.enrolled);
    const av = acct.avatar_json ?? acct.avatarJson ?? raw.avatar_json ?? raw.avatarJson;
    if (typeof av === 'string') this.avatarJson = av;
    const qrUri = acct.qr_uri ?? acct.pairing_uri ?? raw.qr_uri ?? raw.pairing_uri;
    if (typeof qrUri === 'string' && qrUri.trim()) this.pairingToken = qrUri.trim();
    const rawActiveId = raw.active_account_id ?? raw.account_id ?? acct.account_id;
    const activeId = typeof rawActiveId === 'string' ? rawActiveId.trim() : '';
    const gtp = extractObservedGroupTag(raw, activeId || this.activeAccountId);
    if (activeId) this.activeAccountId = activeId;
    if (typeof raw.account_count === 'number' && Number.isFinite(raw.account_count)) this.accountCount = raw.account_count;
    if (gtp) this.groupTagPrefix = gtp;
    if (typeof raw.auth_epoch === 'number' && Number.isFinite(raw.auth_epoch)) this.authEpoch = raw.auth_epoch;
    if (typeof raw.last_switch_error === 'string') this.lastSwitchError = raw.last_switch_error || null;
    if (Array.isArray(raw.pending_cleanup_account_ids)) {
      this.pendingCleanupAccountIds = raw.pending_cleanup_account_ids.filter((x): x is string => typeof x === 'string' && x.trim().length > 0);
    }
    if (Array.isArray(raw.accounts)) {
      const list = normalizeSummaryList(raw.accounts, this.activeAccountId);
      this.accounts = isControlOnlyHost() ? list.filter((a) => a.is_active || a.account_id === this.activeAccountId) : list;
      if (this.accountCount < this.accounts.length) this.accountCount = this.accounts.length;
    } else if (activeId && this.accounts.length > 0) {
      this.accounts = enforceSingleActiveAccount(this.accounts, activeId);
    }
    if (activeId) {
      const targetScope = scopeKeyForAccount(activeId);
      if (draftsStore.getAccountScope() !== targetScope) draftsStore.setAccountScope(activeId);
      if (prefsStore.getAccountScope() !== targetScope) prefsStore.setAccountScope(activeId);
      if (projectGroupsStore.accountScopeKey !== targetScope) projectGroupsStore.setAccountScope(activeId);
      this.sessionBarrier.commitIdentity({ accountId: activeId, groupTagPrefix: this.groupTagPrefix, authEpoch: this.authEpoch });
      void this.syncDesktopActiveAccount(activeId);
    }
  }
  async refresh(): Promise<void> {
    try {
      this.applyClusterAccount(await rpcClient.call<Record<string, unknown>>('dev.cluster.status', {}));
      if (this.activeAccountId) await this.syncDesktopActiveAccount(this.activeAccountId);
      if (isControlOnlyHost()) await this.listAccounts().catch(() => undefined);
    } catch (err) { void err; }
  }
  async recordPairedControlAccount(input: {
    apiBaseUrl: string; wsUrl: string; authToken: string; accountName?: string;
    primaryDeviceId?: string; primaryDeviceName?: string; spkiFingerprint?: string;
  }): Promise<void> {
    if (!isControlOnlyHost() || !input.apiBaseUrl || !input.wsUrl || !input.authToken) return;
    const provisionalId = scopeKeyForAccount(input.primaryDeviceId || input.accountName || input.apiBaseUrl);
    const label = (input.accountName || input.primaryDeviceName || provisionalId).trim();
    const vault = await accountVaultBridge.upsertAccountVaultV2({
      accountId: provisionalId, label, apiBaseUrl: input.apiBaseUrl, wsUrl: input.wsUrl, authToken: input.authToken,
      ...(input.primaryDeviceId ? { primaryDeviceId: input.primaryDeviceId } : {}),
      ...(input.primaryDeviceName ? { primaryDeviceName: input.primaryDeviceName } : {}),
      ...(input.spkiFingerprint ? { spkiFingerprint: input.spkiFingerprint } : {}),
      lastUsedAtMs: Date.now(),
    }, true);
    this.mobileVaultAccounts = [...vault.accounts];
    if (vault.activeAccountId) this.activeAccountId = vault.activeAccountId;
  }
  async listAccounts(): Promise<AccountSummaryItem[]> {
    const controlOnly = isControlOnlyHost();
    let vault = controlOnly ? await accountVaultBridge.readAccountsVaultV2() : null;
    if (controlOnly && vault) {
      this.mobileVaultAccounts = [...vault.accounts];
      if (!this.activeAccountId && vault.activeAccountId) this.activeAccountId = vault.activeAccountId;
    }
    if (controlOnly && !this.activeAccountId && (!vault || vault.accounts.length === 0) && !getCoreEndpoints().authToken) {
      this.accounts = [];
      this.mobileVaultAccounts = [];
      return [];
    }
    let raw: Record<string, unknown>;
    try { raw = await callAccountRpc<Record<string, unknown>>('dev.account.list', {}); }
    catch (err) {
      if (controlOnly) return this.accounts;
      throw err;
    }
    this.applyClusterAccount(raw);
    if (this.activeAccountId) await this.syncDesktopActiveAccount(this.activeAccountId);
    if (controlOnly) {
      const ep = getCoreEndpoints();
      const observedTag = extractObservedGroupTag(raw, this.activeAccountId);
      const activeItem = this.accounts.find((a) => a.account_id === this.activeAccountId) ?? this.accounts[0];
      if (this.activeAccountId && ep.apiBaseUrl && ep.wsUrl && ep.authToken) {
        vault = await accountVaultBridge.upsertAccountVaultV2({
          accountId: this.activeAccountId, label: activeItem?.label || this.accountName || this.activeAccountId,
          apiBaseUrl: ep.apiBaseUrl, wsUrl: ep.wsUrl, authToken: ep.authToken, lastUsedAtMs: Date.now(),
          ...(activeItem?.email_or_handle ? { emailOrHandle: activeItem.email_or_handle } : {}),
          ...(getPrimaryDeviceName() ? { primaryDeviceName: getPrimaryDeviceName() } : {}),
          ...(observedTag ? { groupTagPrefix: observedTag } : {}),
        }, true);
      } else { vault = await accountVaultBridge.readAccountsVaultV2(); }
      this.mobileVaultAccounts = [...(vault?.accounts ?? [])];
    }
    return this.accounts;
  }
  async unlockVault(passphrase: string): Promise<boolean> {
    if (!passphrase) throw new Error('解锁口令不能为空');
    return (await callAccountRpc<{ ok?: boolean }>('sec.vault.unlock', { passphrase })).ok !== false;
  }
  async addAccount(input: { accountName: string; passphrase: string; label?: string; deviceName?: string }): Promise<Record<string, unknown>> {
    const res = await callAccountRpc<Record<string, unknown>>('dev.account.add', {
      account_name: input.accountName.trim(), passphrase: input.passphrase,
      ...(input.label ? { label: input.label.trim() } : {}), ...(input.deviceName ? { device_name: input.deviceName.trim() } : {}),
    });
    await this.listAccounts().catch(() => undefined);
    return res;
  }
  cancelPendingSwitch(): void {
    this.pendingDrainSwitch = null;
    this.lastSwitchError = null;
  }
  async switchAccount(accountId: string, opts?: { mode?: AccountSwitchMode; drainGraceMs?: number; passphrase?: string; onReconnectCore?: () => Promise<void> }): Promise<AccountSwitchOutcome> {
    const targetId = accountId.trim();
    if (!targetId) return { ok: false, error_code: 'INVALID_ACCOUNT', error_message: '账号 ID 不能为空' };
    if (isControlOnlyHost()) return this.switchMobileVaultAccount(targetId, opts?.onReconnectCore);
    const mode: AccountSwitchMode = opts?.mode ?? 'reject';
    this.switching = true;
    this.lastSwitchError = null;
    this.pendingDrainSwitch = null;
    let enteredBarrier = false;
    let viewsDisposed = false;
    const prevAccountId = this.activeAccountId;
    try {
      const res = await callAccountRpc<Record<string, unknown>>('dev.account.switch', {
        target_account_id: targetId, mode,
        ...(opts?.drainGraceMs ? { drain_grace_ms: opts.drainGraceMs } : {}),
        ...(opts?.passphrase ? { passphrase: opts.passphrase } : {}),
      });
      const busyIds = extractBusyBotIds(res);
      const activeTurns = extractActiveTurnCount(res);
      const resBusy = res.code === -209022 || res.error_code === 'BF_CLUSTER_E_BOT_BUSY' || busyIds.length > 0 || activeTurns > 0;
      if (res.ok === false || (resBusy && (mode === 'reject' || mode === 'drain'))) {
        const rawMsg = typeof res.error_message === 'string' && res.error_message ? res.error_message : typeof res.message === 'string' ? res.message : '';
        const msg = resBusy ? formatBusySwitchMessage(rawMsg, busyIds, activeTurns) : (rawMsg || t('当前有运行中的智能体，请确认切换方式'));
        if (resBusy && (mode === 'reject' || mode === 'drain')) {
          this.pendingDrainSwitch = { accountId: targetId, busyBotIds: busyIds, errorMessage: msg };
          this.lastSwitchError = null;
        } else { this.lastSwitchError = msg; }
        return { ok: false, busy_bot_ids: busyIds, error_code: resBusy ? 'BF_CLUSTER_E_BOT_BUSY' : String(res.error_code ?? 'ACCOUNT_SWITCH_BUSY'), error_message: msg };
      }
      this.sessionBarrier.beginSwitch(targetId);
      enteredBarrier = true;
      await accountVaultBridge.disposeDesktopAccountViews(false);
      viewsDisposed = true;
      const toId = typeof res.to_account_id === 'string' && res.to_account_id.trim() ? res.to_account_id.trim() : '';
      const actId = typeof res.active_account_id === 'string' && res.active_account_id.trim() ? res.active_account_id.trim() : '';
      const nextId = toId || actId || targetId;
      const nextEpoch = typeof res.auth_epoch === 'number' ? res.auth_epoch : this.authEpoch + 1;
      const nextPrefix = typeof res.group_tag_prefix === 'string' ? res.group_tag_prefix.trim() : `${scopeKeyForAccount(nextId)}:`;
      purgeAccountStores({ nextAccountId: nextId });
      this.activeAccountId = nextId;
      this.authEpoch = nextEpoch;
      this.groupTagPrefix = nextPrefix;
      if (this.accounts.length > 0) this.accounts = enforceSingleActiveAccount(this.accounts, nextId);
      this.invalidateDesktopActiveAccountSync();
      await this.syncDesktopActiveAccount(nextId);
      this.sessionBarrier.commitIdentity({ accountId: nextId, groupTagPrefix: nextPrefix, authEpoch: nextEpoch });
      pushRouter.syncSessionEpoch(this.sessionBarrier.sessionEpoch);
      if (res.restart_required && opts?.onReconnectCore) await opts.onReconnectCore();
      return { ok: true, active_account_id: nextId, auth_epoch: nextEpoch, restart_required: Boolean(res.restart_required) };
    } catch (err) {
      if (enteredBarrier) this.sessionBarrier.rollback();
      if (viewsDisposed || enteredBarrier) {
        if (prevAccountId) {
          this.activeAccountId = prevAccountId;
          if (this.accounts.length > 0) this.accounts = enforceSingleActiveAccount(this.accounts, prevAccountId);
          this.invalidateDesktopActiveAccountSync();
          await this.syncDesktopActiveAccount(prevAccountId).catch(() => undefined);
        }
        pushRouter.syncSessionEpoch(this.sessionBarrier.sessionEpoch);
        rpcClient.reconnectNow();
      }
      const rawMsg = err instanceof Error && err.message ? err.message : '';
      if (!enteredBarrier && !viewsDisposed && isBotBusyRpcError(err)) {
        const busyIds = extractBusyBotIds(err);
        const msg = formatBusySwitchMessage(rawMsg, busyIds, extractActiveTurnCount(err));
        if (mode === 'drain' || mode === 'reject') {
          this.pendingDrainSwitch = { accountId: targetId, busyBotIds: busyIds, errorMessage: msg };
          this.lastSwitchError = null;
        } else { this.lastSwitchError = msg; }
        return { ok: false, busy_bot_ids: busyIds, error_code: 'BF_CLUSTER_E_BOT_BUSY', error_message: msg };
      }
      const msg = rawMsg || '账号切换失败';
      this.lastSwitchError = msg;
      return { ok: false, error_code: 'SWITCH_FAILED', error_message: msg };
    } finally { this.switching = false; }
  }
  async switchMobileVaultAccount(accountId: string, onReconnectCore?: () => Promise<void>): Promise<AccountSwitchOutcome> {
    this.switching = true;
    this.lastSwitchError = null;
    const prevCreds = { ...getCoreEndpoints(), ...(getPrimaryDeviceName() ? { primaryDeviceName: getPrimaryDeviceName() } : {}) };
    const target = (await accountVaultBridge.readAccountsVaultV2())?.accounts.find((a) => a.accountId === accountId);
    if (!target) {
      this.switching = false;
      this.lastSwitchError = '目标账号未在安全凭据库中';
      return { ok: false, error_code: 'ACCOUNT_NOT_FOUND', error_message: this.lastSwitchError };
    }
    const ticket = this.sessionBarrier.beginSwitch(target.accountId);
    try {
      applyControlHostCredentials({ apiBaseUrl: target.apiBaseUrl, wsUrl: target.wsUrl, authToken: target.authToken, primaryDeviceName: target.primaryDeviceName });
      const probe = await callAccountRpc<Record<string, unknown>>('dev.account.list', {}, { barrierSignal: ticket.signal });
      const observedTag = extractObservedGroupTag(probe, target.accountId);
      const tagCheck = target.groupTagPrefix ? assertGroupTagMatch(target.groupTagPrefix, observedTag) : { ok: true };
      if (!tagCheck.ok) {
        applyControlHostCredentials(prevCreds);
        this.sessionBarrier.rollback();
        this.lastSwitchError = tagCheck.reason ?? 'group_tag_mismatch';
        return { ok: false, error_code: 'GROUP_TAG_MISMATCH', error_message: this.lastSwitchError };
      }
      const nextVault = await accountVaultBridge.selectActiveAccountVaultV2(target.accountId);
      if (nextVault) this.mobileVaultAccounts = [...nextVault.accounts];
      purgeAccountStores({ nextAccountId: target.accountId });
      this.applyClusterAccount({ ...probe, active_account_id: target.accountId, ...(observedTag ? { group_tag_prefix: observedTag } : {}) });
      pushRouter.syncSessionEpoch(this.sessionBarrier.sessionEpoch);
      pushRouter.start();
      rpcClient.reconnectNow({ apiBaseUrl: target.apiBaseUrl, wsUrl: target.wsUrl, authToken: target.authToken });
      if (onReconnectCore) await onReconnectCore();
      return { ok: true, active_account_id: target.accountId, auth_epoch: this.authEpoch };
    } catch (err) {
      applyControlHostCredentials(prevCreds);
      this.sessionBarrier.rollback();
      this.lastSwitchError = err instanceof Error ? err.message : '移动端账号切换失败';
      return { ok: false, error_code: 'MOBILE_SWITCH_FAILED', error_message: this.lastSwitchError };
    } finally { this.switching = false; }
  }
  private clearLocalAccountScope(id: string): void {
    draftsStore.clearScopeStorage(id);
    prefsStore.clearAccountScopePrefs(id);
    projectGroupsStore.clearAccountScope(id);
  }
  async removeAccount(accountId: string, opts?: { passphrase?: string; confirmAccountName?: string }): Promise<boolean> {
    const id = accountId.trim();
    if (!id) return false;
    const removingActive = this.activeAccountId === id;
    const purgeActive = (nextId: string | null) => {
      this.invalidateDesktopActiveAccountSync();
      purgeAccountStores({ nextAccountId: nextId, wipeAccountId: id });
    };
    if (isControlOnlyHost()) {
      const nextVault = await accountVaultBridge.deleteAccountVaultV2Entry(id);
      this.mobileVaultAccounts = [...nextVault.accounts];
      this.clearLocalAccountScope(id);
      if (!removingActive) return true;
      if (nextVault.activeAccountId && (await this.switchMobileVaultAccount(nextVault.activeAccountId)).ok) return true;
      clearRuntimeCoreCredentials();
      pushRouter.stop();
      rpcClient.disconnectPush();
      purgeActive(null);
      this.activeAccountId = '';
      this.accounts = [];
      this.enrolled = false;
      this.accountCount = 0;
      this.pairingToken = '';
      this.groupTagPrefix = '';
      return true;
    }
    const confirmName = opts?.confirmAccountName?.trim() || this.accounts.find((a) => a.account_id === id)?.label || (removingActive ? this.accountName : '') || id;
    const res = await callAccountRpc<Record<string, unknown>>('dev.account.remove', {
      account_id: id, confirm_account_name: confirmName,
      ...(opts?.passphrase ? { passphrase: opts.passphrase } : {}),
    });
    await accountVaultBridge.wipeDesktopAccountPartitions(id);
    if (res?.restart_required) {
      if (removingActive) {
        purgeActive(null);
        this.activeAccountId = '';
      } else { this.clearLocalAccountScope(id); }
      rpcClient.reconnectNow();
      return true;
    }
    await callAccountRpc('dev.account.remove', { action: 'ack_cleanup', account_id: id }).catch(() => undefined);
    if (removingActive) purgeActive(null);
    else this.clearLocalAccountScope(id);
    await this.listAccounts().catch(() => undefined);
    return true;
  }
  async removeInactiveAccounts(opts?: { passphrase?: string }): Promise<{ removed: number; failed: number; error?: string }> {
    if (isControlOnlyHost()) {
      const keepId = this.activeAccountId || this.mobileVaultAccounts[0]?.accountId || '';
      const inactiveIds = this.mobileVaultAccounts.filter((a) => a.accountId !== keepId).map((a) => a.accountId);
      if (inactiveIds.length === 0) return { removed: 0, failed: 0 };
      const nextVault = await accountVaultBridge.pruneInactiveMobileVaultAccounts(keepId);
      this.mobileVaultAccounts = [...nextVault.accounts];
      for (const id of inactiveIds) this.clearLocalAccountScope(id);
      return { removed: inactiveIds.length, failed: 0 };
    }
    const activeId = this.activeAccountId || this.accounts.find((a) => a.is_active)?.account_id || '';
    if (!activeId) return { removed: 0, failed: 0 };
    const targets = this.accounts.filter((a) => a.account_id !== activeId);
    let removed = 0;
    for (const item of targets) {
      try {
        await this.removeAccount(item.account_id, { confirmAccountName: item.label || item.account_id, ...(opts?.passphrase ? { passphrase: opts.passphrase } : {}) });
        removed += 1;
      } catch (err) {
        return { removed, failed: 1, error: err instanceof Error && err.message ? err.message : t('移除账号失败') };
      }
    }
    return { removed, failed: 0 };
  }
  async setAvatarJson(avatarJson: string): Promise<void> {
    await rpcClient.call('dev.account.avatar_set', { avatar_json: avatarJson });
    this.avatarJson = avatarJson;
  }
  async enrollClusterAccount(accountName: string, passphrase: string, deviceName?: string): Promise<void> {
    this.lastEnrollError = null;
    const trimmed = accountName.trim();
    if (!trimmed) throw new Error('账号名不能为空');
    if (!passphrase) throw new Error('集群口令不能为空');
    try {
      const res = await rpcClient.callSensitive<Record<string, unknown>>('dev.cluster.enroll', { action: 'login', account_name: trimmed, passphrase, device_name: deviceName?.trim() || undefined });
      this.accountName = trimmed;
      this.enrolled = true;
      const qrUri = res?.qr_uri ?? res?.pairing_uri;
      if (typeof qrUri === 'string' && qrUri.trim()) this.pairingToken = qrUri.trim();
      if (res && typeof res === 'object') this.applyClusterAccount(res);
    } catch (err) {
      this.lastEnrollError = err instanceof Error ? err.message : '集群登录配对失败';
      throw err;
    }
  }
  async issuePairingQr(): Promise<string> {
    const res = await rpcClient.callSensitive<Record<string, unknown>>('dev.cluster.enroll', { action: 'issue_qr' });
    const qrUri = String(res?.qr_uri ?? res?.pairing_uri ?? '').trim();
    if (qrUri) this.pairingToken = qrUri;
    return qrUri;
  }
  async logoutAccount(): Promise<void> {
    try { await rpcClient.callSensitive('dev.cluster.enroll', { action: 'logout' }); } catch (err) { void err; }
    this.enrolled = false;
    this.pairingToken = '';
  }
}

export const accountStore = new AccountStore();

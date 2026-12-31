<script lang="ts">
  import { isControlOnlyHost } from '../../app/host_platform_adapter';
  import { accountStore } from '../../bindings/account.svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { clearOnDestroy } from '../common';

  interface Props {
    busy?: boolean;
    onAddAccount?: () => void;
    onNotice?: (msg: string) => void;
  }

  interface SavedAccountRow {
    readonly id: string;
    readonly label: string;
    readonly sub: string;
    readonly active: boolean;
  }

  type UnlockPendingOp = { kind: 'single'; accountId: string } | { kind: 'prune' };

  let { busy = false, onAddAccount, onNotice }: Props = $props();
  let confirmRemoveId = $state<string | null>(null);
  let confirmPrune = $state(false);
  let actionBusyId = $state<string | null>(null);
  let pruning = $state(false);
  let unlocking = $state(false);
  let removeError = $state<string | null>(null);
  let unlockPending = $state<UnlockPendingOp | null>(null);
  let vaultPassEl: HTMLInputElement | undefined = $state();

  function formatMobileSub(primaryDeviceName?: string, apiBaseUrl?: string): string {
    const rawUrl = (apiBaseUrl ?? '').trim();
    let hostPort = rawUrl;
    if (rawUrl) {
      try {
        hostPort = new URL(rawUrl).host || rawUrl;
      } catch {
        hostPort = rawUrl;
      }
    }
    const name = (primaryDeviceName ?? '').trim();
    if (name && hostPort && name !== hostPort) return `${name} · ${hostPort}`;
    return name || hostPort;
  }

  function isVaultLockedMessage(msg: string): boolean {
    return /BF_SEC_E_VAULT_LOCKED|-205003|vault\s+locked|保险箱已锁定/i.test(msg);
  }

  const savedRows = $derived.by((): SavedAccountRow[] => {
    if (isControlOnlyHost() && accountStore.mobileVaultAccounts.length > 0) {
      return accountStore.mobileVaultAccounts.map((a) => ({
        id: a.accountId,
        label: a.label || a.accountId,
        sub: formatMobileSub(a.primaryDeviceName, a.apiBaseUrl),
        active: a.accountId === accountStore.activeAccountId,
      }));
    }
    const activeId = accountStore.activeAccountId;
    return accountStore.accounts.map((a) => ({
      id: a.account_id,
      label: a.label || a.account_id,
      sub: a.email_or_handle || a.account_id,
      active: activeId ? a.account_id === activeId : a.is_active,
    }));
  });

  const inactiveCount = $derived(savedRows.filter((r) => !r.active).length);
  const isLocked = $derived(busy || accountStore.switching || actionBusyId !== null || pruning || unlocking);

  async function handleSwitch(accountId: string, mode: 'drain' | 'force' | 'reject' = 'reject'): Promise<void> {
    if (isLocked && mode === 'reject') return;
    actionBusyId = accountId;
    removeError = null;
    try {
      const res = await accountStore.switchAccount(accountId, {
        mode,
        ...(mode === 'drain' ? { drainGraceMs: 3000 } : {}),
      });
      if (res.ok) {
        confirmRemoveId = null;
        confirmPrune = false;
        unlockPending = null;
        onNotice?.(t('已切换当前账号'));
      }
    } finally {
      actionBusyId = null;
    }
  }

  function handleCancelPendingSwitch(): void {
    accountStore.cancelPendingSwitch();
    onNotice?.(t('已取消账号切换'));
  }

  async function handleConfirmRemove(accountId: string, passphrase?: string): Promise<void> {
    if (isLocked && !passphrase) return;
    actionBusyId = accountId;
    removeError = null;
    try {
      const row = savedRows.find((r) => r.id === accountId);
      const ok = await accountStore.removeAccount(accountId, {
        ...(row?.label ? { confirmAccountName: row.label } : {}),
        ...(passphrase ? { passphrase } : {}),
      });
      if (ok) {
        confirmRemoveId = null;
        unlockPending = null;
        onNotice?.(t('已移除该账号'));
      }
    } catch (err) {
      const msg = err instanceof Error && err.message ? err.message : t('移除账号失败');
      if (isVaultLockedMessage(msg)) {
        unlockPending = { kind: 'single', accountId };
        removeError = t('保险箱已锁定，请先输入主口令解锁后重试');
      } else {
        removeError = msg;
      }
    } finally {
      actionBusyId = null;
    }
  }

  async function handleConfirmPrune(passphrase?: string): Promise<void> {
    if (isLocked && !passphrase) return;
    pruning = true;
    removeError = null;
    try {
      const res = await accountStore.removeInactiveAccounts(passphrase ? { passphrase } : undefined);
      if (res.error) {
        if (isVaultLockedMessage(res.error)) {
          unlockPending = { kind: 'prune' };
          removeError = t('保险箱已锁定，请先输入主口令解锁后重试');
        } else {
          removeError = res.error;
        }
      } else {
        confirmPrune = false;
        unlockPending = null;
        if (res.removed > 0) {
          onNotice?.(t('已清理 {count} 个未用账号', { count: res.removed }));
        }
      }
    } catch (err) {
      const msg = err instanceof Error && err.message ? err.message : t('移除账号失败');
      if (isVaultLockedMessage(msg)) {
        unlockPending = { kind: 'prune' };
        removeError = t('保险箱已锁定，请先输入主口令解锁后重试');
      } else {
        removeError = msg;
      }
    } finally {
      pruning = false;
    }
  }

  async function handleUnlockAndRetry(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    const pending = unlockPending;
    if (!pending || unlocking) return;
    // EL-29: read & immediately wipe uncontrolled password input before RPC.
    const pass = vaultPassEl?.value ?? '';
    if (vaultPassEl) vaultPassEl.value = '';
    if (!pass) {
      removeError = t('解锁口令不能为空');
      return;
    }
    unlocking = true;
    removeError = null;
    try {
      await accountStore.unlockVault(pass);
      unlockPending = null;
      if (pending.kind === 'single') {
        await handleConfirmRemove(pending.accountId, pass);
      } else {
        await handleConfirmPrune(pass);
      }
    } catch (err) {
      removeError = err instanceof Error && err.message ? err.message : t('移除账号失败');
    } finally {
      unlocking = false;
    }
  }
</script>

<section class="bf-alm-acct-sec" data-testid="account-list-section">
  <div class="bf-alm-acct-head">
    <span class="bf-alm-acct-title">{t('已保存的账号')} ({savedRows.length})</span>
    <div class="bf-alm-acct-head-acts">
      {#if inactiveCount > 0}
        {#if confirmPrune}
          <button
            type="button"
            class="bf-alm-danger bf-alm-compact-btn"
            data-testid="account-prune-confirm-btn"
            disabled={isLocked}
            onclick={() => void handleConfirmPrune()}
          >
            {t('确认清理 ({count})', { count: inactiveCount })}
          </button>
          <button
            type="button"
            class="bf-alm-sec bf-alm-compact-btn"
            data-testid="account-prune-cancel-btn"
            disabled={isLocked}
            onclick={() => (confirmPrune = false)}
          >
            {t('取消')}
          </button>
        {:else}
          <button
            type="button"
            class="bf-alm-sec bf-alm-compact-btn"
            data-testid="account-prune-inactive-btn"
            disabled={isLocked}
            onclick={() => {
              confirmRemoveId = null;
              removeError = null;
              confirmPrune = true;
            }}
          >
            {t('清理未用账号 ({count})', { count: inactiveCount })}
          </button>
        {/if}
      {/if}
      {#if onAddAccount}
        <button
          type="button"
          class="bf-alm-link"
          data-testid="account-list-add-btn"
          disabled={isLocked}
          onclick={onAddAccount}
        >
          {t('添加账号')}
        </button>
      {/if}
    </div>
  </div>

  {#if savedRows.length === 0}
    <p class="bf-alm-sub" data-testid="account-list-empty">{t('暂无其他已保存账号')}</p>
  {:else}
    <div class="bf-alm-acct-list" role="list">
      {#each savedRows as row (row.id)}
        <div class="bf-alm-acct-row" class:is-active={row.active} role="listitem" data-testid="account-row-{row.id}">
          <div class="bf-alm-acct-meta">
            <strong class="bf-alm-acct-name">{row.label}</strong>
            <span class="bf-alm-sub">{row.sub}</span>
          </div>
          <div class="bf-alm-acct-acts">
            {#if row.active}
              {#if confirmRemoveId !== row.id}
                <span class="bf-alm-acct-pill" data-testid="account-active-badge">{t('当前使用')}</span>
              {/if}
            {:else if confirmRemoveId !== row.id}
              <button
                type="button"
                class="bf-alm-sec bf-alm-compact-btn"
                data-testid="account-switch-btn-{row.id}"
                disabled={isLocked}
                onclick={() => void handleSwitch(row.id, 'reject')}
              >
                {actionBusyId === row.id ? t('切换中…') : t('切换')}
              </button>
            {/if}

            {#if confirmRemoveId === row.id}
              <button
                type="button"
                class="bf-alm-danger bf-alm-compact-btn"
                data-testid="account-remove-confirm-{row.id}"
                disabled={isLocked}
                onclick={() => void handleConfirmRemove(row.id)}
              >
                {t('确认移除')}
              </button>
              <button
                type="button"
                class="bf-alm-sec bf-alm-compact-btn"
                data-testid="account-remove-cancel-{row.id}"
                disabled={isLocked}
                onclick={() => {
                  confirmRemoveId = null;
                  removeError = null;
                }}
              >
                {t('取消')}
              </button>
            {:else}
              <button
                type="button"
                class="bf-alm-remove-btn"
                data-testid="account-remove-btn-{row.id}"
                disabled={isLocked}
                onclick={() => {
                  confirmPrune = false;
                  removeError = null;
                  confirmRemoveId = row.id;
                }}
              >
                {t('移除')}
              </button>
            {/if}
          </div>
        </div>
      {/each}
    </div>
  {/if}

  {#if unlockPending}
    <form class="bf-alm-unlock-box" data-testid="account-vault-unlock-box" onsubmit={handleUnlockAndRetry}>
      <input
        bind:this={vaultPassEl}
        use:clearOnDestroy
        type="password"
        class="bf-alm-input"
        aria-label={t('输入主口令以解锁保险箱')}
        data-testid="account-vault-unlock-input"
        placeholder={t('输入主口令以解锁保险箱')}
        autocomplete="current-password"
        spellcheck={false}
        autocapitalize="none"
        autocorrect="off"
      />
      <div class="bf-alm-drain-acts">
        <button type="submit" class="bf-alm-pri bf-alm-compact-btn" data-testid="account-vault-unlock-btn" disabled={unlocking}>
          {t('解锁并重试')}
        </button>
        <button
          type="button"
          class="bf-alm-sec bf-alm-compact-btn"
          data-testid="account-vault-unlock-cancel-btn"
          disabled={unlocking}
          onclick={() => {
            if (vaultPassEl) vaultPassEl.value = '';
            unlockPending = null;
            removeError = null;
          }}
        >
          {t('取消')}
        </button>
      </div>
    </form>
  {/if}

  {#if removeError}
    <p class="bf-alm-err" role="alert" data-testid="account-remove-error">{removeError}</p>
  {/if}

  {#if accountStore.pendingDrainSwitch}
    {@const pending = accountStore.pendingDrainSwitch}
    <div class="bf-alm-drain-box" role="alert" data-testid="account-drain-prompt">
      <p class="bf-alm-drain-msg">
        {pending.errorMessage || t('当前有 {count} 个智能体正在执行任务', { count: pending.busyBotIds.length })}
      </p>
      <div class="bf-alm-drain-acts">
        <button type="button" class="bf-alm-pri" data-testid="account-drain-wait-btn" onclick={() => void handleSwitch(pending.accountId, 'drain')}>
          {t('等待完成并切换')}
        </button>
        <button type="button" class="bf-alm-danger" data-testid="account-drain-force-btn" onclick={() => void handleSwitch(pending.accountId, 'force')}>
          {t('立即停止并切换')}
        </button>
        <button type="button" class="bf-alm-sec" data-testid="account-drain-cancel-btn" onclick={handleCancelPendingSwitch}>
          {t('取消')}
        </button>
      </div>
    </div>
  {/if}

  {#if accountStore.lastSwitchError && !accountStore.pendingDrainSwitch}
    <p class="bf-alm-err" role="alert" data-testid="account-list-error">{accountStore.lastSwitchError}</p>
  {/if}
</section>

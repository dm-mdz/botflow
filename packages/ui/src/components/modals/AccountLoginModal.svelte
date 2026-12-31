<script module lang="ts">
  export function attachModalKeyboardAvoidance(container: HTMLElement): () => void {
    let rafId = 0;
    const timers: Array<ReturnType<typeof setTimeout>> = [];
    const isEditable = (el: EventTarget | null): el is HTMLElement =>
      el instanceof HTMLElement &&
      (el.tagName === 'INPUT' || el.tagName === 'TEXTAREA' || el.tagName === 'SELECT' || el.isContentEditable);
    const clearPending = (): void => {
      if (rafId && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(rafId);
      rafId = 0;
      while (timers.length > 0) clearTimeout(timers.pop()!);
    };
    const scrollIntoSafeZone = (target: HTMLElement): void => {
      if (!container.contains(target)) return;
      const cRect = container.getBoundingClientRect();
      const tRect = target.getBoundingClientRect();
      const maxTop = Math.max(0, container.scrollHeight - container.clientHeight);
      if (container.clientHeight > 0 && maxTop > 0 && (cRect.height > 0 || tRect.height > 0)) {
        const fieldH = Math.max(tRect.height, 40);
        const relTop = tRect.top - cRect.top + container.scrollTop;
        const desiredCenter = relTop - Math.max(16, (container.clientHeight - fieldH) * 0.4);
        const minTopForFooterRoom = relTop + fieldH + 72 - container.clientHeight;
        const topPad = Math.min(12, Math.max(4, Math.floor((container.clientHeight - fieldH) * 0.25)));
        const maxTopForFieldTop = Math.max(0, relTop - topPad);
        const targetTop = Math.min(maxTopForFieldTop, Math.max(desiredCenter, minTopForFooterRoom));
        container.scrollTop = Math.round(Math.max(0, Math.min(maxTop, targetTop)));
        return;
      }
      target.scrollIntoView?.({ block: 'center', behavior: 'instant' as ScrollBehavior });
    };
    const schedule = (target: EventTarget | null, withSettle: boolean): void => {
      if (!isEditable(target)) return;
      clearPending();
      const run = (): void => { rafId = 0; scrollIntoSafeZone(target); };
      if (typeof requestAnimationFrame === 'function') rafId = requestAnimationFrame(run);
      else run();
      if (withSettle) {
        for (const delayMs of [120, 280]) {
          timers.push(setTimeout(() => {
            if (typeof document !== 'undefined' && document.activeElement === target) scrollIntoSafeZone(target);
          }, delayMs));
        }
      }
    };
    const onFocusIn = (ev: FocusEvent): void => schedule(ev.target, true);
    const onEnvResize = (): void => {
      const active = typeof document !== 'undefined' ? document.activeElement : null;
      if (active && container.contains(active)) schedule(active, true);
    };
    container.addEventListener('focusin', onFocusIn);
    const vv = typeof window !== 'undefined' ? window.visualViewport : null;
    if (typeof window !== 'undefined') {
      window.addEventListener('bf-keyboard-inset', onEnvResize);
      window.addEventListener('bf-orientation-settled', onEnvResize);
      vv?.addEventListener('resize', onEnvResize);
    }
    return () => {
      clearPending();
      container.removeEventListener('focusin', onFocusIn);
      if (typeof window !== 'undefined') {
        window.removeEventListener('bf-keyboard-inset', onEnvResize);
        window.removeEventListener('bf-orientation-settled', onEnvResize);
        vv?.removeEventListener('resize', onEnvResize);
      }
    };
  }
</script>

<script lang="ts">
  import './account_login_modal.css';
  import { untrack } from 'svelte';
  import uiPkg from '../../../package.json';
  import { t } from '../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../app/host_platform_adapter';
  import { accountStore } from '../../bindings/account.svelte';
  import { clusterStore } from '../../bindings/cluster.svelte';
  import { connStore } from '../../bindings/conn.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { AccountAvatar, clearOnDestroy, ModalShell, UiIcon } from '../common';
  import AccountAvatarEditorModal from './AccountAvatarEditorModal.svelte';
  import AccountListSection from './AccountListSection.svelte';
  import AccountQrCard from './AccountQrCard.svelte';

  interface Props { open?: boolean; onClose?: () => void; }

  const APP_VERSION = uiPkg.version || '3.1.0';
  let { open, onClose }: Props = $props();

  const isOpen = $derived(open ?? routerStore.accountLoginOpen);
  const controlOnly = $derived(isControlOnlyHost());
  const discoveredPeers = $derived(clusterStore.nodes.filter((n) => !n.isLocal));
  const hasSavedAccounts = $derived(
    accountStore.enrolled || accountStore.accounts.length > 0 || accountStore.mobileVaultAccounts.length > 0,
  );

  let accountNameInput = $state('');
  let bodyEl: HTMLDivElement | undefined = $state();
  let passphraseEl: HTMLInputElement | undefined = $state();
  let busy = $state(false);
  let activeTab = $state<'accounts' | 'add'>('accounts');
  let avatarEditorOpen = $state(false);
  let notice = $state<string | null>(null);
  let errorMsg = $state<string | null>(null);

  function closeModal(): void {
    if (onClose) onClose();
    else routerStore.accountLoginOpen = false;
  }

  function openQrPairGuide(): void {
    closeModal();
    routerStore.openPairGuide();
  }

  function handleAddAccountAction(): void {
    if (isControlOnlyHost()) {
      openQrPairGuide();
      return;
    }
    activeTab = 'add';
  }

  function wipePassphrase(): void { if (passphraseEl) passphraseEl.value = ''; }

  $effect(() => {
    if (!isOpen) {
      wipePassphrase();
      untrack(() => {
        notice = null;
        errorMsg = null;
        activeTab = 'accounts';
      });
      return;
    }
    const controlOnly = isControlOnlyHost();
    if (connStore.status === 'connected' || controlOnly) {
      untrack(() => {
        if (connStore.status === 'connected') {
          void accountStore.refresh().catch(() => undefined);
        }
        void accountStore.listAccounts().catch(() => undefined);
      });
    }
  });

  $effect(() => {
    if (!isOpen || !bodyEl) return;
    return attachModalKeyboardAvoidance(bodyEl);
  });

  async function handleLogin(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (busy) return;
    // EL-29: read & wipe uncontrolled password input BEFORE validation or RPC.
    const rawPass = passphraseEl?.value ?? '';
    wipePassphrase();
    notice = null;
    errorMsg = null;
    const trimmedName = accountNameInput.trim();
    if (!trimmedName) {
      errorMsg = t('请输入账号名称');
      return;
    }
    if (rawPass.length < 4) {
      errorMsg = t('安全口令至少需要 4 位字符');
      return;
    }
    busy = true;
    try {
      if (accountStore.enrolled && activeTab === 'add') {
        await accountStore.addAccount({ accountName: trimmedName, passphrase: rawPass });
        activeTab = 'accounts';
        notice = t('已添加新账号并保存');
      } else {
        await accountStore.enrollClusterAccount(trimmedName, rawPass);
        notice = t('登录成功，同账号设备将自动加入您的设备组');
      }
      accountNameInput = '';
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : t('登录账号失败，请稍后重试');
    } finally { busy = false; }
  }

  async function handleLogout(): Promise<void> {
    if (busy) return;
    busy = true;
    notice = null;
    errorMsg = null;
    try {
      await accountStore.logoutAccount();
      notice = t('已退出 BotFlow 账号');
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : t('退出登录失败，请稍后重试');
    } finally { busy = false; }
  }
</script>

<ModalShell
  open={isOpen}
  title={hasSavedAccounts ? t('BotFlow 账号管理') : t('登录 BotFlow 账号')}
  overlayId="account-login"
  onClose={closeModal}
>
  <div class="bf-alm-shell" data-testid="account-login-modal">
    <div class="bf-alm-head">
      <div class="bf-alm-head-main">
        <h3>{hasSavedAccounts ? t('BotFlow 账号') : t('登录 BotFlow 账号')}</h3>
        <span class="bf-alm-ver">v{APP_VERSION}</span>
      </div>
      <button type="button" class="bf-alm-close" aria-label={t('关闭')} data-testid="account-modal-close-btn" onclick={closeModal}>×</button>
    </div>

    <div bind:this={bodyEl} class="bf-alm-body">
      {#if hasSavedAccounts}
        <div class="bf-alm-tabs" role="tablist" aria-label={t('多账号管理')}>
          <button
            type="button"
            role="tab"
            class="bf-alm-tab"
            class:is-active={activeTab === 'accounts'}
            aria-selected={activeTab === 'accounts'}
            data-testid="account-modal-tab-list"
            onclick={() => (activeTab = 'accounts')}
          >
            {t('已保存账号')}
          </button>
          <button
            type="button"
            role="tab"
            class="bf-alm-tab"
            class:is-active={activeTab === 'add'}
            class:is-qr-tab={controlOnly}
            aria-selected={activeTab === 'add'}
            data-testid="account-modal-tab-add"
            onclick={handleAddAccountAction}
          >
            {#if controlOnly}
              <UiIcon name="qr-code" size={14} />
              <span>{t('扫码配对')}</span>
            {:else}
              {t('添加账号')}
            {/if}
          </button>
        </div>
      {/if}

      {#if controlOnly}
        <button
          type="button"
          class="bf-alm-qr-cta"
          data-testid="account-modal-qr-pair-cta"
          disabled={busy}
          onclick={openQrPairGuide}
        >
          <span class="bf-alm-qr-cta-ico" aria-hidden="true">
            <UiIcon name="qr-code" size={19} />
          </span>
          <span class="bf-alm-qr-cta-copy">
            <strong>{t('扫码配对 / 集群入网')}</strong>
            <small>{t('扫描主电脑二维码，快速配对或添加账号')}</small>
          </span>
          <UiIcon name="chevron-right" size={16} />
        </button>
      {/if}

      {#if !hasSavedAccounts || activeTab === 'add'}
        <p class="bf-alm-desc">
          {t('在电脑和手机上登录同一账号，同一局域网内的设备将自动加入您的设备组')}
        </p>

        <form class="bf-alm-form" data-testid="account-login-form" onsubmit={handleLogin}>
          <label class="bf-alm-field">
            <span>{t('账号名称')}</span>
            <input
              type="text"
              class="bf-alm-input"
              data-testid="account-modal-name-input"
              placeholder={t('例如：我的工作账号')}
              autocomplete="username"
              autocapitalize="none"
              autocorrect="off"
              spellcheck={false}
              bind:value={accountNameInput}
            />
          </label>

          <label class="bf-alm-field">
            <span>{t('安全口令')}</span>
            <input
              bind:this={passphraseEl}
              use:clearOnDestroy
              type="password"
              class="bf-alm-input"
              aria-label={t('安全口令')}
              data-testid="account-modal-passphrase-input"
              placeholder={t('请输入安全口令（至少 4 位）')}
              autocomplete="new-password"
              spellcheck={false}
              autocapitalize="none"
              autocorrect="off"
            />
          </label>

          <div class="bf-alm-actions">
            <button type="button" class="bf-alm-sec" disabled={busy} onclick={closeModal}>{t('取消')}</button>
            <button type="submit" class="bf-alm-pri" data-testid="account-modal-submit-btn" disabled={busy}>
              {busy ? t('登录中…') : accountStore.enrolled ? t('添加并保存账号') : t('登录并开启自动入组')}
            </button>
          </div>
        </form>
      {:else}
        {#if accountStore.enrolled}
          <div class="bf-alm-summary" data-testid="account-modal-summary">
            <button
              type="button"
              class="bf-alm-avatar-btn"
              title={t('更换头像')}
              aria-label={t('更换头像')}
              data-testid="account-modal-avatar-btn"
              onclick={() => (avatarEditorOpen = true)}
            >
              <AccountAvatar size={44} animated={true} bareInitial={true} />
            </button>
            <div class="bf-alm-who">
              <div class="bf-alm-who-top">
                <strong class="bf-alm-name" data-testid="account-modal-active-name">{accountStore.accountName}</strong>
                <span class="bf-alm-badge" data-testid="account-modal-status-badge">{t('同账号自动入组已开启')}</span>
              </div>
              <span class="bf-alm-sub">
                {#if discoveredPeers.length > 0}
                  {t('已自动发现 {count} 台同账号设备', { count: discoveredPeers.length })}
                {:else}
                  {t('在手机或其他电脑登录同一账号即可自动连接')}
                {/if}
              </span>
            </div>
          </div>

          {#if !isControlOnlyHost()}
            <AccountQrCard open={isOpen} {busy} onNotice={(msg) => (notice = msg)} />
          {/if}
        {/if}

        <AccountListSection {busy} onAddAccount={handleAddAccountAction} onNotice={(msg) => (notice = msg)} />

        {#if accountStore.enrolled}
          <div class="bf-alm-card-acts">
            <button type="button" class="bf-alm-sec" data-testid="account-modal-edit-avatar-btn" disabled={busy} onclick={() => (avatarEditorOpen = true)}>{t('更换头像')}</button>
            <span class="bf-alm-spacer"></span>
            <button type="button" class="bf-alm-danger" data-testid="account-modal-logout-btn" disabled={busy} onclick={() => void handleLogout()}>
              {busy ? t('退出中…') : t('退出登录')}
            </button>
          </div>
        {/if}
      {/if}

      {#if errorMsg}
        <p class="bf-alm-err" role="alert" data-testid="account-modal-error">{errorMsg}</p>
      {/if}
      {#if notice}
        <p class="bf-alm-ok" role="status" data-testid="account-modal-notice">{notice}</p>
      {/if}
    </div>
  </div>
</ModalShell>

<AccountAvatarEditorModal
  open={avatarEditorOpen}
  onClose={() => (avatarEditorOpen = false)}
  onSaved={(av) => (notice = av ? t('账号头像已更新并同步至同账号设备') : t('已恢复默认头像'))}
/>

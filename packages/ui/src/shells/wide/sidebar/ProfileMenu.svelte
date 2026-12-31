<script lang="ts">
  import './profile_menu.css';
  import { untrack } from 'svelte';
  import uiPkg from '../../../../package.json';
  import { isEn, t, toggleLanguage } from '../../../lib/i18n/index.svelte';
  import { hostBridge, isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { accountStore } from '../../../bindings/account.svelte';
  import { connStore } from '../../../bindings/conn.svelte';
  import { overlayGate } from '../../../bindings/overlay_gate.svelte';
  import { prefsStore } from '../../../bindings/prefs.svelte';
  import { AccountAvatar } from '../../../components/common';
  import { UiIcon } from '../../../components/common';
  import { attachPopoverDismiss } from '../../../components/common';

  interface Props {
    open: boolean;
    triggerEl?: HTMLElement | null;
    companionEnabled: boolean;
    onClose: () => void;
    onToggleCompanion: (next: boolean) => void;
    onOpenAccount?: () => void;
    onOpenSettings: () => void;
    onQuit?: () => void;
  }

  const APP_VERSION = uiPkg.version || '3.1.0';
  const isMac =
    typeof navigator !== 'undefined' && /Mac/i.test(navigator.platform || navigator.userAgent);
  const settingsShortcut = isMac ? '⌘,' : 'Ctrl+,';

  let {
    open,
    triggerEl = null,
    companionEnabled,
    onClose,
    onToggleCompanion,
    onOpenAccount,
    onOpenSettings,
    onQuit,
  }: Props = $props();

  let menuEl: HTMLDivElement | undefined = $state();
  let switchingAccountId = $state<string | null>(null);

  const quickAccounts = $derived.by(() => {
    if (isControlOnlyHost() && accountStore.mobileVaultAccounts.length > 0) {
      return accountStore.mobileVaultAccounts.map((a) => ({ id: a.accountId, label: a.label || a.accountId, active: a.accountId === accountStore.activeAccountId }));
    }
    const activeId = accountStore.activeAccountId;
    return accountStore.accounts.map((a) => ({ id: a.account_id, label: a.label || a.account_id, active: activeId ? a.account_id === activeId : a.is_active }));
  });

  $effect(() => {
    if (!open) return;
    if (connStore.status === 'connected') {
      untrack(() => {
        void accountStore.refresh().catch(() => undefined);
        void accountStore.listAccounts().catch(() => undefined);
      });
    }
    const release = overlayGate.acquire('popover:profile-menu');
    const detach = attachPopoverDismiss({
      id: 'profile-menu',
      getInsideElements: () => [menuEl, triggerEl],
      onClose,
    });
    return () => {
      detach();
      release();
    };
  });

  function handleOpenAccount(): void {
    onClose();
    onOpenAccount?.();
  }

  async function handleQuickSwitch(accountId: string): Promise<void> {
    if (switchingAccountId || accountStore.switching) return;
    switchingAccountId = accountId;
    try {
      const res = await accountStore.switchAccount(accountId, { mode: 'reject' });
      if (res.ok) onClose();
      else if (accountStore.pendingDrainSwitch) handleOpenAccount();
    } finally {
      switchingAccountId = null;
    }
  }

  function handleQuit(): void {
    onClose();
    if (onQuit) {
      onQuit();
      return;
    }
    void Promise.resolve(hostBridge.windowChromeAction('quit')).catch(() => {
      void hostBridge.windowChromeAction('close');
    });
  }
</script>

{#if open}
  <div
    bind:this={menuEl}
    class="bf-pm"
    role="menu"
    aria-label={t('个人与设置')}
    data-testid="profile-menu"
  >
    <button
      type="button"
      role="menuitem"
      class="bf-ws-card bf-ws-btn"
      data-testid="profile-account-btn"
      onclick={handleOpenAccount}
    >
      <div class="bf-ws-avatar">
        <AccountAvatar size={34} bareInitial={true} />
        {#if accountStore.enrolled}
          <span class="bf-ws-dot" data-testid="profile-account-online-dot"></span>
        {/if}
      </div>
      <div class="bf-ws-meta">
        <div class="bf-ws-title">
          {accountStore.enrolled ? accountStore.accountName : t('登录 BotFlow 账号')}
        </div>
        <div class="bf-ws-sub">
          {accountStore.enrolled
            ? t('多设备自动入组已开启 · v{version}', { version: APP_VERSION })
            : t('点击登录，同局域网设备自动入组 · v{version}', { version: APP_VERSION })}
        </div>
      </div>
      <span class="bf-ws-chev" aria-hidden="true">›</span>
    </button>

    <div class="bf-pm-accts" data-testid="profile-account-switcher">
      {#each quickAccounts as acct (acct.id)}
        <button type="button" role="menuitem" class="bf-pm-row bf-pm-acct-row" class:is-active={acct.active} data-testid="profile-quick-switch-{acct.id}" disabled={acct.active || switchingAccountId !== null} onclick={() => void handleQuickSwitch(acct.id)}>
          <span class="bf-pm-acct-name">{acct.label}</span>
          <span class="bf-pm-acct-tag">{acct.active ? t('当前') : switchingAccountId === acct.id ? t('切换中…') : t('切换')}</span>
        </button>
      {/each}
      <button type="button" role="menuitem" class="bf-pm-row" data-testid="profile-manage-accounts-btn" onclick={handleOpenAccount}>
        <span class="bf-pm-lbl"><UiIcon name="user" size={15} /><span>{t('添加账号 / 管理账号')}</span></span>
      </button>
    </div>

    <div class="bf-pm-list">
      <label class="bf-pm-row bf-pm-toggle" data-testid="profile-companion-toggle">
        <span class="bf-pm-lbl">
          <UiIcon name="sparkles" size={15} /><span>{t('显示虚拟伙伴')}</span>
        </span>
        <input
          type="checkbox"
          checked={companionEnabled}
          onchange={(e) => onToggleCompanion((e.currentTarget as HTMLInputElement).checked)}
        />
      </label>

      <button type="button" role="menuitem" class="bf-pm-row" onclick={() => prefsStore.toggleTheme()}>
        <span class="bf-pm-lbl">
          <UiIcon name={prefsStore.resolvedTheme === 'dark' ? 'moon' : 'sun'} size={15} />
          <span>{t('外观主题')}</span>
        </span>
        <span class="bf-kbd">{prefsStore.resolvedTheme === 'dark' ? t('深色') : t('浅色')}</span>
      </button>

      <button
        type="button"
        role="menuitem"
        class="bf-pm-row"
        data-testid="profile-lang-btn"
        onclick={toggleLanguage}
      >
        <span class="bf-pm-lbl">
          <UiIcon name="globe" size={15} />
          <span>{t('语言')}</span>
        </span>
        <span class="bf-kbd">{isEn() ? 'English' : '简体中文'}</span>
      </button>

      <button
        type="button"
        role="menuitem"
        class="bf-pm-row"
        data-testid="profile-settings-btn"
        onclick={() => {
          onClose();
          onOpenSettings();
        }}
      >
        <span class="bf-pm-lbl"><UiIcon name="settings" size={15} /><span>{t('设置')}</span></span>
        <span class="bf-kbd">{settingsShortcut}</span>
      </button>
    </div>

    {#if !isControlOnlyHost()}
      <div class="bf-pm-foot">
        <button
          type="button"
          role="menuitem"
          class="bf-pm-row is-danger"
          data-testid="profile-quit-btn"
          onclick={handleQuit}
        >
          <span class="bf-pm-lbl"><UiIcon name="logout" size={15} /><span>{t('退出')}</span></span>
        </button>
      </div>
    {/if}
  </div>
{/if}

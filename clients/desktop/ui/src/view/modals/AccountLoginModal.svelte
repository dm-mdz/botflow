<script lang="ts">
  import './account-login-modal.css';
  import { untrack } from 'svelte';
  import uiPkg from '../../../package.json';
  import { accountStore } from '../../stores/account.svelte';
  import { clusterStore } from '../../stores/cluster.svelte';
  import { connStore } from '../../stores/conn.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import AccountAvatar from '../common/AccountAvatar.svelte';
  import { clearOnDestroy } from '../common/dom-actions';
  import ModalShell from '../common/ModalShell.svelte';
  import AccountAvatarEditorModal from './AccountAvatarEditorModal.svelte';
  import AccountQrCard from './AccountQrCard.svelte';

  interface Props {
    open?: boolean;
    onClose?: () => void;
  }

  const APP_VERSION = uiPkg.version || '3.0.0';
  let { open, onClose }: Props = $props();

  const isOpen = $derived(open ?? routerStore.accountLoginOpen);
  const discoveredPeers = $derived(clusterStore.nodes.filter((n) => !n.isLocal));

  let accountNameInput = $state('');
  let passphraseEl: HTMLInputElement | undefined = $state();
  let busy = $state(false);
  let avatarEditorOpen = $state(false);
  let notice = $state<string | null>(null);
  let errorMsg = $state<string | null>(null);

  function closeModal(): void {
    if (onClose) onClose();
    else routerStore.accountLoginOpen = false;
  }

  function wipePassphrase(): void {
    if (passphraseEl) passphraseEl.value = '';
  }

  $effect(() => {
    if (!isOpen) {
      wipePassphrase();
      notice = null;
      errorMsg = null;
      return;
    }
    if (connStore.status === 'connected') {
      untrack(() => void accountStore.refresh().catch(() => undefined));
    }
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
      errorMsg = '请输入账号名称';
      return;
    }
    if (rawPass.length < 4) {
      errorMsg = '安全口令至少需要 4 位字符';
      return;
    }
    busy = true;
    try {
      await accountStore.enrollClusterAccount(trimmedName, rawPass);
      accountNameInput = '';
      notice = '登录成功，同账号设备将自动加入您的设备组';
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '登录账号失败，请稍后重试';
    } finally {
      busy = false;
    }
  }

  async function handleLogout(): Promise<void> {
    if (busy) return;
    busy = true;
    notice = null;
    errorMsg = null;
    try {
      await accountStore.logoutAccount();
      notice = '已退出 BotFlow 账号';
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '退出登录失败，请稍后重试';
    } finally {
      busy = false;
    }
  }
</script>

<ModalShell
  open={isOpen}
  title={accountStore.enrolled ? 'BotFlow 账号管理' : '登录 BotFlow 账号'}
  overlayId="account-login"
  onClose={closeModal}
>
  <div data-testid="account-login-modal">
    <div class="bf-alm-head">
      <div class="bf-alm-head-main">
        <h3>{accountStore.enrolled ? 'BotFlow 账号' : '登录 BotFlow 账号'}</h3>
        <span class="bf-alm-ver">v{APP_VERSION}</span>
      </div>
      <button
        type="button"
        class="bf-alm-close"
        aria-label="关闭"
        data-testid="account-modal-close-btn"
        onclick={closeModal}
      >
        ×
      </button>
    </div>

    <div class="bf-alm-body">
      {#if !accountStore.enrolled}
        <p class="bf-alm-desc">
          在电脑和手机上登录同一账号，同一局域网内的设备将自动加入您的设备组
        </p>

        <form class="bf-alm-form" data-testid="account-login-form" onsubmit={handleLogin}>
          <label class="bf-alm-field">
            <span>账号名称</span>
            <input
              type="text"
              class="bf-alm-input"
              data-testid="account-modal-name-input"
              placeholder="例如：我的工作账号"
              bind:value={accountNameInput}
            />
          </label>

          <label class="bf-alm-field">
            <span>安全口令</span>
            <input
              bind:this={passphraseEl}
              use:clearOnDestroy
              type="password"
              class="bf-alm-input"
              aria-label="安全口令"
              data-testid="account-modal-passphrase-input"
              placeholder="请输入安全口令（至少 4 位）"
              autocomplete="new-password"
              spellcheck={false}
              autocapitalize="off"
              autocorrect="off"
            />
          </label>

          <div class="bf-alm-actions">
            <button type="button" class="bf-alm-sec" disabled={busy} onclick={closeModal}>
              取消
            </button>
            <button
              type="submit"
              class="bf-alm-pri"
              data-testid="account-modal-submit-btn"
              disabled={busy}
            >
              {busy ? '登录中…' : '登录并开启自动入组'}
            </button>
          </div>
        </form>
      {:else}
        <div class="bf-alm-summary" data-testid="account-modal-summary">
          <button
            type="button"
            class="bf-alm-avatar-btn"
            title="更换头像"
            aria-label="更换头像"
            data-testid="account-modal-avatar-btn"
            onclick={() => (avatarEditorOpen = true)}
          >
            <AccountAvatar size={44} animated={true} bareInitial={true} />
            <span class="bf-alm-avatar-dot"></span>
          </button>
          <div class="bf-alm-who">
            <div class="bf-alm-who-top">
              <strong class="bf-alm-name" data-testid="account-modal-active-name">
                {accountStore.accountName}
              </strong>
              <span class="bf-alm-badge" data-testid="account-modal-status-badge">
                同账号自动入组已开启
              </span>
            </div>
            <span class="bf-alm-sub">
              {#if discoveredPeers.length > 0}
                已自动发现 {discoveredPeers.length} 台同账号设备
              {:else}
                在手机或其他电脑登录同一账号即可自动连接
              {/if}
            </span>
          </div>
        </div>

        <AccountQrCard open={isOpen} {busy} onNotice={(msg) => (notice = msg)} />

        <div class="bf-alm-card-acts">
          <button
            type="button"
            class="bf-alm-sec"
            data-testid="account-modal-edit-avatar-btn"
            disabled={busy}
            onclick={() => (avatarEditorOpen = true)}
          >
            更换头像
          </button>
          <span class="bf-alm-spacer"></span>
          <button
            type="button"
            class="bf-alm-danger"
            data-testid="account-modal-logout-btn"
            disabled={busy}
            onclick={() => void handleLogout()}
          >
            {busy ? '退出中…' : '退出登录'}
          </button>
        </div>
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
  onSaved={(av) => (notice = av ? '账号头像已更新并同步至同账号设备' : '已恢复默认头像')}
/>

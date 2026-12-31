import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { accountStore } from '../bindings/account.svelte';
import { connStore } from '../bindings/conn.svelte';
import { routerStore } from '../bindings/router.svelte';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import CompactLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import ProfileMenu from '../shells/wide/sidebar/ProfileMenu.svelte';

describe('BF-836 Slice 3-UI: Cross-platform multi-account entry parity (Desktop ProfileMenu, Mobile CompactLeftDrawer, Settings AgentAccountsPane)', () => {
  beforeEach(() => {
    delete (window as { bfHost?: unknown }).bfHost;
    connStore.status = 'offline';
    routerStore.accountLoginOpen = false;
    accountStore.enrolled = true;
    accountStore.accountName = 'Work Primary';
    accountStore.activeAccountId = 'acct_work';
    accountStore.accountCount = 2;
    accountStore.accounts = [
      { account_id: 'acct_work', label: 'Work Primary', group_tag_prefix: 'acct_work:', auth_epoch: 2, is_active: true },
      { account_id: 'acct_home', label: 'Home Lab', group_tag_prefix: 'acct_home:', auth_epoch: 1, is_active: false },
    ];
    accountStore.mobileVaultAccounts = [
      {
        accountId: 'acct_work', label: 'Work Primary', apiBaseUrl: 'http://127.0.0.1:41681',
        wsUrl: 'ws://127.0.0.1:41681/ws', authToken: 'tok_w', primaryDeviceName: 'Office PC', lastUsedAtMs: 1,
      },
      {
        accountId: 'acct_home', label: 'Home Lab', apiBaseUrl: 'http://127.0.0.1:41682',
        wsUrl: 'ws://127.0.0.1:41682/ws', authToken: 'tok_h', primaryDeviceName: 'Home PC', lastUsedAtMs: 2,
      },
    ];
  });

  afterEach(() => {
    routerStore.accountLoginOpen = false;
    delete (window as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('Desktop ProfileMenu probes quick-switch with mode=reject (no premature drain), opens Account modal on busy, & exposes Manage Accounts', async () => {
    const switchSpy = vi.spyOn(accountStore, 'switchAccount').mockResolvedValueOnce({ ok: true, active_account_id: 'acct_home' });
    const onOpenAccount = vi.fn();
    const onClose = vi.fn();

    render(ProfileMenu, {
      open: true,
      companionEnabled: false,
      onClose,
      onToggleCompanion: vi.fn(),
      onOpenAccount,
      onOpenSettings: vi.fn(),
    });

    expect(screen.getByTestId('profile-account-switcher')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('profile-quick-switch-acct_home'));
    expect(switchSpy).toHaveBeenCalledWith('acct_home', { mode: 'reject' });
    expect(onClose).toHaveBeenCalledTimes(1);

    // FE2-836: when busy on initial reject probe, opens Account modal showing 3-choice prompt without premature drain
    switchSpy.mockImplementationOnce(async (targetId) => {
      accountStore.pendingDrainSwitch = { accountId: targetId, busyBotIds: [201], errorMessage: 'busy' };
      return { ok: false, busy_bot_ids: [201], error_code: 'BF_CLUSTER_E_BOT_BUSY', error_message: 'busy' };
    });
    await fireEvent.click(screen.getByTestId('profile-quick-switch-acct_home'));
    expect(switchSpy).toHaveBeenLastCalledWith('acct_home', { mode: 'reject' });
    expect(onOpenAccount).toHaveBeenCalledTimes(1);

    await fireEvent.click(screen.getByTestId('profile-manage-accounts-btn'));
    expect(onOpenAccount).toHaveBeenCalledTimes(2);
  });

  it('Mobile CompactLeftDrawer avatar opens AccountLoginModal directly with concise count and zero duplicate login/switcher chrome (BF-862)', async () => {
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: true, hostPlatform: 'ios' };
    const onClose = vi.fn();
    const onOpenSubpage = vi.fn();

    render(CompactLeftDrawer, {
      open: true,
      onClose,
      onOpenSubpage,
      onOpenPair: vi.fn(),
    });

    expect(screen.queryByTestId('phone-drawer-account-switcher')).toBeNull();
    expect(screen.queryByTestId('phone-drawer-account-login-btn')).toBeNull();
    const avatarBtn = screen.getByTestId('phone-drawer-account-btn');
    expect(avatarBtn.textContent).toContain('Work Primary');
    expect(avatarBtn.textContent).toContain('2');

    await fireEvent.click(avatarBtn);
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(routerStore.accountLoginOpen).toBe(true);
    expect(onOpenSubpage).not.toHaveBeenCalled();
  });

  it('BF-1198: SettingsModal removes duplicate standalone Models & Accounts tab (multi-account lives in ProfileMenu / Drawer account header)', async () => {
    render(SettingsModal, { open: true, initialSection: 'prefs' });
    expect(screen.queryByTestId('settings-nav-accounts')).toBeNull();
    expect(screen.queryByTestId('settings-botflow-accounts-card')).toBeNull();
    expect(screen.getByTestId('settings-nav-permissions').textContent).toContain('模型与权限');
  });

  it('ProfileMenu derives active strictly from activeAccountId so stale is_active on old account still renders exactly 1 current badge (#3577)', () => {
    accountStore.activeAccountId = 'acct_home';
    accountStore.accounts = [
      { account_id: 'acct_work', label: 'Work Primary', group_tag_prefix: 'acct_work:', auth_epoch: 2, is_active: true },
      { account_id: 'acct_home', label: 'Home Lab', group_tag_prefix: 'acct_home:', auth_epoch: 3, is_active: false },
    ];

    const { container } = render(ProfileMenu, {
      open: true,
      companionEnabled: false,
      onClose: vi.fn(),
      onToggleCompanion: vi.fn(),
      onOpenAccount: vi.fn(),
      onOpenSettings: vi.fn(),
    });

    const activeRows = container.querySelectorAll('.bf-pm-acct-row.is-active');
    expect(activeRows).toHaveLength(1);
    const homeBtn = screen.getByTestId('profile-quick-switch-acct_home') as HTMLButtonElement;
    const workBtn = screen.getByTestId('profile-quick-switch-acct_work') as HTMLButtonElement;
    expect(homeBtn.classList.contains('is-active')).toBe(true);
    expect(homeBtn.disabled).toBe(true);
    expect(homeBtn.querySelector('.bf-pm-acct-tag')?.textContent?.trim()).toBe('当前');
    expect(workBtn.classList.contains('is-active')).toBe(false);
    expect(workBtn.disabled).toBe(false);
    expect(workBtn.querySelector('.bf-pm-acct-tag')?.textContent?.trim()).toBe('切换');
  });
});

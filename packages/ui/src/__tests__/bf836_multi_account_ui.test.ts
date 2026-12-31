import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { accountStore } from '../bindings/account.svelte';
import { connStore } from '../bindings/conn.svelte';
import AccountListSection from '../components/modals/AccountListSection.svelte';
import AccountLoginModal from '../components/modals/AccountLoginModal.svelte';
import { rpcClient } from '../rpc/client';
import { ACCOUNT_RPC_LINK_IDS } from '../rpc/host_bridge';
import ProfileMenu from '../shells/wide/sidebar/ProfileMenu.svelte';

class FakeAuthWebSocket {
  static readonly CONNECTING = 0;
  static readonly OPEN = 1;
  static readonly CLOSING = 2;
  static readonly CLOSED = 3;
  static instances: FakeAuthWebSocket[] = [];
  readyState = FakeAuthWebSocket.CONNECTING;
  sent: string[] = [];
  onopen: (() => void) | null = null;
  onmessage: ((ev: { data: string }) => void) | null = null;
  onclose: ((ev: { code: number }) => void) | null = null;
  onerror: (() => void) | null = null;

  constructor(public readonly url: string) { FakeAuthWebSocket.instances.push(this); }
  send(data: string): void { this.sent.push(data); }
  close(code = 1000): void {
    this.readyState = FakeAuthWebSocket.CLOSED;
    this.onclose?.({ code });
  }
  emitOpen(): void {
    this.readyState = FakeAuthWebSocket.OPEN;
    this.onopen?.();
  }
  emitJson(obj: Record<string, unknown>): void {
    this.onmessage?.({ data: JSON.stringify(obj) });
  }
}

function connectAuthedPushSocket(): FakeAuthWebSocket {
  FakeAuthWebSocket.instances = [];
  vi.stubGlobal('WebSocket', FakeAuthWebSocket);
  rpcClient.setSessionBarrier(accountStore.sessionBarrier);
  rpcClient.disconnectPush();
  rpcClient.connectPush();
  const ws = FakeAuthWebSocket.instances[0]!;
  ws.emitOpen();
  const hello = JSON.parse(ws.sent[0]!) as { id: number };
  ws.emitJson({ id: hello.id, ok: true, result: { boot_id: 'boot_work', server_push_seq: 7, replay_truncated: false } });
  return ws;
}

describe('BF-836 Slice 3-UI: AccountListSection & AccountLoginModal multi-account switcher + D5 drain prompt', () => {
  beforeEach(() => {
    delete (window as { bfHost?: unknown }).bfHost;
    connStore.status = 'offline';
    accountStore.enrolled = true;
    accountStore.accountName = 'Work Primary';
    accountStore.activeAccountId = 'acct_work';
    accountStore.accountCount = 2;
    accountStore.lastSwitchError = null;
    accountStore.pendingDrainSwitch = null;
    accountStore.switching = false;
    accountStore.mobileVaultAccounts = [];
    accountStore.accounts = [
      { account_id: 'acct_work', label: 'Work Primary', email_or_handle: 'work@example.test', group_tag_prefix: 'acct_work:', auth_epoch: 2, is_active: true },
      { account_id: 'acct_home', label: 'Home Lab', email_or_handle: 'home@example.test', group_tag_prefix: 'acct_home:', auth_epoch: 1, is_active: false },
    ];
  });

  afterEach(() => {
    rpcClient.disconnectPush();
    accountStore.pendingDrainSwitch = null;
    accountStore.lastSwitchError = null;
    accountStore.switching = false;
    delete (window as { bfHost?: unknown }).bfHost;
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  });

  it('renders saved accounts list with active pill (0 emoji) and probes initial switch with mode=reject (no premature drain)', async () => {
    const switchSpy = vi.spyOn(accountStore, 'switchAccount').mockResolvedValue({ ok: true, active_account_id: 'acct_home', auth_epoch: 3 });
    const onNotice = vi.fn();

    render(AccountListSection, { onNotice });
    expect(screen.getByTestId('account-row-acct_work')).toBeTruthy();
    expect(screen.getByTestId('account-row-acct_home')).toBeTruthy();
    expect(screen.getByTestId('account-active-badge').textContent?.trim()).toBe('当前使用');

    await fireEvent.click(screen.getByTestId('account-switch-btn-acct_home'));
    expect(switchSpy).toHaveBeenCalledWith('acct_home', { mode: 'reject' });
    expect(onNotice).toHaveBeenCalledWith('已切换当前账号');
  });

  it('requires inline confirmation before removing an account and forwards confirmAccountName', async () => {
    const removeSpy = vi.spyOn(accountStore, 'removeAccount').mockResolvedValue(true);
    const onNotice = vi.fn();

    render(AccountListSection, { onNotice });
    await fireEvent.click(screen.getByTestId('account-remove-btn-acct_home'));
    expect(removeSpy).not.toHaveBeenCalled();

    const confirmBtn = screen.getByTestId('account-remove-confirm-acct_home');
    await fireEvent.click(confirmBtn);
    expect(removeSpy).toHaveBeenCalledWith('acct_home', { confirmAccountName: 'Home Lab' });
    expect(onNotice).toHaveBeenCalledWith('已移除该账号');
  });

  it('FE2-836: busy initial reject opens 3-choice prompt; Cancel is 100% non-mutating (0 RPCs), Wait=drain(3000ms), Force=force', async () => {
    const onNotice = vi.fn();
    const switchSpy = vi.spyOn(accountStore, 'switchAccount').mockImplementation(async (targetId, opts) => {
      if (opts?.mode === 'reject') {
        accountStore.pendingDrainSwitch = {
          accountId: targetId,
          busyBotIds: [101, 102],
          errorMessage: '当前有 2 个智能体正在执行任务',
        };
        accountStore.lastSwitchError = '当前有 2 个智能体正在执行任务';
        return { ok: false, busy_bot_ids: [101, 102], error_code: 'BF_CLUSTER_E_BOT_BUSY', error_message: '当前有 2 个智能体正在执行任务' };
      }
      return { ok: true, active_account_id: targetId };
    });

    render(AccountListSection, { onNotice });
    await fireEvent.click(screen.getByTestId('account-switch-btn-acct_home'));
    expect(switchSpy).toHaveBeenCalledTimes(1);
    expect(switchSpy).toHaveBeenNthCalledWith(1, 'acct_home', { mode: 'reject' });
    expect(screen.getByTestId('account-drain-prompt')).toBeTruthy();
    expect(screen.getByTestId('account-drain-prompt').textContent).toContain('2 个智能体');
    expect(screen.queryByTestId('account-list-error')).toBeNull();

    // Cancel MUST be 100% local & non-mutating: 0 additional switchAccount / RPC calls!
    const cancelSpy = vi.spyOn(accountStore, 'cancelPendingSwitch');
    await fireEvent.click(screen.getByTestId('account-drain-cancel-btn'));
    expect(cancelSpy).toHaveBeenCalledTimes(1);
    expect(switchSpy).toHaveBeenCalledTimes(1);
    expect(accountStore.pendingDrainSwitch).toBeNull();
    expect(accountStore.lastSwitchError).toBeNull();
    expect(accountStore.activeAccountId).toBe('acct_work');
    expect(onNotice).toHaveBeenCalledWith('已取消账号切换');

    // Re-trigger busy prompt, then verify Wait (mode='drain', drainGraceMs: 3000) & Force (mode='force')
    await fireEvent.click(screen.getByTestId('account-switch-btn-acct_home'));
    expect(screen.getByTestId('account-drain-prompt')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('account-drain-wait-btn'));
    expect(switchSpy).toHaveBeenLastCalledWith('acct_home', { mode: 'drain', drainGraceMs: 3000 });

    await fireEvent.click(screen.getByTestId('account-drain-force-btn'));
    expect(switchSpy).toHaveBeenLastCalledWith('acct_home', { mode: 'force' });
  });

  it('embeds AccountListSection inside AccountLoginModal and allows switching to Add Account tab', async () => {
    const addSpy = vi.spyOn(accountStore, 'addAccount').mockResolvedValue({ ok: true });

    render(AccountLoginModal, { open: true, onClose: vi.fn() });
    expect(screen.getByTestId('account-list-section')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('account-modal-tab-add'));
    const nameInput = screen.getByTestId('account-modal-name-input') as HTMLInputElement;
    const passInput = screen.getByTestId('account-modal-passphrase-input') as HTMLInputElement;
    await fireEvent.input(nameInput, { target: { value: 'Second Acct' } });
    passInput.value = 'pass-9876';

    await fireEvent.submit(screen.getByTestId('account-login-form'));
    expect(addSpy).toHaveBeenCalledWith({ accountName: 'Second Acct', passphrase: 'pass-9876' });
    expect(passInput.value).toBe('');
  });

  it('derives active strictly from activeAccountId so stale is_active on old account still renders exactly 1 current badge (#3577)', () => {
    accountStore.activeAccountId = 'acct_home';
    accountStore.accounts = [
      { account_id: 'acct_work', label: 'Work Primary', email_or_handle: 'work@example.test', group_tag_prefix: 'acct_work:', auth_epoch: 2, is_active: true },
      { account_id: 'acct_home', label: 'Home Lab', email_or_handle: 'home@example.test', group_tag_prefix: 'acct_home:', auth_epoch: 3, is_active: false },
    ];

    render(AccountListSection, {});
    const badges = screen.getAllByTestId('account-active-badge');
    expect(badges).toHaveLength(1);
    const homeRow = screen.getByTestId('account-row-acct_home');
    const workRow = screen.getByTestId('account-row-acct_work');
    expect(homeRow.classList.contains('is-active')).toBe(true);
    expect(homeRow.querySelector('[data-testid="account-active-badge"]')).toBeTruthy();
    expect(workRow.classList.contains('is-active')).toBe(false);
    expect(workRow.querySelector('[data-testid="account-active-badge"]')).toBeNull();
    expect(screen.getByTestId('account-switch-btn-acct_work')).toBeTruthy();
  });

  it('FE2-836 R2.1: AccountListSection -209022 busy reject & Cancel keeps WS authed, epoch unchanged, 0 disposeViews, single localized prompt', async () => {
    const disposeViews = vi.fn(async () => ({ ok: true }));
    const setActive = vi.fn(async () => ({ ok: true }));
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: false, disposeAccountViews: disposeViews, setActiveAccount: setActive };
    const ws = connectAuthedPushSocket();
    expect(rpcClient.isPushAuthed()).toBe(true);
    const epochBefore = rpcClient.getSessionEpoch();

    const sentReqs: Array<{ linkId: number; params: Record<string, unknown> }> = [];
    vi.stubGlobal('fetch', vi.fn(async (_url: string, init?: RequestInit) => {
      const bodyStr = init?.body instanceof Uint8Array ? new TextDecoder().decode(init.body) : String(init?.body ?? '{}');
      sentReqs.push(JSON.parse(bodyStr) as { linkId: number; params: Record<string, unknown> });
      return new Response(
        JSON.stringify({ ok: false, error: { code: -209022, name: 'BF_CLUSTER_E_BOT_BUSY', message: 'active turns running' } }),
        { status: 200 },
      );
    }));

    const onNotice = vi.fn();
    render(AccountListSection, { onNotice });
    await fireEvent.click(screen.getByTestId('account-switch-btn-acct_home'));
    const prompt = await screen.findByTestId('account-drain-prompt');

    expect(sentReqs).toHaveLength(1);
    expect(sentReqs[0]).toEqual(
      expect.objectContaining({
        linkId: ACCOUNT_RPC_LINK_IDS['dev.account.switch'],
        params: { target_account_id: 'acct_home', mode: 'reject' },
      }),
    );
    expect(rpcClient.isPushAuthed()).toBe(true);
    expect(ws.readyState).toBe(FakeAuthWebSocket.OPEN);
    expect(rpcClient.getSessionEpoch()).toBe(epochBefore);
    expect(accountStore.sessionBarrier.sessionEpoch).toBe(epochBefore);
    expect(disposeViews).not.toHaveBeenCalled();

    expect(prompt.textContent).toContain('当前有运行中的智能体，请确认切换方式');
    expect(prompt.textContent).not.toContain('active turns running');
    expect(screen.queryByTestId('account-list-error')).toBeNull();

    await fireEvent.click(screen.getByTestId('account-drain-cancel-btn'));
    expect(sentReqs).toHaveLength(1);
    expect(disposeViews).not.toHaveBeenCalled();
    expect(rpcClient.isPushAuthed()).toBe(true);
    expect(ws.readyState).toBe(FakeAuthWebSocket.OPEN);
    expect(rpcClient.getSessionEpoch()).toBe(epochBefore);
    expect(accountStore.activeAccountId).toBe('acct_work');
    expect(accountStore.pendingDrainSwitch).toBeNull();
    expect(onNotice).toHaveBeenCalledWith('已取消账号切换');
  });

  it('FE2-836 R2.1: ProfileMenu -209022 busy reject -> modal prompt -> Cancel keeps WS authed, epoch unchanged, 0 disposeViews, localized count prompt', async () => {
    const disposeViews = vi.fn(async () => ({ ok: true }));
    const setActive = vi.fn(async () => ({ ok: true }));
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: false, disposeAccountViews: disposeViews, setActiveAccount: setActive };
    const ws = connectAuthedPushSocket();
    expect(rpcClient.isPushAuthed()).toBe(true);
    const epochBefore = rpcClient.getSessionEpoch();

    const sentReqs: Array<{ linkId: number; params: Record<string, unknown> }> = [];
    vi.stubGlobal('fetch', vi.fn(async (_url: string, init?: RequestInit) => {
      const bodyStr = init?.body instanceof Uint8Array ? new TextDecoder().decode(init.body) : String(init?.body ?? '{}');
      sentReqs.push(JSON.parse(bodyStr) as { linkId: number; params: Record<string, unknown> });
      return new Response(
        JSON.stringify({ ok: true, result: { ok: false, code: -209022, active_turn_count: 2, message: 'active turns running' } }),
        { status: 200 },
      );
    }));

    const onOpenAccount = vi.fn();
    render(ProfileMenu, {
      open: true,
      companionEnabled: false,
      onClose: vi.fn(),
      onToggleCompanion: vi.fn(),
      onOpenAccount,
      onOpenSettings: vi.fn(),
    });
    await fireEvent.click(screen.getByTestId('profile-quick-switch-acct_home'));
    await vi.waitFor(() => expect(onOpenAccount).toHaveBeenCalledTimes(1));

    expect(sentReqs).toHaveLength(1);
    expect(rpcClient.isPushAuthed()).toBe(true);
    expect(ws.readyState).toBe(FakeAuthWebSocket.OPEN);
    expect(rpcClient.getSessionEpoch()).toBe(epochBefore);
    expect(disposeViews).not.toHaveBeenCalled();

    render(AccountListSection, {});
    const prompt = screen.getByTestId('account-drain-prompt');
    expect(prompt.textContent).toContain('当前有 2 个智能体正在执行任务');
    expect(prompt.textContent).not.toContain('active turns running');
    expect(screen.queryByTestId('account-list-error')).toBeNull();

    await fireEvent.click(screen.getByTestId('account-drain-cancel-btn'));
    expect(sentReqs).toHaveLength(1);
    expect(disposeViews).not.toHaveBeenCalled();
    expect(rpcClient.isPushAuthed()).toBe(true);
    expect(ws.readyState).toBe(FakeAuthWebSocket.OPEN);
    expect(rpcClient.getSessionEpoch()).toBe(epochBefore);
    expect(accountStore.activeAccountId).toBe('acct_work');
  });
});

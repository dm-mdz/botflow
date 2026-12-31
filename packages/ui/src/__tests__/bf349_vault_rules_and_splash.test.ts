import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { FRAME_FLAGS } from '@botflow/core/protocol';
import { dismissBootSplash } from '../lib/boot_splash';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { connStore } from '../bindings/conn.svelte';
import { normalizeSettingsTab, routerStore } from '../bindings/router.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import AppModals from '../app/AppModals.svelte';
import BotExecPermsPane from '../components/settings/settings/BotExecPermsPane.svelte';
import SecuritySettingsPane from '../components/settings/settings/SecuritySettingsPane.svelte';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import { mockRpcTransport } from './test_harness';

async function readUiTextFile(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

describe('BF-349 & BF-356: Standalone Vault page, flat Bot Rules & Budget, auto SecureStoreModal, and zero-delay boot splash', () => {
  beforeEach(() => {
    connStore.status = 'connected';
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-1',
        name: 'BotFlow 三期',
        description: '',
        workspacePath: '/tmp/proj-1',
        archived: false,
        managerBotId: 10,
        stages: [],
        homeModulesOrder: [],
      },
      {
        id: 2,
        projUid: 'proj-2',
        name: '视频流水线',
        description: '',
        workspacePath: '/tmp/proj-2',
        archived: false,
        managerBotId: 20,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 10,
        projId: 1,
        groupId: null,
        roleId: null,
        role: 'director',
        name: '研发工头',
        vendor: 'claude',
        model: 'claude-sonnet-4-6',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: true,
        execDeviceId: '',
        sortOrder: 0,
        pinned: false,
        hidden: false,
        handoffSummary: '',
        handoffSummaryEnabled: true,
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
  });

  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('SettingsModal exposes standalone Password Vault nav item with badge, zero-plaintext table, search, add/edit/delete', async () => {
    expect(normalizeSettingsTab('vault')).toBe('vault');

    let vaultRows = [
      {
        ref_id: 'vlt_gh_01',
        scope: 'https://github.com',
        username: 'dev-user',
        note: 'GitHub 发布账号',
        source: 'manual',
        updated_ms: 1700000000000,
      },
      {
        ref_id: 'vlt_ssh_02',
        scope: 'ssh://192.168.1.5',
        username: 'root',
        note: '构建机 SSH',
        source: 'ai_submit',
        updated_ms: 1700000005000,
      },
    ];
    const rpcLog: Array<{ method: string; flags: number; params: Record<string, unknown> }> = [];

    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params?: Record<string, unknown>;
      };
      const params = body.params ?? {};
      rpcLog.push({ method: req.method, flags: req.frameFlags, params });

      if (req.method === 'sec.vault.list') {
        return { ok: true, result: { items: vaultRows.map((r) => ({ ...r })) } };
      }
      if (req.method === 'sec.vault.upsert') {
        const refId = typeof params.ref_id === 'string' && params.ref_id ? params.ref_id : 'vlt_new_03';
        const existing = vaultRows.find((r) => r.ref_id === refId);
        if (existing) {
          vaultRows = vaultRows.map((r) =>
            r.ref_id === refId
              ? {
                  ...r,
                  scope: String(params.scope ?? r.scope),
                  username: String(params.username ?? r.username),
                  note: String(params.note ?? r.note),
                }
              : r,
          );
        } else {
          vaultRows = [
            ...vaultRows,
            {
              ref_id: refId,
              scope: String(params.scope ?? ''),
              username: String(params.username ?? ''),
              note: String(params.note ?? ''),
              source: 'manual',
              updated_ms: Date.now(),
            },
          ];
        }
        return { ok: true, result: { ref_id: refId } };
      }
      if (req.method === 'sec.vault.delete') {
        const targetId = String(params.ref_id ?? '');
        vaultRows = vaultRows.filter((r) => r.ref_id !== targetId);
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    routerStore.settingsOpen = true;
    const modal = render(SettingsModal, { open: true });

    await waitFor(() => {
      expect(screen.getByTestId('settings-nav-vault-badge').textContent?.trim()).toBe('2');
    });

    await fireEvent.click(screen.getByTestId('settings-nav-vault'));
    const pane = screen.getByTestId('settings-vault-pane');
    expect(pane.textContent).not.toContain('查看明文');
    expect(screen.getByTestId('vault-mask-vlt_gh_01').textContent).toContain('••••••••');

    // Search filter
    const search = screen.getByTestId('vault-search-input') as HTMLInputElement;
    await fireEvent.input(search, { target: { value: 'github' } });
    expect(screen.getByTestId('vault-row-vlt_gh_01')).toBeTruthy();
    expect(screen.queryByTestId('vault-row-vlt_ssh_02')).toBeNull();
    await fireEvent.input(search, { target: { value: '' } });

    // Add new credential with uncontrolled password wiped immediately
    await fireEvent.click(screen.getByTestId('vault-add-btn'));
    await fireEvent.input(screen.getByTestId('vault-scope-input'), {
      target: { value: 'https://gitea.local:3000' },
    });
    await fireEvent.input(screen.getByTestId('vault-username-input'), {
      target: { value: 'builder' },
    });
    const secretIn = screen.getByTestId('vault-secret-input') as HTMLInputElement;
    secretIn.value = 'super-secret-pass';
    await fireEvent.input(screen.getByTestId('vault-note-input'), {
      target: { value: '私有代码仓' },
    });
    await fireEvent.click(screen.getByTestId('vault-save-btn'));

    await waitFor(() => {
      expect(screen.getByTestId('vault-row-vlt_new_03')).toBeTruthy();
      expect(screen.getByTestId('settings-nav-vault-badge').textContent?.trim()).toBe('3');
    });
    expect(secretIn.value).toBe('');
    const addCall = rpcLog.find(
      (c) => c.method === 'sec.vault.upsert' && c.params.scope === 'https://gitea.local:3000',
    );
    expect(addCall?.flags).toBe(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);

    // Edit existing credential without changing secret
    await fireEvent.click(screen.getByTestId('vault-edit-btn-vlt_gh_01'));
    await fireEvent.input(screen.getByTestId('vault-note-input'), {
      target: { value: '更新后的备注' },
    });
    await fireEvent.click(screen.getByTestId('vault-save-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('vault-row-vlt_gh_01').textContent).toContain('更新后的备注');
    });

    // Delete credential
    await fireEvent.click(screen.getByTestId('vault-delete-btn-vlt_ssh_02'));
    await waitFor(() => {
      expect(screen.queryByTestId('vault-row-vlt_ssh_02')).toBeNull();
      expect(screen.getByTestId('settings-nav-vault-badge').textContent?.trim()).toBe('2');
    });
    expect(rpcLog.some((c) => c.method === 'sec.vault.delete' && c.params.ref_id === 'vlt_ssh_02')).toBe(
      true,
    );

    modal.unmount();
  });

  // BF-484 (03_LLD §2.3 #3):
  // Old expectation: BotExecPermsPane exposed 3 subtabs (bot-exec-tab-models / budget / delegate) and loaded budget on tab switch.
  // New expectation: BotExecPermsPane flattens directly to project selector + BotModelSubTab (no redundant nested tabs or vault tab), while SecuritySettingsPane hosts workspace dir, browser ACL & remote control policy.
  it('BotExecPermsPane provides project selector directly over BotModelSubTab and SecuritySettingsPane hosts security rules', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.browser.acl.list') return { ok: true, result: { rules: [] } };
      if (req.method === 'dev.remote_control.policy') {
        return { ok: true, result: { allow_desktop_takeover: false, active_sessions: 0 } };
      }
      return { ok: true, result: { items: [] } };
    });

    const view = render(BotExecPermsPane, { projId: 1 });
    expect(screen.queryByTestId('bot-exec-tab-models')).toBeNull();
    expect(screen.queryByTestId('bot-exec-tab-budget')).toBeNull();
    expect(screen.queryByTestId('bot-exec-tab-delegate')).toBeNull();
    expect(screen.queryByTestId('vault-subtab-vault')).toBeNull();

    const projSel = screen.getByTestId('bot-rules-proj-select') as HTMLSelectElement;
    expect(projSel.value).toBe('1');
    expect(view.container.textContent).toContain('研发工头');

    await fireEvent.change(projSel, { target: { value: '2' } });
    expect(projSel.value).toBe('2');
    view.unmount();

    const secView = render(SecuritySettingsPane, { projId: 1 });
    expect(screen.getByTestId('settings-security-pane')).toBeTruthy();
    expect(screen.queryByTestId('remote-control-policy-toggle')).toBeNull();
    expect(secView.container.textContent).toContain('/tmp/proj-1');
    secView.unmount();
  });

  it('AppModals auto-opens SecureStoreModal on new secure_store todo without duplicates and submits scope/username/note/remember', async () => {
    let submittedParams: Record<string, unknown> | null = null;
    let submittedFlags = 0;
    let vaultListCalls = 0;
    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params?: Record<string, unknown>;
      };
      if (req.method === 'sec.vault.submit') {
        submittedParams = body.params ?? {};
        submittedFlags = req.frameFlags;
        return { ok: true, result: { ok: true } };
      }
      if (req.method === 'sec.vault.list') {
        vaultListCalls += 1;
        return { ok: true, result: { items: [] } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(AppModals, {
      notifOpen: false,
      onCloseNotif: () => {},
      onJumpTodo: () => {},
      onAnswerTodo: () => {},
    });

    // Push a new secure_store todo from AI
    todosStore.items = [
      {
        id: 'todo_sec_88',
        projId: 1,
        convId: 3,
        botId: 10,
        kind: 'secure_store',
        title: '登录内部代码仓',
        detail: '需要私有 Gitea 口令',
        vaultKey: 'gitea_local',
        scopePattern: 'https://gitea.local:3000',
        username: 'dev_ops',
        createdAtMs: Date.now(),
      },
    ];

    // Auto-opens SecureStoreModal immediately
    await waitFor(() => {
      expect(routerStore.secureStoreTodoId).toBe('todo_sec_88');
      expect(screen.getByTestId('secure-store-modal')).toBeTruthy();
    });
    expect(screen.getByTestId('secure-store-source').textContent).toContain('研发工头');
    expect((screen.getByTestId('secure-store-scope-input') as HTMLInputElement).value).toBe(
      'https://gitea.local:3000',
    );
    expect((screen.getByTestId('secure-store-username-input') as HTMLInputElement).value).toBe(
      'dev_ops',
    );
    expect((screen.getByTestId('secure-store-note-input') as HTMLInputElement).value).toBe(
      '需要私有 Gitea 口令',
    );

    // Closing does not re-auto-open the same todo id
    await fireEvent.click(screen.getByRole('button', { name: '取消' }));
    await waitFor(() => {
      expect(routerStore.secureStoreTodoId).toBeNull();
    });

    // Manually re-open and submit with secret
    routerStore.openSecureStoreModal('todo_sec_88');
    const secretIn = (await screen.findByTestId('secure-store-secret-input')) as HTMLInputElement;
    secretIn.value = 'my-gitea-secret';
    await fireEvent.click(screen.getByRole('button', { name: '加密提交' }));

    await waitFor(() => {
      expect(submittedParams).not.toBeNull();
      expect(submittedFlags).toBe(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);
      expect(secretIn.value).toBe('');
      expect(routerStore.secureStoreTodoId).toBeNull();
    });
    expect(submittedParams).toMatchObject({
      todo_id: 'todo_sec_88',
      vault_key: 'gitea_local',
      scope: 'https://gitea.local:3000',
      username: 'dev_ops',
      note: '需要私有 Gitea 口令',
      remember: true,
    });
    expect(vaultStore.dirty).toBe(true);
    // Opening SettingsModal after vault submit automatically refreshes vault list & badge
    routerStore.openSettings('vault');
    await waitFor(() => {
      expect(vaultListCalls).toBeGreaterThanOrEqual(1);
    });

    view.unmount();
  });

  it('BF-356: dismissBootSplash fades out immediately without artificial delay and index.html includes theme-aware splash', async () => {
    vi.useFakeTimers();
    const splashEl = document.createElement('div');
    splashEl.id = 'bf-boot-splash';
    document.body.appendChild(splashEl);

    const ok = dismissBootSplash(document);
    expect(ok).toBe(true);
    // Immediately receives .is-hidden on the exact same tick (zero artificial delay)
    expect(splashEl.classList.contains('is-hidden')).toBe(true);

    // Removes from DOM after fallback duration
    vi.advanceTimersByTime(250);
    expect(document.getElementById('bf-boot-splash')).toBeNull();

    const indexHtml = await readUiTextFile('index.html');
    expect(indexHtml).toContain('id="bf-boot-splash"');
    expect(indexHtml).toContain('#111318');
    expect(indexHtml).toContain('#f6f7f9');
    expect(indexHtml).toContain('prefers-color-scheme: dark');
    expect(indexHtml).toContain('bf-boot-canvas');
    expect(indexHtml).not.toContain('bf-splash-glow');
    expect(indexHtml).toContain('boot-theme.js');

    const bootThemeJs = await readUiTextFile('public/boot-theme.js');
    expect(bootThemeJs).toContain('bf.prefs.theme');
    expect(bootThemeJs).toContain('data-theme');
  });

  it('BF-349 C-core wire contract: kind="secure_input" via sec.todo.list & TOPIC_TODO lightweight push auto-opens & backfills SecureStoreModal and submits ticket_id', async () => {
    todosStore.init();
    todosStore.items = [];
    routerStore.secureStoreTodoId = null;

    const fullDetailJson = JSON.stringify({
      ticket_id: 'tk_1',
      scope: 'https://github.com',
      username: 'alice',
      note: 'token',
      reason: 'login',
    });
    const listRow = {
      todo_id: 'todo_ci_101',
      kind: 'secure_input',
      status: 'open',
      proj_id: 1,
      conv_id: 3,
      bot_id: 10,
      title: 'GitHub PAT',
      detail_json: fullDetailJson,
    };

    let listCalls = 0;
    let submittedParams: Record<string, unknown> | null = null;
    let submittedFlags = 0;
    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params?: Record<string, unknown>;
      };
      if (req.method === 'sec.todo.list') {
        listCalls += 1;
        return { ok: true, result: { items: [listRow] } };
      }
      if (req.method === 'sec.vault.submit') {
        submittedParams = body.params ?? {};
        submittedFlags = req.frameFlags;
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    // Path 1: sec.todo.list returns kind="secure_input" + detail_json directly
    await todosStore.refresh();
    expect(todosStore.items).toHaveLength(1);
    expect(todosStore.items[0]).toMatchObject({
      id: 'todo_ci_101',
      kind: 'secure_store',
      ticketId: 'tk_1',
      scopePattern: 'https://github.com',
      username: 'alice',
      detail: 'token',
    });

    // Reset & test Path 2: real lightweight TOPIC_TODO push without detail_json -> auto-opens modal & backfills via sec.todo.list
    todosStore.items = [];
    listCalls = 0;
    const view = render(AppModals, {
      notifOpen: false,
      onCloseNotif: () => {},
      onJumpTodo: () => {},
      onAnswerTodo: () => {},
    });

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TODO,
      payload: {
        action: 'upsert',
        todo_id: 'todo_ci_101',
        kind: 'secure_input',
        status: 'open',
        proj_id: 1,
        conv_id: 3,
        bot_id: 10,
        title: 'GitHub PAT',
      },
    });

    await waitFor(() => {
      expect(screen.getByTestId('secure-store-modal')).toBeTruthy();
      expect(listCalls).toBe(1);
      expect((screen.getByTestId('secure-store-scope-input') as HTMLInputElement).value).toBe(
        'https://github.com',
      );
      expect((screen.getByTestId('secure-store-username-input') as HTMLInputElement).value).toBe(
        'alice',
      );
      expect((screen.getByTestId('secure-store-note-input') as HTMLInputElement).value).toBe(
        'token',
      );
    });

    const secretIn = screen.getByTestId('secure-store-secret-input') as HTMLInputElement;
    secretIn.value = 'ghp_real_secret_42';
    await fireEvent.click(screen.getByRole('button', { name: '加密提交' }));

    await waitFor(() => {
      expect(submittedParams).not.toBeNull();
      expect(submittedFlags).toBe(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);
      expect(secretIn.value).toBe('');
      expect(routerStore.secureStoreTodoId).toBeNull();
    });
    expect(submittedParams).toMatchObject({
      ticket_id: 'tk_1',
      todo_id: 'todo_ci_101',
      secret_value: 'ghp_real_secret_42',
      scope: 'https://github.com',
      username: 'alice',
      note: 'token',
    });
    view.unmount();
  });
});

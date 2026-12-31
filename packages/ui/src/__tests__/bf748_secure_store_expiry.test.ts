import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { BF_ERRORS } from '@botflow/core/protocol';
import { FRAME_FLAGS } from '@botflow/core/protocol';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { todosStore, type TodoItem } from '../bindings/todos.svelte';
import AppModals from '../app/AppModals.svelte';
import SecureStoreModal from '../components/modals/SecureStoreModal.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function makeSecureTodo(overrides: Partial<TodoItem> = {}): TodoItem {
  return {
    id: 'sec_748_1',
    projId: 1,
    convId: 101,
    botId: 10,
    kind: 'secure_store',
    title: 'GitHub 发布凭据',
    detail: '用于拉取仓库',
    status: 'pending',
    vaultKey: 'vlt_gh_748',
    scopePattern: 'https://github.com',
    username: 'release-bot',
    botName: '研发工头',
    createdAtMs: Date.now(),
    ...overrides,
  };
}

describe('BF-748: Desktop SecureStoreModal 5-minute TTL hint & live expiry alert', () => {
  beforeEach(() => {
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    todosStore.items = [];
    routerStore.secureStoreTodoId = null;
  });

  afterEach(() => {
    routerStore.secureStoreTodoId = null;
    todosStore.items = [];
    prefsStore.setLang('zh-CN');
    vi.restoreAllMocks();
  });

  it('shows 5-minute TTL hint on pending todo and submits cleanly without expiry flash', async () => {
    const todo = makeSecureTodo();
    todosStore.items = [todo];
    routerStore.secureStoreTodoId = todo.id;

    let sawExpiryFlash = false;
    const submitSpy = vi.spyOn(todosStore, 'submitSecureStore').mockImplementation(async (id) => {
      // Simulate backend/store evicting the todo during in-flight submit before closeModal()
      todosStore.items = todosStore.items.filter((t) => String(t.id) !== String(id));
      await tick();
      if (screen.queryByTestId('secure-store-error')) {
        sawExpiryFlash = true;
      }
    });

    const view = render(SecureStoreModal);

    const ttlHint = screen.getByTestId('secure-store-ttl-hint');
    expect(ttlHint.textContent).toContain('安全票据有效期 5 分钟，超时请重新发起。');
    expect(screen.queryByTestId('secure-store-error')).toBeNull();

    const secretInput = screen.getByTestId('secure-store-secret-input') as HTMLInputElement;
    secretInput.value = 'top-secret-token-748';
    const submitBtn = view.container.querySelector('button[type="submit"]') as HTMLButtonElement;
    expect(submitBtn.disabled).toBe(false);

    await fireEvent.submit(screen.getByTestId('secure-store-modal'));
    await waitFor(() => {
      expect(submitSpy).toHaveBeenCalledTimes(1);
      expect(routerStore.secureStoreTodoId).toBeNull();
    });
    expect(sawExpiryFlash).toBe(false);
    expect(secretInput.value).toBe('');
    view.unmount();
  });

  it('shows explicit alert, clears secret input, disables submit, and rejects direct form submit when todo is removed while open', async () => {
    const todo = makeSecureTodo({ id: 'sec_748_evicted' });
    todosStore.items = [todo];
    routerStore.secureStoreTodoId = todo.id;
    const submitSpy = vi.spyOn(todosStore, 'submitSecureStore').mockResolvedValue(undefined);
    mockRpcTransport(async () => ({ ok: true, result: {} }));

    const view = render(SecureStoreModal);
    const secretInput = screen.getByTestId('secure-store-secret-input') as HTMLInputElement;
    secretInput.value = 'typed-before-expiry';
    const submitBtn = view.container.querySelector('button[type="submit"]') as HTMLButtonElement;
    expect(submitBtn.disabled).toBe(false);

    // Todo expires / gets evicted from todosStore while modal stays open
    todosStore.items = [];
    await tick();

    const alertEl = screen.getByTestId('secure-store-error');
    expect(alertEl.getAttribute('role')).toBe('alert');
    expect(alertEl.textContent).toContain('该凭据请求已超过 5 分钟有效期或已失效，请关闭后重新发起');
    expect(secretInput.value).toBe('');
    expect(submitBtn.disabled).toBe(true);

    // Direct form submit must NOT silently no-op; keeps explicit error and clears any typed value
    secretInput.value = 'typed-after-expiry';
    await fireEvent.submit(screen.getByTestId('secure-store-modal'));
    await tick();
    expect(secretInput.value).toBe('');
    expect(screen.getByTestId('secure-store-error').textContent).toContain(
      '该凭据请求已超过 5 分钟有效期或已失效，请关闭后重新发起',
    );
    expect(submitSpy).not.toHaveBeenCalled();

    // en-US locale parity: zero CJK in TTL hint & expiry alert
    prefsStore.setLang('en-US');
    await tick();
    expect(screen.getByTestId('secure-store-ttl-hint').textContent).toContain('5 minutes');
    expect(screen.getByTestId('secure-store-ttl-hint').textContent).not.toMatch(/[\u4e00-\u9fff]/);
    expect(screen.getByTestId('secure-store-error').textContent).toContain('5-minute');
    expect(screen.getByTestId('secure-store-error').textContent).not.toMatch(/[\u4e00-\u9fff]/);
    view.unmount();
  });

  it('treats C-core status="open" as active, then shows explicit alert, clears secret input, and disables submit when todo transitions to status="expired" while open', async () => {
    const todo = makeSecureTodo({ id: 'sec_748_status', status: 'open' });
    todosStore.items = [todo];
    routerStore.secureStoreTodoId = todo.id;

    const view = render(SecureStoreModal);
    expect(screen.queryByTestId('secure-store-error')).toBeNull();
    const secretInput = screen.getByTestId('secure-store-secret-input') as HTMLInputElement;
    secretInput.value = 'sensitive-value';
    const submitBtn = view.container.querySelector('button[type="submit"]') as HTMLButtonElement;
    expect(submitBtn.disabled).toBe(false);

    todosStore.items = [{ ...todo, status: 'expired' }];
    await tick();

    const alertEl = screen.getByTestId('secure-store-error');
    expect(alertEl.getAttribute('role')).toBe('alert');
    expect(alertEl.textContent).toContain('该凭据请求已超过 5 分钟有效期或已失效，请关闭后重新发起');
    expect(secretInput.value).toBe('');
    expect(submitBtn.disabled).toBe(true);
    view.unmount();
  });

  it('QA R1224-234725 P1 (transport): real todosStore.submitSecureStore propagates BF_SEC_E_TICKET_USED (-202002) + in-flight todo_expired push & BF_SEC_E_TODO_GONE (-202003) without closing modal, while genuine success closes with 0 flash', async () => {
    todosStore.init();

    // 1) BF_SEC_E_TICKET_USED (-202002) + in-flight todo_expired push -> modal stays OPEN, alert visible, secret cleared, submit disabled, todo evicted
    const todoUsed = makeSecureTodo({ id: 'sec_748_used', ticketId: 'tk_used_748', status: 'open' });
    todosStore.items = [todoUsed];
    routerStore.secureStoreTodoId = todoUsed.id;

    mockRpcTransport(async (req) => {
      if (req.method === 'sec.vault.submit') {
        await pushRouter.handleMessage({
          topic: TOPICS.TOPIC_TODO,
          payload: { event: 'todo_expired', todo_id: todoUsed.id },
        });
        return {
          ok: false,
          error: {
            code: BF_ERRORS.BF_SEC_E_TICKET_USED,
            name: 'BF_SEC_E_TICKET_USED',
            message: 'ticket expired or already used',
          },
        };
      }
      if (req.method === 'sec.todo.list') return { ok: true, result: { items: [] } };
      return { ok: true, result: {} };
    });

    const appModalProps = {
      notifOpen: false,
      onCloseNotif: () => {},
      onJumpTodo: () => {},
      onAnswerTodo: () => {},
    };
    const vUsed = render(AppModals, appModalProps);
    const usedSecret = screen.getByTestId('secure-store-secret-input') as HTMLInputElement;
    usedSecret.value = 'real-secret-expired-inflight';
    await fireEvent.submit(screen.getByTestId('secure-store-modal'));

    await waitFor(() => {
      const alert = screen.getByTestId('secure-store-error');
      expect(alert.getAttribute('role')).toBe('alert');
      expect(alert.textContent).toContain('该凭据请求已超过 5 分钟有效期或已失效，请关闭后重新发起');
    });
    expect(routerStore.secureStoreTodoId).toBe(todoUsed.id);
    expect(screen.getByTestId('secure-store-modal')).toBeTruthy();
    expect(usedSecret.value).toBe('');
    expect(todosStore.getById(todoUsed.id)).toBeUndefined();
    expect((vUsed.container.querySelector('[data-testid="secure-store-modal"] button[type="submit"]') as HTMLButtonElement).disabled).toBe(true);
    vUsed.unmount();

    // 2) BF_SEC_E_TODO_GONE (-202003) -> modal stays OPEN, alert visible, secret cleared, submit disabled, todo evicted
    const todoGone = makeSecureTodo({ id: 'sec_748_gone', ticketId: 'tk_gone_748', status: 'open' });
    todosStore.items = [todoGone];
    routerStore.secureStoreTodoId = todoGone.id;

    mockRpcTransport(async (req) => {
      if (req.method === 'sec.vault.submit') {
        return {
          ok: false,
          error: {
            code: BF_ERRORS.BF_SEC_E_TODO_GONE,
            name: 'BF_SEC_E_TODO_GONE',
            message: 'todo gone',
          },
        };
      }
      if (req.method === 'sec.todo.list') return { ok: true, result: { items: [] } };
      return { ok: true, result: {} };
    });

    const vGone = render(AppModals, appModalProps);
    const goneSecret = screen.getByTestId('secure-store-secret-input') as HTMLInputElement;
    goneSecret.value = 'real-secret-gone';
    await fireEvent.submit(screen.getByTestId('secure-store-modal'));

    await waitFor(() => {
      const alert = screen.getByTestId('secure-store-error');
      expect(alert.getAttribute('role')).toBe('alert');
      expect(alert.textContent).toContain('该凭据请求已超过 5 分钟有效期或已失效，请关闭后重新发起');
    });
    expect(routerStore.secureStoreTodoId).toBe(todoGone.id);
    expect(screen.getByTestId('secure-store-modal')).toBeTruthy();
    expect(goneSecret.value).toBe('');
    expect(todosStore.getById(todoGone.id)).toBeUndefined();
    expect((vGone.container.querySelector('[data-testid="secure-store-modal"] button[type="submit"]') as HTMLButtonElement).disabled).toBe(true);
    vGone.unmount();

    // 3) Genuine sec.vault.submit success via real transport -> DM_FRAME_F_SENSITIVE, closes cleanly with 0 expiry flash
    const todoOk = makeSecureTodo({ id: 'sec_748_ok', ticketId: 'tk_ok_748', status: 'open' });
    todosStore.items = [todoOk];
    routerStore.secureStoreTodoId = todoOk.id;
    let sawExpiryFlash = false;
    let sentFlags = 0;

    mockRpcTransport(async (req) => {
      if (req.method === 'sec.vault.submit') {
        sentFlags = req.frameFlags;
        if (screen.queryByTestId('secure-store-error')) sawExpiryFlash = true;
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: {} };
    });

    const vOk = render(AppModals, appModalProps);
    const okSecret = screen.getByTestId('secure-store-secret-input') as HTMLInputElement;
    okSecret.value = 'real-secret-ok';
    await fireEvent.submit(screen.getByTestId('secure-store-modal'));

    await waitFor(() => {
      expect(routerStore.secureStoreTodoId).toBeNull();
    });
    expect(sentFlags).toBe(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);
    expect(sawExpiryFlash).toBe(false);
    expect(okSecret.value).toBe('');
    expect(todosStore.getById(todoOk.id)).toBeUndefined();
    vOk.unmount();
  });
});

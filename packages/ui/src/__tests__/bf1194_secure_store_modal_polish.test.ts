// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { todosStore, type TodoItem } from '../bindings/todos.svelte';
import SecureStoreModal from '../components/modals/SecureStoreModal.svelte';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(__dirname, '..');

function makeSecureTodo(overrides: Partial<TodoItem> = {}): TodoItem {
  return {
    id: 'sec_1194_1',
    projId: 1,
    convId: 101,
    botId: 10,
    kind: 'secure_store',
    title: '[测试] 敏感凭据加密录入弹窗',
    detail: '【弹窗测试 6/9】敏感凭据录入弹窗（测试演示用，请勿填写真实密码，长文本多行换行验证）',
    status: 'pending',
    vaultKey: 'vlt_1194',
    scopePattern: '[测试] 敏感凭据加密录入弹窗',
    username: '',
    botName: '小助理',
    createdAtMs: Date.now(),
    ...overrides,
  };
}

describe('BF-1194: SecureStoreModal visual polish, safe password toggle, multiline note & mobile keyboard avoidance', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    todosStore.items = [];
    routerStore.secureStoreTodoId = null;
  });

  afterEach(() => {
    cleanup();
    routerStore.secureStoreTodoId = null;
    todosStore.items = [];
    prefsStore.setLang('zh-CN');
    vi.restoreAllMocks();
  });

  it('renders refined summary card, multiline note textarea, tactile vault switch, and safe password visibility toggle', async () => {
    const todo = makeSecureTodo();
    todosStore.items = [todo];
    routerStore.secureStoreTodoId = todo.id;

    const view = render(SecureStoreModal);

    // 1) Calm summary card preserves source & TTL contracts without harsh neon-green wireframe box
    const summary = screen.getByTestId('secure-store-source');
    expect(summary.textContent).toContain('小助理');
    expect(summary.textContent).toContain('[测试] 敏感凭据加密录入弹窗');
    expect(screen.getByTestId('secure-store-ttl-hint').textContent).toContain('5 分钟');

    // 2) Note input is a multiline <textarea rows="2"> so long notes wrap instead of clipping
    const noteEl = screen.getByTestId('secure-store-note-input');
    expect(noteEl.tagName).toBe('TEXTAREA');
    expect(noteEl.getAttribute('rows')).toBe('2');
    expect((noteEl as HTMLTextAreaElement).value).toBe(todo.detail);

    // 3) Tactile vault save switch preserves checkbox + testid contract
    const rememberCb = screen.getByTestId('secure-store-remember-cb') as HTMLInputElement;
    expect(rememberCb.type).toBe('checkbox');
    expect(rememberCb.getAttribute('role')).toBe('switch');
    expect(rememberCb.checked).toBe(true);

    // 4) Password visibility toggle flips DOM input type ONLY (uncontrolled DOM input, bilingual aria-label)
    const secretIn = screen.getByTestId('secure-store-secret-input') as HTMLInputElement;
    const toggleBtn = screen.getByTestId('secure-store-secret-toggle') as HTMLButtonElement;
    expect(secretIn.type).toBe('password');
    expect(toggleBtn.getAttribute('aria-pressed')).toBe('false');
    expect(toggleBtn.getAttribute('aria-label')).toBe('显示凭据');

    secretIn.value = 'demo-only-nonreal';
    await fireEvent.click(toggleBtn);
    await tick();
    expect(secretIn.type).toBe('text');
    expect(toggleBtn.getAttribute('aria-pressed')).toBe('true');
    expect(toggleBtn.getAttribute('aria-label')).toBe('隐藏凭据');

    prefsStore.setLang('en-US');
    await tick();
    expect(toggleBtn.getAttribute('aria-label')).toBe('Hide secret');
    await fireEvent.click(toggleBtn);
    await tick();
    expect(secretIn.type).toBe('password');
    expect(toggleBtn.getAttribute('aria-label')).toBe('Show secret');
    view.unmount();
  });

  it('HARD SECURITY REDLINE (negative/boundary): resets showSecret=false and wipes secretInputEl on close, submit, submit error, and expiry', async () => {
    // (a) Reset on close & reopen
    const todo = makeSecureTodo({ id: 'sec_1194_close' });
    todosStore.items = [todo];
    routerStore.secureStoreTodoId = todo.id;
    const view = render(SecureStoreModal);

    let secretIn = screen.getByTestId('secure-store-secret-input') as HTMLInputElement;
    let toggleBtn = screen.getByTestId('secure-store-secret-toggle') as HTMLButtonElement;
    secretIn.value = 'wipe-on-close';
    await fireEvent.click(toggleBtn);
    expect(secretIn.type).toBe('text');

    await fireEvent.click(screen.getByRole('button', { name: '关闭' }));
    await tick();
    expect(routerStore.secureStoreTodoId).toBeNull();
    expect(secretIn.value).toBe('');

    // Reopen -> strictly starts masked as password with empty value
    routerStore.secureStoreTodoId = todo.id;
    await tick();
    secretIn = screen.getByTestId('secure-store-secret-input') as HTMLInputElement;
    toggleBtn = screen.getByTestId('secure-store-secret-toggle') as HTMLButtonElement;
    expect(secretIn.type).toBe('password');
    expect(secretIn.value).toBe('');
    expect(toggleBtn.getAttribute('aria-pressed')).toBe('false');

    // (b) Reset on submit error
    vi.spyOn(todosStore, 'submitSecureStore').mockRejectedValueOnce(new Error('network fail'));
    secretIn.value = 'wipe-on-error';
    await fireEvent.click(toggleBtn);
    expect(secretIn.type).toBe('text');
    await fireEvent.submit(screen.getByTestId('secure-store-modal'));
    await waitFor(() => expect(screen.getByTestId('secure-store-error').textContent).toContain('network fail'));
    expect(secretIn.value).toBe('');
    expect(secretIn.type).toBe('password');
    expect(toggleBtn.getAttribute('aria-pressed')).toBe('false');

    // (c) Reset & disable toggle on expiry
    secretIn.value = 'wipe-on-expire';
    await fireEvent.click(toggleBtn);
    expect(secretIn.type).toBe('text');
    todosStore.items = [{ ...todo, status: 'expired' }];
    await tick();
    expect(secretIn.value).toBe('');
    expect(secretIn.type).toBe('password');
    expect(toggleBtn.disabled).toBe(true);
    expect((view.container.querySelector('button[type="submit"]') as HTMLButtonElement).disabled).toBe(true);

    // (d) Expired submit is rejected and never invokes submitSecureStore
    const spy = vi.spyOn(todosStore, 'submitSecureStore').mockResolvedValue(undefined);
    await fireEvent.submit(screen.getByTestId('secure-store-modal'));
    expect(spy).not.toHaveBeenCalled();
    view.unmount();
  });

  it('wires BF-1188 attachModalKeyboardAvoidance, keeps secret strictly out of Svelte $state, and passes CSS hygiene + isolation audit', () => {
    const src = fs.readFileSync(path.join(UI_SRC_ROOT, 'components/modals/SecureStoreModal.svelte'), 'utf8');
    expect(src).toContain("import { attachModalKeyboardAvoidance } from './AccountLoginModal.svelte'");
    expect(src).toContain('attachModalKeyboardAvoidance(bodyEl)');
    expect(src).toContain('use:clearOnDestroy');
    expect(src).not.toMatch(/bind:value=\{[^}]*secret/i);
    expect(src).not.toContain('bf-sec-guarantee');
    expect(src).not.toMatch(/#[0-9a-fA-F]{3,8}\b|rgba?\s*\(|backdrop-filter\s*:/);
    expect(src.split('\n').length).toBeLessThanOrEqual(400);

    const iso = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'components/modals/SecureStoreModal.svelte',
      'styles/modal_form.css',
    ]);
    expect(iso.collisionsInvolvingTargets).toEqual([]);
    expect(iso.globalInCssInTargets).toEqual([]);
    expect(iso.orphansInTargets).toEqual([]);
  });
});

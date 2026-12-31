<script lang="ts">
  import '../../styles/modal_form.css';
  import { untrack } from 'svelte';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { isStaleTodoOrDecisionRpcError } from '../../bindings/tasks.svelte';
  import { todosStore } from '../../bindings/todos.svelte';
  import { workspaceStore } from '../../bindings/workspace.svelte';
  import { clearOnDestroy, ModalShell, UiIcon } from '../common';
  import { attachModalKeyboardAvoidance } from './AccountLoginModal.svelte';

  let scopeInput = $state('');
  let usernameInput = $state('');
  let noteInput = $state('');
  let rememberInVault = $state(true);
  let showSecret = $state(false);
  let submitting = $state(false);
  let errorMsg = $state<string | null>(null);
  let lastHydratedTodoId = '';
  let autoFilledScope = '';
  let autoFilledUsername = '';
  let autoFilledNote = '';
  // Strictly uncontrolled DOM input — password never enters any Svelte state or store
  let secretInputEl = $state<HTMLInputElement | null>(null);
  let bodyEl: HTMLDivElement | undefined = $state();

  const isOpen = $derived(routerStore.secureStoreTodoId !== null);
  const todo = $derived(
    routerStore.secureStoreTodoId !== null
      ? todosStore.getById(routerStore.secureStoreTodoId)
      : undefined,
  );
  const sourceBotName = $derived.by(() => {
    if (!todo) return '';
    if (todo.botName) return todo.botName;
    if (todo.botId > 0) return workspaceStore.getBot(todo.botId)?.name ?? `Bot #${todo.botId}`;
    return '';
  });
  const isExpired = $derived.by(() => {
    if (!isOpen || submitting) return false;
    if (!todo) return true;
    const st = todo.status?.trim().toLowerCase() ?? '';
    return st !== '' && st !== 'pending' && st !== 'open';
  });
  const displayError = $derived(
    isExpired ? t('该凭据请求已超过 5 分钟有效期或已失效，请关闭后重新发起') : errorMsg,
  );

  function wipeSecretInput(): void {
    if (secretInputEl) secretInputEl.value = '';
    showSecret = false;
  }

  $effect(() => {
    if (!isOpen || !bodyEl) return;
    return attachModalKeyboardAvoidance(bodyEl);
  });

  $effect(() => {
    const el = secretInputEl;
    if (isExpired) {
      untrack(() => {
        if (el) el.value = '';
        showSecret = false;
      });
    }
  });

  $effect(() => {
    const el = secretInputEl;
    if (!isOpen) {
      untrack(() => {
        if (el) el.value = '';
        showSecret = false;
      });
      lastHydratedTodoId = '';
      autoFilledScope = '';
      autoFilledUsername = '';
      autoFilledNote = '';
      return;
    }
    if (todo) {
      const idStr = String(todo.id);
      const nextScope = todo.scopePattern || todo.title || '';
      const nextUsername = todo.username || '';
      const nextNote = todo.detail || '';
      if (idStr !== lastHydratedTodoId) {
        lastHydratedTodoId = idStr;
        untrack(() => {
          scopeInput = nextScope;
          usernameInput = nextUsername;
          noteInput = nextNote;
          rememberInVault = true;
          errorMsg = null;
          showSecret = false;
          if (el) el.value = '';
        });
        autoFilledScope = nextScope;
        autoFilledUsername = nextUsername;
        autoFilledNote = nextNote;
      } else {
        untrack(() => {
          if (todo.scopePattern && (scopeInput === '' || scopeInput === autoFilledScope)) {
            scopeInput = nextScope;
            autoFilledScope = nextScope;
          }
          if (nextUsername && (usernameInput === '' || usernameInput === autoFilledUsername)) {
            usernameInput = nextUsername;
            autoFilledUsername = nextUsername;
          }
          if (nextNote && (noteInput === '' || noteInput === autoFilledNote)) {
            noteInput = nextNote;
            autoFilledNote = nextNote;
          }
        });
      }
    }
  });

  function closeModal(): void {
    wipeSecretInput();
    routerStore.secureStoreTodoId = null;
    errorMsg = null;
  }

  async function handleSubmit(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (submitting) return;
    if (!todo || isExpired) {
      wipeSecretInput();
      errorMsg = t('该凭据请求已超过 5 分钟有效期或已失效，请关闭后重新发起');
      return;
    }
    const rawSecret = secretInputEl?.value ?? '';
    wipeSecretInput();
    if (!rawSecret) {
      errorMsg = t('请输入凭据密文');
      return;
    }

    submitting = true;
    errorMsg = null;
    try {
      await todosStore.submitSecureStore(todo.id, {
        vaultKey: todo.vaultKey || `todo_${todo.id}`,
        secretValue: rawSecret,
        rememberInVault,
        scope: scopeInput.trim() || todo.scopePattern || todo.title,
        username: usernameInput.trim(),
        note: noteInput.trim(),
      });
      closeModal();
    } catch (err) {
      wipeSecretInput();
      errorMsg = isStaleTodoOrDecisionRpcError(err, 'todo')
        ? t('该凭据请求已超过 5 分钟有效期或已失效，请关闭后重新发起')
        : err instanceof Error
          ? err.message
          : t('敏感提交失败');
    } finally {
      submitting = false;
    }
  }
</script>

<ModalShell open={isOpen} title={t('安全凭据录入')} overlayId="modal:secure-store" onClose={closeModal}>
  <form class="bf-mf-form bf-sec-form" data-testid="secure-store-modal" onsubmit={handleSubmit}>
    <header class="bf-mf-head bf-sec-head">
      <h3 class="bf-sec-title-h">
        <span class="bf-sec-title-badge" aria-hidden="true">
          <UiIcon name="lock" size={15} />
        </span>
        <span>{t('安全凭据录入')}</span>
      </h3>
      <button type="button" class="bf-mf-x bf-sec-close" aria-label={t('关闭')} onclick={closeModal}>×</button>
    </header>

    <div class="bf-mf-body bf-sec-body" bind:this={bodyEl}>
      <section class="bf-sec-summary" data-testid="secure-store-source">
        <div class="bf-sec-source-row">
          <span class="bf-sec-shield-badge" aria-hidden="true">
            <UiIcon name="shield" size={14} />
          </span>
          <div class="bf-sec-source-text">
            <span class="bf-sec-source-kicker">{t('请求来源：')}</span>
            <span class="bf-sec-source-val">
              {sourceBotName ? `${sourceBotName} · ` : ''}{todo?.title ?? t('凭据录入请求')}
            </span>
          </div>
        </div>
        <div class="bf-sec-meta-list">
          <div class="bf-sec-meta-item">
            <span class="bf-sec-meta-ico" aria-hidden="true"><UiIcon name="lock" size={12} /></span>
            <span>{t('密码将直接加密存入本地保险箱并由宿主代填，AI 全程接触不到任何明文字符。')}</span>
          </div>
          <div class="bf-sec-meta-item" data-testid="secure-store-ttl-hint">
            <span class="bf-sec-meta-ico" aria-hidden="true"><UiIcon name="clock" size={12} /></span>
            <span>{t('安全票据有效期 5 分钟，超时请重新发起。')}</span>
          </div>
        </div>
      </section>

      {#if displayError}
        <p class="bf-sec-err" role="alert" data-testid="secure-store-error">
          <span class="bf-sec-err-ico" aria-hidden="true"><UiIcon name="shield-alert" size={14} /></span>
          <span>{displayError}</span>
        </p>
      {/if}

      <label class="bf-mf-field bf-sec-field">
        <span class="bf-sec-lbl">{t('目标站点 / 作用域')}</span>
        <input
          type="text"
          class="bf-mf-in bf-sec-in"
          placeholder={t('例如：https://github.com 或 ssh://git.example.com')}
          data-testid="secure-store-scope-input"
          bind:value={scopeInput}
        />
      </label>

      <label class="bf-mf-field bf-sec-field">
        <span class="bf-sec-lbl">{t('账号 / 用户名（可选）')}</span>
        <input
          type="text"
          class="bf-mf-in bf-sec-in"
          placeholder={t('例如：admin 或 root')}
          data-testid="secure-store-username-input"
          bind:value={usernameInput}
        />
      </label>

      <div class="bf-mf-field bf-sec-field">
        <label class="bf-sec-lbl" for="bf-sec-secret-field">{t('安全凭据')}</label>
        <div class="bf-sec-secret-wrap">
          <input
            id="bf-sec-secret-field"
            bind:this={secretInputEl}
            use:clearOnDestroy
            class="bf-sec-secret-in"
            type={showSecret ? 'text' : 'password'}
            autocomplete="off"
            spellcheck={false}
            autocapitalize="off"
            autocorrect="off"
            placeholder={t('在此输入安全凭据（提交后立即清空内存）')}
            aria-label={t('安全凭据输入')}
            data-testid="secure-store-secret-input"
          />
          <button
            type="button"
            class="bf-sec-eye-btn"
            aria-label={showSecret ? (isEn() ? 'Hide secret' : '隐藏凭据') : (isEn() ? 'Show secret' : '显示凭据')}
            aria-pressed={showSecret}
            data-testid="secure-store-secret-toggle"
            disabled={submitting || isExpired}
            onclick={() => (showSecret = !showSecret)}
          >
            <UiIcon name={showSecret ? 'eye-off' : 'eye'} size={17} />
          </button>
        </div>
      </div>

      <label class="bf-mf-field bf-sec-field">
        <span class="bf-sec-lbl">{t('备注（可选）')}</span>
        <textarea
          class="bf-mf-in bf-sec-in bf-sec-note"
          rows="2"
          placeholder={t('例如：代码仓登录密码')}
          data-testid="secure-store-note-input"
          bind:value={noteInput}
        ></textarea>
      </label>

      <label class="bf-sec-toggle-card">
        <span class="bf-sec-toggle-copy">
          <span class="bf-sec-toggle-title">{t('加密保存到本地密码保险箱')}</span>
          <span class="bf-sec-toggle-sub">
            {isEn() ? 'Host autofills locally; AI never sees plaintext' : '宿主本地加密代填，AI 全程不可见'}
          </span>
        </span>
        <input
          type="checkbox"
          role="switch"
          class="bf-sec-switch"
          data-testid="secure-store-remember-cb"
          bind:checked={rememberInVault}
        />
      </label>
    </div>

    <footer class="bf-mf-foot bf-sec-foot">
      <div class="bf-mf-right bf-sec-foot-actions">
        <button type="button" class="bf-mf-sec bf-sec-btn" disabled={submitting} onclick={closeModal}>
          {t('取消')}
        </button>
        <button type="submit" class="bf-mf-pri bf-sec-btn" disabled={submitting || isExpired}>
          {submitting ? t('安全发送中…') : t('加密提交')}
        </button>
      </div>
    </footer>
  </form>
</ModalShell>

<style>
  .bf-sec-title-h { display: inline-flex; align-items: center; gap: 9px; font-weight: 600; }
  .bf-sec-title-badge { display: inline-flex; align-items: center; justify-content: center; width: 28px; height: 28px; border-radius: var(--radius-sm); background: color-mix(in srgb, var(--color-accent) 12%, transparent); color: var(--color-accent); flex-shrink: 0; }
  .bf-sec-close { width: 34px; height: 34px; display: inline-flex; align-items: center; justify-content: center; }
  .bf-sec-body { gap: 14px; }
  .bf-sec-summary { display: flex; flex-direction: column; gap: 9px; padding: 12px 14px; border-radius: var(--radius-md); border: 1px solid var(--color-border-subtle); background: var(--color-surface-elevated); flex-shrink: 0; }
  .bf-sec-source-row { display: flex; align-items: flex-start; gap: 10px; min-width: 0; }
  .bf-sec-shield-badge { display: inline-flex; align-items: center; justify-content: center; width: 26px; height: 26px; border-radius: var(--radius-pill); background: color-mix(in srgb, var(--color-success) 14%, transparent); color: var(--color-success); flex-shrink: 0; margin-top: 1px; }
  .bf-sec-source-text { display: flex; flex-direction: column; gap: 2px; min-width: 0; flex: 1; }
  .bf-sec-source-kicker { font-size: 0.72rem; font-weight: 500; color: var(--color-text-muted); }
  .bf-sec-source-val { font-size: 0.84rem; font-weight: 600; color: var(--color-text-primary); line-height: 1.35; overflow-wrap: anywhere; }
  .bf-sec-meta-list { display: flex; flex-direction: column; gap: 6px; padding-top: 9px; border-top: 1px solid var(--color-border-subtle); }
  .bf-sec-meta-item { display: flex; align-items: flex-start; gap: 7px; font-size: 0.75rem; line-height: 1.45; color: var(--color-text-secondary); }
  .bf-sec-meta-ico { display: inline-flex; align-items: center; color: var(--color-text-muted); flex-shrink: 0; margin-top: 2px; }
  .bf-sec-err { margin: 0; display: flex; align-items: flex-start; gap: 8px; padding: 9px 12px; border-radius: var(--radius-sm); border: 1px solid color-mix(in srgb, var(--color-danger) 32%, var(--color-border-subtle)); background: var(--color-danger-subtle); color: var(--color-danger); font-size: 0.78rem; line-height: 1.45; flex-shrink: 0; }
  .bf-sec-err-ico { display: inline-flex; align-items: center; flex-shrink: 0; margin-top: 1px; }
  .bf-sec-field { gap: 6px; flex-shrink: 0; }
  .bf-sec-lbl { font-size: 0.78rem; font-weight: 500; color: var(--color-text-secondary); }
  .bf-sec-in { min-height: 40px; padding: 9px 12px; border-radius: var(--radius-md); font-size: 0.875rem; box-sizing: border-box; transition: border-color 0.15s ease; }
  .bf-sec-in:focus { outline: none; border-color: var(--color-accent); }
  .bf-sec-secret-wrap { display: flex; align-items: center; min-height: 44px; border-radius: var(--radius-md); border: 1px solid var(--color-border-strong); background: var(--color-surface-elevated); transition: border-color 0.15s ease; overflow: hidden; }
  .bf-sec-secret-wrap:focus-within { border-color: var(--color-accent); }
  .bf-sec-secret-in { flex: 1 1 0; width: 0; min-width: 0; min-height: 42px; padding: 9px 6px 9px 12px; border: none; background: transparent; color: var(--color-text-primary); font-size: 0.875rem; outline: none; }
  .bf-sec-eye-btn { display: inline-flex; align-items: center; justify-content: center; width: 42px; min-width: 42px; height: 42px; border: none; background: transparent; color: var(--color-text-muted); cursor: pointer; flex-shrink: 0; transition: color 0.15s ease; }
  .bf-sec-eye-btn:hover:not(:disabled) { color: var(--color-text-primary); }
  .bf-sec-eye-btn:disabled { opacity: 0.45; cursor: not-allowed; }
  .bf-sec-note { min-height: 62px; resize: vertical; line-height: 1.45; font-family: inherit; white-space: pre-wrap; overflow-wrap: anywhere; }
  .bf-sec-toggle-card { display: flex; align-items: center; justify-content: space-between; gap: 12px; padding: 11px 14px; border-radius: var(--radius-md); border: 1px solid var(--color-border-subtle); background: var(--color-surface-elevated); cursor: pointer; flex-shrink: 0; }
  .bf-sec-toggle-copy { display: flex; flex-direction: column; gap: 2px; min-width: 0; flex: 1; }
  .bf-sec-toggle-title { font-size: 0.84rem; font-weight: 500; color: var(--color-text-primary); }
  .bf-sec-toggle-sub { font-size: 0.72rem; color: var(--color-text-muted); line-height: 1.35; }
  .bf-sec-switch { appearance: none; -webkit-appearance: none; position: relative; width: 40px; height: 22px; margin: 0; border-radius: var(--radius-pill); background: var(--color-border-strong); cursor: pointer; flex-shrink: 0; transition: background 0.16s ease; }
  .bf-sec-switch::after { content: ''; position: absolute; top: 2px; left: 2px; width: 18px; height: 18px; border-radius: var(--radius-pill); background: var(--color-text-inverse); transition: transform 0.16s ease; }
  .bf-sec-switch:checked { background: var(--color-accent); }
  .bf-sec-switch:checked::after { transform: translateX(18px); }
  .bf-sec-btn { min-height: 38px; padding: 8px 16px; border-radius: var(--radius-md); font-weight: 500; }
  .bf-sec-btn:disabled { opacity: 0.5; cursor: not-allowed; }

  :global(html[data-shell-mode='phone_portrait']) .bf-sec-body { gap: 15px; padding: 14px 16px 24px; }
  :global(html[data-shell-mode='phone_portrait']) .bf-sec-foot { padding: 12px 16px; }
  :global(html[data-shell-mode='phone_portrait']) .bf-sec-foot-actions { width: 100%; margin-left: 0; display: grid; grid-template-columns: minmax(0, 1fr) minmax(0, 1.5fr); gap: 10px; }
  :global(html[data-shell-mode='phone_portrait']) .bf-sec-btn { min-height: 44px; width: 100%; font-size: 0.9rem; font-weight: 600; }
  @media (max-width: 640px) {
    .bf-sec-body { gap: 15px; padding: 14px 16px 24px; }
    .bf-sec-foot { padding: 12px 16px; }
    .bf-sec-foot-actions { width: 100%; margin-left: 0; display: grid; grid-template-columns: minmax(0, 1fr) minmax(0, 1.5fr); gap: 10px; }
    .bf-sec-btn { min-height: 44px; width: 100%; font-size: 0.9rem; font-weight: 600; }
  }
</style>

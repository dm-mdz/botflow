<script lang="ts">
  import './modal-form.css';
  import { untrack } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { isStaleTodoOrDecisionRpcError } from '../../stores/tasks.svelte';
  import { todosStore } from '../../stores/todos.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import ModalShell from '../common/ModalShell.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { clearOnDestroy } from '../common/dom-actions';

  let scopeInput = $state('');
  let usernameInput = $state('');
  let noteInput = $state('');
  let rememberInVault = $state(true);
  let submitting = $state(false);
  let errorMsg = $state<string | null>(null);
  let lastHydratedTodoId = '';
  let autoFilledScope = '';
  let autoFilledUsername = '';
  let autoFilledNote = '';
  // Strictly uncontrolled DOM input — password never enters any Svelte state or store
  let secretInputEl = $state<HTMLInputElement | null>(null);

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

  $effect(() => {
    if (isExpired && secretInputEl) {
      secretInputEl.value = '';
    }
  });

  $effect(() => {
    if (!isOpen) {
      if (secretInputEl) secretInputEl.value = '';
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
        scopeInput = nextScope;
        usernameInput = nextUsername;
        noteInput = nextNote;
        autoFilledScope = nextScope;
        autoFilledUsername = nextUsername;
        autoFilledNote = nextNote;
        rememberInVault = true;
        errorMsg = null;
        if (secretInputEl) secretInputEl.value = '';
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
    if (secretInputEl) secretInputEl.value = '';
    routerStore.secureStoreTodoId = null;
    errorMsg = null;
  }

  async function handleSubmit(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (submitting) return;
    if (!todo || isExpired) {
      if (secretInputEl) secretInputEl.value = '';
      errorMsg = t('该凭据请求已超过 5 分钟有效期或已失效，请关闭后重新发起');
      return;
    }
    const rawSecret = secretInputEl?.value ?? '';
    if (secretInputEl) secretInputEl.value = '';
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
      if (secretInputEl) secretInputEl.value = '';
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
  <form class="bf-mf-form" data-testid="secure-store-modal" onsubmit={handleSubmit}>
    <header class="bf-mf-head">
      <h3 class="bf-sec-title-h">
        <UiIcon name="lock" size={16} />
        <span>{t('安全凭据录入')}</span>
      </h3>
      <button type="button" class="bf-mf-x" aria-label={t('关闭')} onclick={closeModal}>×</button>
    </header>

    <div class="bf-mf-body">
      <div class="bf-sec-guarantee" data-testid="secure-store-source">
        <div>
          <strong>{t('请求来源：')}</strong>
          <span>
            {sourceBotName ? `${sourceBotName} · ` : ''}{todo?.title ?? t('凭据录入请求')}
          </span>
        </div>
        <div>
          <strong>{t('零明文保证：')}</strong>
          <span>{t('密码将直接加密存入本地保险箱并由宿主代填，AI 全程接触不到任何明文字符。')}</span>
        </div>
        <div data-testid="secure-store-ttl-hint">
          <strong>{t('有效期限：')}</strong>
          <span>{t('安全票据有效期 5 分钟，超时请重新发起。')}</span>
        </div>
      </div>

      {#if displayError}
        <p class="bf-mf-err" role="alert" data-testid="secure-store-error">{displayError}</p>
      {/if}

      <label class="bf-mf-field">
        <span>{t('目标站点 / 作用域')}</span>
        <input
          type="text"
          class="bf-mf-in"
          placeholder={t('例如：https://github.com 或 ssh://git.example.com')}
          data-testid="secure-store-scope-input"
          bind:value={scopeInput}
        />
      </label>

      <label class="bf-mf-field">
        <span>{t('账号 / 用户名（可选）')}</span>
        <input
          type="text"
          class="bf-mf-in"
          placeholder={t('例如：admin 或 root')}
          data-testid="secure-store-username-input"
          bind:value={usernameInput}
        />
      </label>

      <label class="bf-mf-field">
        <span>{t('安全凭据')}</span>
        <input
          bind:this={secretInputEl}
          use:clearOnDestroy
          class="bf-mf-in"
          type="password"
          autocomplete="off"
          spellcheck={false}
          autocapitalize="off"
          autocorrect="off"
          placeholder={t('在此输入安全凭据（提交后立即清空内存）')}
          aria-label={t('安全凭据输入')}
          data-testid="secure-store-secret-input"
        />
      </label>

      <label class="bf-mf-field">
        <span>{t('备注（可选）')}</span>
        <input
          type="text"
          class="bf-mf-in"
          placeholder={t('例如：代码仓登录密码')}
          data-testid="secure-store-note-input"
          bind:value={noteInput}
        />
      </label>

      <label class="bf-mf-chk">
        <input
          type="checkbox"
          data-testid="secure-store-remember-cb"
          bind:checked={rememberInVault}
        />
        <span>{t('加密保存到本地密码保险箱')}</span>
      </label>
    </div>

    <footer class="bf-mf-foot">
      <div class="bf-mf-right">
        <button type="button" class="bf-mf-sec" disabled={submitting} onclick={closeModal}>
          {t('取消')}
        </button>
        <button type="submit" class="bf-mf-pri" disabled={submitting || isExpired}>
          {submitting ? t('安全发送中…') : t('加密提交')}
        </button>
      </div>
    </footer>
  </form>
</ModalShell>

<style>
  .bf-sec-title-h {
    display: inline-flex;
    align-items: center;
    gap: 6px;
  }
  .bf-sec-guarantee {
    display: flex;
    flex-direction: column;
    gap: 4px;
    padding: 9px 11px;
    border-radius: var(--radius-sm);
    border: 1px solid color-mix(in srgb, var(--color-success) 35%, var(--color-border-subtle));
    background: var(--color-success-subtle);
    color: var(--color-success);
    font-size: 0.74rem;
    line-height: 1.45;
  }
</style>

<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { rpcClient } from '../../rpc/client';
  import { connStore } from '../../stores/conn.svelte';
  import { clearOnDestroy } from '../common/dom-actions';

  interface VaultMetaItem {
    ref_id: string;
    scope: string;
    username: string;
    note: string;
    updated_ms: number;
  }

  let items = $state<VaultMetaItem[]>([]);
  let loading = $state(false);
  let loaded = $state(false);
  let loadError = $state<string | null>(null);
  let editingRefId = $state<string>('');
  let scope = $state('');
  let username = $state('');
  let note = $state('');
  let secretEl: HTMLInputElement | undefined = $state();
  let busy = $state(false);
  let confirmDeleteId = $state<string | null>(null);
  let feedback = $state<string | null>(null);
  let actionError = $state<string | null>(null);

  function parseVaultItems(raw: unknown): VaultMetaItem[] {
    if (typeof raw !== 'object' || raw === null) return [];
    const list = (raw as { items?: unknown }).items;
    if (!Array.isArray(list)) return [];
    const out: VaultMetaItem[] = [];
    for (const row of list) {
      if (typeof row !== 'object' || row === null) continue;
      const r = row as Record<string, unknown>;
      const refId = typeof r.ref_id === 'string' ? r.ref_id.trim() : '';
      if (!refId) continue;
      out.push({
        ref_id: refId,
        scope: typeof r.scope === 'string' ? r.scope : '',
        username: typeof r.username === 'string' ? r.username : '',
        note: typeof r.note === 'string' ? r.note : '',
        updated_ms: typeof r.updated_ms === 'number' ? r.updated_ms : 0,
      });
    }
    return out;
  }

  async function refreshList(): Promise<void> {
    loading = true;
    loadError = null;
    try {
      const res = await rpcClient.call<unknown>('sec.vault.list', {});
      items = parseVaultItems(res);
      loaded = true;
    } catch (err) {
      loadError = err instanceof Error ? err.message : t('加载保险箱凭据列表失败');
    } finally {
      loading = false;
    }
  }

  $effect(() => {
    if (connStore.status === 'connected') void refreshList();
  });

  function startEdit(item: VaultMetaItem): void {
    editingRefId = item.ref_id;
    scope = item.scope;
    username = item.username;
    note = item.note;
    if (secretEl) secretEl.value = '';
    feedback = null;
    actionError = null;
  }

  function resetForm(): void {
    editingRefId = '';
    scope = '';
    username = '';
    note = '';
    if (secretEl) secretEl.value = '';
  }

  async function handleUpsert(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    const rawSecret = secretEl?.value ?? '';
    if (secretEl) secretEl.value = '';
    if (busy) return;
    const trimmedScope = scope.trim();
    if (!trimmedScope) {
      actionError = t('请填写凭据作用域（如站点域名或服务标识）');
      return;
    }
    busy = true;
    feedback = null;
    actionError = null;
    try {
      await rpcClient.callSensitive<{ ref_id?: string }>('sec.vault.upsert', {
        ...(editingRefId ? { ref_id: editingRefId } : {}),
        scope: trimmedScope,
        ...(username.trim() ? { username: username.trim() } : {}),
        ...(note.trim() ? { note: note.trim() } : {}),
        ...(rawSecret.length > 0 ? { secret: rawSecret } : {}),
      });
      resetForm();
      feedback = t('已加密保存凭据');
      await refreshList();
    } catch (err) {
      actionError = err instanceof Error ? err.message : t('保存凭据失败');
    } finally {
      busy = false;
    }
  }

  async function handleDelete(refId: string): Promise<void> {
    if (busy) return;
    busy = true;
    feedback = null;
    actionError = null;
    try {
      await rpcClient.call('sec.vault.delete', { ref_id: refId });
      confirmDeleteId = null;
      if (editingRefId === refId) resetForm();
      feedback = t('已删除凭据');
      await refreshList();
    } catch (err) {
      actionError = err instanceof Error ? err.message : t('删除凭据失败');
    } finally {
      busy = false;
    }
  }
</script>

<div class="bf-vc" data-testid="vault-crud-section">
  <form class="bf-block" onsubmit={handleUpsert} data-testid="vault-upsert-form">
    <div class="bf-block-head">
      <h3 class="bf-block-title">
        {editingRefId ? t('更新凭据') : t('新增保险箱凭据')}
      </h3>
      {#if editingRefId}
        <button type="button" class="bf-vc-sec" onclick={resetForm}>{t('取消编辑')}</button>
      {/if}
    </div>
    <input
      type="text"
      class="bf-vc-in"
      placeholder={t('作用域 / 站点（必填，如 https://example.com）')}
      bind:value={scope}
      data-testid="vault-scope-input"
    />
    <input
      type="text"
      class="bf-vc-in"
      placeholder={t('用户名 / 账号标识（可选）')}
      bind:value={username}
      data-testid="vault-username-input"
    />
    <input
      bind:this={secretEl}
      use:clearOnDestroy
      type="password"
      class="bf-vc-in"
      placeholder={editingRefId
        ? t('新密钥（留空则保持原密钥不变）')
        : t('口令 / 密钥（加密保存）')}
      autocomplete="new-password"
      spellcheck={false}
      autocapitalize="off"
      autocorrect="off"
      data-testid="vault-secret-input"
    />
    <input
      type="text"
      class="bf-vc-in"
      placeholder={t('备注（可选）')}
      bind:value={note}
      data-testid="vault-note-input"
    />
    <button type="submit" class="bf-primary-btn" disabled={busy} data-testid="vault-save-btn">
      {busy ? t('提交中…') : editingRefId ? t('更新凭据') : t('加密保存')}
    </button>
  </form>

  {#if actionError}
    <p class="bf-vc-err" role="alert" data-testid="vault-action-error">{actionError}</p>
  {:else if feedback}
    <p class="bf-feedback" role="status" data-testid="vault-feedback">{feedback}</p>
  {/if}

  <div class="bf-block">
    <div class="bf-block-head">
      <h3 class="bf-block-title">{t('已存凭据 ({count})', { count: items.length })}</h3>
      <button type="button" class="bf-vc-sec" disabled={loading} onclick={() => void refreshList()}>
        {loading ? t('刷新中…') : t('刷新')}
      </button>
    </div>

    {#if loadError}
      <p class="bf-vc-err" role="alert" data-testid="vault-load-error">{loadError}</p>
    {:else if loading && !loaded}
      <p class="bf-empty">{t('加载凭据列表中…')}</p>
    {:else if items.length === 0}
      <p class="bf-empty" data-testid="vault-empty">{t('保险箱暂无凭据条目。')}</p>
    {:else}
      <ul class="bf-grant-list">
        {#each items as item (item.ref_id)}
          <li class="bf-grant-row" data-testid="vault-item-{item.ref_id}">
            <div class="bf-grant-info">
              <span class="bf-grant-target">{item.scope}</span>
              <span class="bf-grant-sub">
                {item.username || t('无用户名')}{item.note ? ` · ${item.note}` : ''}
              </span>
            </div>
            <div class="bf-vc-acts">
              <button
                type="button"
                class="bf-vc-sec"
                data-testid="vault-edit-btn-{item.ref_id}"
                onclick={() => startEdit(item)}
              >
                {t('编辑')}
              </button>
              {#if confirmDeleteId === item.ref_id}
                <button
                  type="button"
                  class="bf-revoke-btn"
                  disabled={busy}
                  data-testid="vault-delete-confirm-{item.ref_id}"
                  onclick={() => void handleDelete(item.ref_id)}
                >
                  {t('确认删除')}
                </button>
                <button type="button" class="bf-vc-sec" onclick={() => (confirmDeleteId = null)}>
                  {t('取消')}
                </button>
              {:else}
                <button
                  type="button"
                  class="bf-revoke-btn"
                  disabled={busy}
                  data-testid="vault-delete-btn-{item.ref_id}"
                  onclick={() => (confirmDeleteId = item.ref_id)}
                >
                  {t('删除')}
                </button>
              {/if}
            </div>
          </li>
        {/each}
      </ul>
    {/if}
  </div>
</div>

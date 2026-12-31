<script lang="ts">
  import './settings_shared.css';
  import './vault_settings_pane.css';
  import { untrack } from 'svelte';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { callVaultRpc, callVaultSensitiveRpc } from '../../../bindings/actions/vault_rpc_actions';
  import { routerStore } from '../../../bindings/router.svelte';
  import { vaultStore, type VaultMetaItem } from '../../../bindings/vault.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { UiIcon, clearOnDestroy } from '../../common';

  let searchKw = $state('');
  let editorOpen = $state(false);
  let editingRefId = $state('');
  let scope = $state('');
  let username = $state('');
  let note = $state('');
  let scopeEl: HTMLInputElement | undefined = $state();
  let usernameEl: HTMLInputElement | undefined = $state();
  let noteEl: HTMLInputElement | undefined = $state();
  // Strictly uncontrolled DOM input — password never enters Svelte $state or storage
  let secretEl: HTMLInputElement | undefined = $state();
  let busy = $state(false);
  let feedback = $state<string | null>(null);
  let actionError = $state<string | null>(null);
  let selectedPreauthBotId = $state(0);

  const resolvedPreauthBotId = $derived.by(() => {
    const bots = workspaceStore.bots;
    if (selectedPreauthBotId > 0 && bots.some((b) => b.id === selectedPreauthBotId)) {
      return selectedPreauthBotId;
    }
    if (routerStore.selectedBotId > 0 && bots.some((b) => b.id === routerStore.selectedBotId)) {
      return routerStore.selectedBotId;
    }
    return bots[0]?.id ?? 0;
  });

  const filteredItems = $derived.by(() => {
    const kw = searchKw.trim().toLowerCase();
    if (!kw) return vaultStore.items;
    return vaultStore.items.filter((item) =>
      `${item.scope} ${item.username} ${item.note} ${item.ref_id}`.toLowerCase().includes(kw),
    );
  });

  $effect(() => {
    void vaultStore.version;
    untrack(() => {
      void vaultStore.refresh().catch(() => undefined);
    });
  });

  function formatUpdatedLabel(item: VaultMetaItem): string {
    const ts = item.last_used_ms || item.updated_ms;
    if (!ts) return t('尚未记录');
    try {
      const d = new Date(ts);
      const pad = (n: number) => String(n).padStart(2, '0');
      return `${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}`;
    } catch {
      return t('已加密');
    }
  }

  function resolveSourceLabel(item: VaultMetaItem): { text: string; isAi: boolean } {
    const src = item.source.toLowerCase();
    if (src.includes('ai') || src.includes('submit') || src.includes('todo')) {
      return { text: t('AI 录入'), isAi: true };
    }
    return { text: t('手动录入'), isAi: false };
  }

  function openEditor(item?: VaultMetaItem): void {
    editingRefId = item?.ref_id ?? '';
    scope = item?.scope ?? '';
    username = item?.username ?? '';
    note = item?.note ?? '';
    if (secretEl) secretEl.value = '';
    actionError = null;
    feedback = null;
    editorOpen = true;
  }

  function closeEditor(): void {
    if (secretEl) secretEl.value = '';
    editorOpen = false;
    editingRefId = '';
    scope = '';
    username = '';
    note = '';
  }

  async function submitSave(): Promise<void> {
    if (busy) return;
    const trimmedScope = (scopeEl?.value ?? scope).trim();
    const trimmedUsername = (usernameEl?.value ?? username).trim();
    const trimmedNote = (noteEl?.value ?? note).trim();
    const rawSecret = secretEl?.value ?? '';
    if (!trimmedScope) {
      actionError = t('请填写站点或服务名');
      return;
    }
    if (!editingRefId && rawSecret.length === 0) {
      actionError = t('请输入密码或密钥');
      return;
    }
    if (secretEl) secretEl.value = '';
    busy = true;
    actionError = null;
    feedback = null;
    try {
      await callVaultSensitiveRpc<{ ref_id?: string }>('sec.vault.upsert', {
        ...(editingRefId ? { ref_id: editingRefId } : {}),
        scope: trimmedScope,
        ...(trimmedUsername ? { username: trimmedUsername } : {}),
        ...(trimmedNote ? { note: trimmedNote } : {}),
        ...(rawSecret.length > 0 ? { secret: rawSecret } : {}),
      });
      const wasEdit = Boolean(editingRefId);
      closeEditor();
      feedback = wasEdit ? t('已更新凭据') : t('已保存凭据');
      await vaultStore.refresh().catch(() => undefined);
    } catch (err) {
      actionError = err instanceof Error ? err.message : t('保存凭据失败');
    } finally {
      if (secretEl) secretEl.value = '';
      busy = false;
    }
  }

  function handleSave(ev: Event): void {
    ev.preventDefault();
    void submitSave();
  }

  async function handlePreauth30m(item: VaultMetaItem): Promise<void> {
    if (busy) return;
    const botId = resolvedPreauthBotId;
    if (botId <= 0) {
      feedback = null;
      actionError = isEn()
        ? 'Create or select a Bot before pre-authorizing for 30 minutes.'
        : '请先创建或选择目标 Bot 后再预授权 30 分钟。';
      return;
    }
    busy = true;
    actionError = null;
    feedback = null;
    try {
      await callVaultRpc('sec.vault.grant.set', {
        ref_id: item.ref_id,
        bot_id: botId,
        usage_kind: '*',
        scope_pattern: '*',
        mode: 'lease',
        ttl_sec: 1800,
      });
      await vaultStore.refreshLeases().catch(() => undefined);
      const targetBot = workspaceStore.bots.find((b) => b.id === botId);
      const botLabel = targetBot ? `${targetBot.name} (#${botId})` : `#${botId}`;
      feedback = isEn()
        ? `Pre-authorized ${botLabel} for 30 minutes (1800s)`
        : `已为 ${botLabel} 预授权 30 分钟（1800 秒内免重申）`;
    } catch (err) {
      actionError = err instanceof Error ? err.message : t('预授权失败');
    } finally {
      busy = false;
    }
  }

  async function handleDelete(item: VaultMetaItem): Promise<void> {
    if (busy) return;
    busy = true;
    actionError = null;
    feedback = null;
    try {
      await callVaultRpc('sec.vault.delete', { ref_id: item.ref_id });
      if (editingRefId === item.ref_id) closeEditor();
      feedback = t('已删除凭据');
      await vaultStore.refresh().catch(() => undefined);
    } catch (err) {
      actionError = err instanceof Error ? err.message : t('删除凭据失败');
    } finally {
      busy = false;
    }
  }
</script>

<div class="bf-vsp" data-testid="settings-vault-pane">
  <div class="bf-vsp-head">
    <p class="bf-vsp-sub" data-testid="vault-lease-policy-banner">
      {isEn()
        ? 'Encrypted locally, never exposes plaintext; approvals stay valid for 30m.'
        : '本机加密保存，永不暴露明文；批准后 30 分钟内免重申'}
    </p>
    <button type="button" class="bf-st-pri" data-testid="vault-add-btn" onclick={() => openEditor()}>
      {t('+ 新增凭据')}
    </button>
  </div>

  {#if editorOpen}
    <form class="bf-vsp-editor" novalidate data-testid="vault-editor-panel" onsubmit={handleSave}>
      <div class="bf-vsp-editor-head">
        <span class="bf-st-card-title">{editingRefId ? t('编辑凭据') : t('新增凭据')}</span>
        <button type="button" class="bf-st-sec bf-vsp-btn-sm" onclick={closeEditor}>
          {t('取消')}
        </button>
      </div>
      <div class="bf-vsp-grid">
        <label class="bf-vsp-field">
          <span>{t('站点 / 服务')}</span>
          <input bind:this={scopeEl} type="text" class="bf-st-in" placeholder={t('例如 https://github.com')} data-testid="vault-scope-input" bind:value={scope} />
        </label>
        <label class="bf-vsp-field">
          <span>{t('账号')}</span>
          <input bind:this={usernameEl} type="text" class="bf-st-in" placeholder={t('用户名或邮箱（可选）')} data-testid="vault-username-input" bind:value={username} />
        </label>
        <label class="bf-vsp-field">
          <span>{t('密码 / 密钥')}</span>
          <input
            bind:this={secretEl}
            use:clearOnDestroy
            type="password"
            class="bf-st-in"
            placeholder={editingRefId ? t('留空保持原密码') : t('输入密码或密钥')}
            autocomplete="new-password"
            spellcheck={false}
            autocapitalize="off"
            autocorrect="off"
            data-testid="vault-secret-input"
          />
        </label>
        <label class="bf-vsp-field">
          <span>{t('备注')}</span>
          <input bind:this={noteEl} type="text" class="bf-st-in" placeholder={t('用途说明（可选）')} data-testid="vault-note-input" bind:value={note} />
        </label>
      </div>
      <div class="bf-vsp-toolbar">
        <button type="submit" class="bf-st-pri" disabled={busy} data-testid="vault-save-btn" onclick={handleSave}>
          {busy ? t('提交中…') : editingRefId ? t('更新凭据') : t('加密保存')}
        </button>
      </div>
    </form>
  {/if}

  {#if actionError}
    <p class="bf-st-err" role="alert" data-testid="vault-action-error">{actionError}</p>
  {:else if feedback}
    <p class="bf-st-fb" role="status" data-testid="vault-feedback">{feedback}</p>
  {/if}

  <div class="bf-st-card">
    <div class="bf-vsp-toolbar">
      <div class="bf-vsp-search-wrap bf-st-grow">
        <input
          type="search"
          class="bf-st-in bf-vsp-search-in"
          placeholder={t('搜索站点、账号或备注…')}
          aria-label={t('搜索密码保险箱凭据')}
          data-testid="vault-search-input"
          bind:value={searchKw}
        />
        {#if searchKw.length > 0}
          <button
            type="button"
            class="bf-vsp-search-clear"
            aria-label={isEn() ? 'Clear search' : '清空搜索'}
            data-testid="vault-search-clear"
            onclick={() => (searchKw = '')}
          >
            <UiIcon name="x" size={14} />
          </button>
        {/if}
      </div>
      {#if workspaceStore.bots.length > 0}
        <select
          class="bf-st-in bf-vsp-bot-sel"
          data-testid="vault-preauth-bot-select"
          aria-label={t('预授权目标 Bot')}
          value={String(resolvedPreauthBotId)}
          onchange={(ev) => (selectedPreauthBotId = Number((ev.currentTarget as HTMLSelectElement).value) || 0)}
        >
          {#each workspaceStore.bots as bot (bot.id)}
            <option value={String(bot.id)}>{bot.name} (#{bot.id})</option>
          {/each}
        </select>
      {/if}
      <span class="bf-vsp-pill" data-testid="vault-count-pill">{t('{count} 条', { count: filteredItems.length })}</span>
      <button type="button" class="bf-st-sec bf-vsp-btn-sm" disabled={vaultStore.loading} data-testid="vault-refresh-btn" onclick={() => void vaultStore.refresh().catch(() => undefined)}>
        {vaultStore.loading ? t('刷新中…') : t('刷新')}
      </button>
    </div>

    {#if vaultStore.loadError}
      <p class="bf-st-err" role="alert" data-testid="vault-load-error">{vaultStore.loadError}</p>
    {:else}
      <div class="bf-vsp-table-wrap">
        <table class="bf-vsp-table" data-testid="vault-table">
          <thead>
            <tr>
              <th>{t('站点')}</th>
              <th>{t('账号与编号')}</th>
              <th>{t('密文')}</th>
              <th>{t('来源')}</th>
              <th>{t('操作')}</th>
            </tr>
          </thead>
          <tbody>
            {#if filteredItems.length === 0}
              <tr>
                <td colspan="5" class="bf-vsp-empty" data-testid="vault-empty">
                  {vaultStore.loading && !vaultStore.loaded ? t('加载中…') : t('暂无凭据')}
                </td>
              </tr>
            {:else}
              {#each filteredItems as item (item.ref_id)}
                {@const src = resolveSourceLabel(item)}
                <tr class="bf-vsp-row-card" data-testid="vault-row-{item.ref_id}">
                  <td>
                    <div class="bf-vsp-scope">{item.scope || t('未命名')}</div>
                    {#if item.note}
                      <div class="bf-vsp-note">{item.note}</div>
                    {/if}
                  </td>
                  <td>
                    <div class="bf-vsp-user" title={item.username}>{item.username || t('未填账号')}</div>
                    <div class="bf-st-mono bf-vsp-ref">{item.ref_id}</div>
                  </td>
                  <td>
                    <span class="bf-vsp-mask" data-testid="vault-mask-{item.ref_id}">
                      <UiIcon name="lock" size={12} />
                      <span>••••••••</span>
                    </span>
                  </td>
                  <td>
                    <span class="bf-vsp-tag" class:is-ai={src.isAi}>{src.text}</span>
                    <div class="bf-vsp-note">{formatUpdatedLabel(item)}</div>
                  </td>
                  <td>
                    <div class="bf-vsp-acts">
                      <button type="button" class="bf-st-sec bf-vsp-btn-sm" data-testid="vault-preauth-btn-{item.ref_id}" disabled={busy} onclick={() => void handlePreauth30m(item)}>
                        {isEn() ? 'Pre-auth 30m' : '预授权 30 分钟'}
                      </button>
                      <button type="button" class="bf-st-sec bf-vsp-btn-sm" data-testid="vault-edit-btn-{item.ref_id}" disabled={busy} onclick={() => openEditor(item)}>
                        {t('编辑')}
                      </button>
                      <button type="button" class="bf-st-sec bf-vsp-btn-sm bf-vsp-danger" data-testid="vault-delete-btn-{item.ref_id}" disabled={busy} onclick={() => void handleDelete(item)}>
                        {t('删除')}
                      </button>
                    </div>
                  </td>
                </tr>
              {/each}
            {/if}
          </tbody>
        </table>
      </div>
    {/if}
  </div>
</div>

<style>
  .bf-vsp-search-wrap { position: relative; display: flex; align-items: center; min-width: 0; max-width: 100%; }
  .bf-vsp-search-wrap .bf-vsp-search-in { width: 100%; min-width: 0; padding-right: 34px; box-sizing: border-box; }
  .bf-vsp-search-clear { position: absolute; right: 2px; width: 32px; height: 32px; border: none; border-radius: var(--radius-sm); background: transparent; color: var(--color-text-muted); display: inline-flex; align-items: center; justify-content: center; cursor: pointer; touch-action: manipulation; }
  .bf-vsp-search-clear:hover { color: var(--color-text-primary); background: var(--color-surface-hover); }
  @media (pointer: coarse) { .bf-vsp-search-clear { width: 36px; height: 36px; } }
</style>

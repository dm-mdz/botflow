<script lang="ts">
  import './settings-shared.css';
  import './vault-settings-pane.css';
  import { untrack } from 'svelte';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { rpcClient } from '../../rpc/client';
  import { vaultStore, type VaultMetaItem } from '../../stores/vault.svelte';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { clearOnDestroy } from '../common/dom-actions';

  let searchKw = $state('');
  let editorOpen = $state(false);
  let editingRefId = $state('');
  let scope = $state('');
  let username = $state('');
  let note = $state('');
  // Strictly uncontrolled DOM input — password never enters Svelte $state or storage
  let secretEl: HTMLInputElement | undefined = $state();
  let busy = $state(false);
  let feedback = $state<string | null>(null);
  let actionError = $state<string | null>(null);
  let vaultFillBusyBotId = $state<number | null>(null);
  let authExpanded = $state(false);

  const activeBots = $derived(workspaceStore.bots.filter((b) => !b.retiredMs));
  const authorizedBotCount = $derived(
    activeBots.filter((b) => Boolean(b.vaultFillTerm) || Boolean(b.vaultFillBrowser)).length,
  );

  async function toggleBotVaultFill(
    bot: BotItem,
    field: 'vaultFillTerm' | 'vaultFillBrowser',
    checked: boolean,
  ): Promise<void> {
    if (vaultFillBusyBotId === bot.id) return;
    vaultFillBusyBotId = bot.id;
    actionError = null;
    try {
      await workspaceStore.updateBot(bot.id, { [field]: checked });
    } catch (err) {
      actionError =
        err instanceof Error
          ? err.message
          : (isEn() ? 'Failed to update autofill permission' : '更新无明文代填授权失败');
    } finally {
      vaultFillBusyBotId = null;
    }
  }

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
      const mm = String(d.getMonth() + 1).padStart(2, '0');
      const dd = String(d.getDate()).padStart(2, '0');
      const hh = String(d.getHours()).padStart(2, '0');
      const mi = String(d.getMinutes()).padStart(2, '0');
      return `${mm}-${dd} ${hh}:${mi}`;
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

  function openAddForm(): void {
    editingRefId = '';
    scope = '';
    username = '';
    note = '';
    if (secretEl) secretEl.value = '';
    actionError = null;
    feedback = null;
    editorOpen = true;
  }

  function openEditForm(item: VaultMetaItem): void {
    editingRefId = item.ref_id;
    scope = item.scope;
    username = item.username;
    note = item.note;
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

  async function handleSave(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    const rawSecret = secretEl?.value ?? '';
    if (secretEl) secretEl.value = '';
    if (busy) return;
    const trimmedScope = scope.trim();
    if (!trimmedScope) {
      actionError = t('请填写站点或服务名');
      return;
    }
    if (!editingRefId && rawSecret.length === 0) {
      actionError = t('请输入密码或密钥');
      return;
    }
    busy = true;
    actionError = null;
    feedback = null;
    try {
      await rpcClient.callSensitive<{ ref_id?: string }>('sec.vault.upsert', {
        ...(editingRefId ? { ref_id: editingRefId } : {}),
        scope: trimmedScope,
        ...(username.trim() ? { username: username.trim() } : {}),
        ...(note.trim() ? { note: note.trim() } : {}),
        ...(rawSecret.length > 0 ? { secret: rawSecret } : {}),
      });
      const wasEdit = Boolean(editingRefId);
      closeEditor();
      feedback = wasEdit ? t('已更新凭据') : t('已保存凭据');
      await vaultStore.refresh().catch(() => undefined);
    } catch (err) {
      actionError = err instanceof Error ? err.message : t('保存凭据失败');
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
      await rpcClient.call('sec.vault.delete', { ref_id: item.ref_id });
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
    <p class="bf-vsp-sub">{t('本机加密保存，不显示明文，支持安全代填。')}</p>
    <button
      type="button"
      class="bf-st-pri"
      data-testid="vault-add-btn"
      onclick={openAddForm}
    >
      {t('+ 新增凭据')}
    </button>
  </div>

  {#if editorOpen}
    <form class="bf-vsp-editor" data-testid="vault-editor-panel" onsubmit={handleSave}>
      <div class="bf-vsp-editor-head">
        <strong class="bf-st-lbl">{editingRefId ? t('编辑凭据') : t('新增凭据')}</strong>
        <button type="button" class="bf-st-sec bf-vsp-btn-sm" onclick={closeEditor}>
          {t('取消')}
        </button>
      </div>
      <div class="bf-vsp-grid">
        <label class="bf-vsp-field">
          <span>{t('站点 / 服务')}</span>
          <input
            type="text"
            class="bf-st-in"
            placeholder={t('例如 https://github.com')}
            data-testid="vault-scope-input"
            bind:value={scope}
          />
        </label>
        <label class="bf-vsp-field">
          <span>{t('账号')}</span>
          <input
            type="text"
            class="bf-st-in"
            placeholder={t('用户名或邮箱（可选）')}
            data-testid="vault-username-input"
            bind:value={username}
          />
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
          <input
            type="text"
            class="bf-st-in"
            placeholder={t('用途说明（可选）')}
            data-testid="vault-note-input"
            bind:value={note}
          />
        </label>
      </div>
      <div class="bf-vsp-toolbar">
        <button type="submit" class="bf-st-pri" disabled={busy} data-testid="vault-save-btn">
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
      <input
        type="search"
        class="bf-st-in bf-st-grow"
        placeholder={t('搜索站点、账号或备注…')}
        aria-label={t('搜索密码保险箱凭据')}
        data-testid="vault-search-input"
        bind:value={searchKw}
      />
      <span class="bf-vsp-pill" data-testid="vault-count-pill">
        {t('{count} 条', { count: filteredItems.length })}
      </span>
      <button
        type="button"
        class="bf-st-sec bf-vsp-btn-sm"
        disabled={vaultStore.loading}
        data-testid="vault-refresh-btn"
        onclick={() => void vaultStore.refresh().catch(() => undefined)}
      >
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
                <tr data-testid="vault-row-{item.ref_id}">
                  <td>
                    <div class="bf-vsp-scope">{item.scope || t('未命名')}</div>
                    {#if item.note}
                      <div class="bf-vsp-note">{item.note}</div>
                    {/if}
                  </td>
                  <td>
                    <div>{item.username || t('未填账号')}</div>
                    <div class="bf-st-mono">{item.ref_id}</div>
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
                      <button
                        type="button"
                        class="bf-st-sec bf-vsp-btn-sm"
                        data-testid="vault-edit-btn-{item.ref_id}"
                        disabled={busy}
                        onclick={() => openEditForm(item)}
                      >
                        {t('编辑')}
                      </button>
                      <button
                        type="button"
                        class="bf-st-sec bf-vsp-btn-sm bf-vsp-danger"
                        data-testid="vault-delete-btn-{item.ref_id}"
                        disabled={busy}
                        onclick={() => void handleDelete(item)}
                      >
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

  <div class="bf-st-card" data-testid="vault-bot-fill-section">
    <button
      type="button"
      class="bf-vsp-auth-toggle"
      aria-expanded={authExpanded}
      data-testid="vault-bot-auth-toggle"
      onclick={() => {
        authExpanded = !authExpanded;
      }}
    >
      <div class="bf-st-meta">
        <span class="bf-st-lbl">
          <UiIcon name="shield" size={14} />
          {isEn() ? 'Bot Plaintext-Free Vault Autofill' : 'Bot 无明文代填授权'}
        </span>
        <span class="bf-st-sub">
          {isEn()
            ? 'Core injects credentials directly into terminal/browser inputs; AI can never read plaintext passwords.'
            : '由核心直接注入目标终端/输入框，AI 永远无法读取密码明文'}
        </span>
      </div>
      <div class="bf-vsp-auth-right">
        <span class="bf-vsp-pill" data-testid="vault-bot-auth-count">
          {isEn()
            ? `${authorizedBotCount} / ${activeBots.length} authorized`
            : `已授权 ${authorizedBotCount} / ${activeBots.length} 位`}
        </span>
        <span class="bf-vsp-auth-chev" class:is-open={authExpanded} aria-hidden="true">
          <UiIcon name="chevron-down" size={14} />
        </span>
      </div>
    </button>
    {#if authExpanded}
      {#if activeBots.length === 0}
        <p class="bf-vsp-empty">{isEn() ? 'No active bots' : '暂无活跃 Bot'}</p>
      {:else}
        <div class="bf-vsp-fill-list">
          {#each activeBots as bot (bot.id)}
            <div class="bf-st-row" data-testid="vault-bot-fill-row-{bot.id}">
              <div class="bf-st-meta">
                <span class="bf-st-lbl"><UiIcon name="key" size={13} /> {bot.name}</span>
              </div>
              <div class="bf-vsp-acts">
                <label class="bf-vsp-chk">
                  <input
                    type="checkbox"
                    checked={Boolean(bot.vaultFillTerm)}
                    disabled={vaultFillBusyBotId === bot.id}
                    data-testid="vault-bot-fill-term-{bot.id}"
                    onchange={(ev) =>
                      void toggleBotVaultFill(
                        bot,
                        'vaultFillTerm',
                        (ev.currentTarget as HTMLInputElement).checked,
                      )}
                  />
                  <span>{isEn() ? 'Terminal autofill' : '终端代填'}</span>
                </label>
                <label class="bf-vsp-chk">
                  <input
                    type="checkbox"
                    checked={Boolean(bot.vaultFillBrowser)}
                    disabled={vaultFillBusyBotId === bot.id}
                    data-testid="vault-bot-fill-browser-{bot.id}"
                    onchange={(ev) =>
                      void toggleBotVaultFill(
                        bot,
                        'vaultFillBrowser',
                        (ev.currentTarget as HTMLInputElement).checked,
                      )}
                  />
                  <span>{isEn() ? 'Browser autofill' : '浏览器代填'}</span>
                </label>
              </div>
            </div>
          {/each}
        </div>
      {/if}
    {/if}
  </div>
</div>

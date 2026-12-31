<script lang="ts">
  import { untrack } from 'svelte';
  import './settings_shared.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import {
    deleteBrowserAclRule,
    fetchBrowserAclRules,
    saveBrowserAclRule,
    type BrowserAclMode,
    type BrowserAclRule,
  } from './bot_exec_helpers';

  interface Props {
    projId?: number | null;
    onProjectChange?: (projId: number) => void;
  }

  let { projId = null, onProjectChange }: Props = $props();

  let selectedAclProjId = $state<number | null>(null);
  let aclRules = $state<BrowserAclRule[]>([]);
  let aclLoaded = $state(false);
  let aclBusy = $state(false);
  let aclError = $state<string | null>(null);
  let envMsg = $state<string | null>(null);
  let newAclMode = $state<BrowserAclMode>('whitelist');
  let newAclPattern = $state('');
  let editingRuleId = $state<number | null>(null);
  let editMode = $state<BrowserAclMode>('whitelist');
  let editPattern = $state('');
  let aclOpen = $state(false);
  let aclLoadSeq = 0;

  $effect(() => {
    const nextProjId = projId ?? null;
    untrack(() => {
      selectedAclProjId = nextProjId;
    });
  });

  const effectiveAclProjId = $derived.by(() => {
    const projects = workspaceStore.projects;
    if (selectedAclProjId && selectedAclProjId > 0) {
      if (projects.length === 0 || projects.some((p) => p.id === selectedAclProjId)) {
        return selectedAclProjId;
      }
    }
    if (projId && projId > 0) {
      if (projects.length === 0 || projects.some((p) => p.id === projId)) {
        return projId;
      }
    }
    return projects[0]?.id ?? 0;
  });

  async function loadAclRules(targetProjId: number, announce: boolean): Promise<void> {
    const seq = ++aclLoadSeq;
    aclError = null;
    if (announce) envMsg = null;
    aclBusy = true;
    try {
      const list = await fetchBrowserAclRules(targetProjId);
      if (seq !== aclLoadSeq) return;
      aclRules = list;
      aclLoaded = true;
      if (list.length > 0) aclOpen = true;
      if (announce) {
        envMsg = t('已加载 {count} 条内置浏览器 URL 访问控制规则', { count: list.length });
      }
    } catch (err) {
      if (seq !== aclLoadSeq) return;
      aclError = err instanceof Error ? err.message : t('读取浏览器 ACL 规则失败');
    } finally {
      if (seq === aclLoadSeq) aclBusy = false;
    }
  }

  $effect(() => {
    const targetPid = effectiveAclProjId;
    untrack(() => { editingRuleId = null; });
    onProjectChange?.(targetPid);
    void loadAclRules(targetPid, false);
  });

  function handleProjectChange(ev: Event): void {
    const nextVal = Number((ev.currentTarget as HTMLSelectElement).value);
    selectedAclProjId = Number.isSafeInteger(nextVal) && nextVal > 0 ? nextVal : null;
  }

  async function handleAddAclRule(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    const pattern = newAclPattern.trim();
    if (!pattern) {
      aclError = t('请输入 URL 或域名规则模式');
      return;
    }
    if (effectiveAclProjId <= 0) {
      aclError = t('请先选择项目');
      return;
    }
    aclBusy = true;
    aclError = null;
    envMsg = null;
    try {
      await saveBrowserAclRule({
        projId: effectiveAclProjId,
        mode: newAclMode,
        pattern,
        enabled: true,
      });
      newAclPattern = '';
      await loadAclRules(effectiveAclProjId, false);
      envMsg = t('已添加访问控制规则：{pattern}', { pattern });
    } catch (err) {
      aclError = err instanceof Error ? err.message : t('保存浏览器 ACL 规则失败');
    } finally {
      aclBusy = false;
    }
  }

  function startEditRule(rule: BrowserAclRule): void {
    editingRuleId = rule.id;
    editMode = rule.mode;
    editPattern = rule.pattern;
    aclError = null;
  }

  function cancelEditRule(): void {
    editingRuleId = null;
    editPattern = '';
  }

  async function handleSaveEditRule(rule: BrowserAclRule): Promise<void> {
    const pattern = editPattern.trim();
    if (!pattern) {
      aclError = t('请输入 URL 或域名规则模式');
      return;
    }
    const targetProjId = rule.projId > 0 ? rule.projId : effectiveAclProjId;
    aclBusy = true;
    aclError = null;
    envMsg = null;
    try {
      await saveBrowserAclRule({
        id: rule.id > 0 ? rule.id : undefined,
        projId: targetProjId,
        mode: editMode,
        pattern,
        enabled: rule.enabled,
      });
      editingRuleId = null;
      await loadAclRules(effectiveAclProjId, false);
      envMsg = t('已更新访问控制规则：{pattern}', { pattern });
    } catch (err) {
      aclError = err instanceof Error ? err.message : t('保存浏览器 ACL 规则失败');
    } finally {
      aclBusy = false;
    }
  }

  async function handleToggleAclRule(rule: BrowserAclRule): Promise<void> {
    const targetProjId = rule.projId > 0 ? rule.projId : effectiveAclProjId;
    aclBusy = true;
    aclError = null;
    envMsg = null;
    try {
      await saveBrowserAclRule({
        id: rule.id > 0 ? rule.id : undefined,
        projId: targetProjId,
        mode: rule.mode,
        pattern: rule.pattern,
        enabled: !rule.enabled,
      });
      await loadAclRules(effectiveAclProjId, false);
      envMsg = !rule.enabled
        ? t('已启用规则：{pattern}', { pattern: rule.pattern })
        : t('已停用规则：{pattern}', { pattern: rule.pattern });
    } catch (err) {
      aclError = err instanceof Error ? err.message : t('切换浏览器 ACL 规则失败');
    } finally {
      aclBusy = false;
    }
  }

  async function handleDeleteAclRule(rule: BrowserAclRule): Promise<void> {
    const targetProjId = rule.projId > 0 ? rule.projId : effectiveAclProjId;
    aclBusy = true;
    aclError = null;
    envMsg = null;
    try {
      await deleteBrowserAclRule(rule.id, targetProjId);
      if (editingRuleId === rule.id) editingRuleId = null;
      await loadAclRules(effectiveAclProjId, false);
      envMsg = t('已删除访问控制规则：{pattern}', { pattern: rule.pattern });
    } catch (err) {
      aclError = err instanceof Error ? err.message : t('删除浏览器 ACL 规则失败');
    } finally {
      aclBusy = false;
    }
  }
</script>

<details class="bf-card bf-st-fold" data-testid="browser-acl-fold" bind:open={aclOpen}>
  <summary class="bf-st-fold-sum" data-testid="browser-acl-summary">
    <span class="bf-st-card-title">{t('浏览器 URL 访问控制 (ACL)')}</span>
    <span class="bf-st-fold-right">
      <span class="bf-sub" data-testid="acl-rule-count">
        {t('{count} 条', { count: aclRules.length })}
      </span>
      <span class="bf-st-fold-caret" aria-hidden="true"></span>
    </span>
  </summary>

  <div class="bf-st-fold-body">
    <div class="bf-be-head">
      <div class="bf-be-head-acts">
        <select
          class="bf-in"
          aria-label={t('选择项目')}
          data-testid="acl-proj-select"
          value={effectiveAclProjId > 0 ? String(effectiveAclProjId) : ''}
          onchange={handleProjectChange}
        >
          {#if workspaceStore.projects.length > 0}
            {#each workspaceStore.projects as p (p.id)}
              <option value={String(p.id)}>{p.name}</option>
            {/each}
          {:else if effectiveAclProjId > 0}
            <option value={String(effectiveAclProjId)}>
              {t('项目 #{id}', { id: effectiveAclProjId })}
            </option>
          {:else}
            <option value="">{t('当前未选择项目')}</option>
          {/if}
        </select>
        <button
          type="button"
          class="bf-sec"
          data-testid="acl-refresh-btn"
          disabled={aclBusy}
          onclick={() => void loadAclRules(effectiveAclProjId, true)}
        >
          {t('刷新规则')}
        </button>
      </div>
    </div>

    <form class="bf-acl-add-form" data-testid="acl-add-form" onsubmit={handleAddAclRule}>
      <select
        class="bf-in"
        aria-label={t('规则类型')}
        data-testid="acl-add-mode"
        bind:value={newAclMode}
      >
        <option value="whitelist">{t('白名单（允许）')}</option>
        <option value="blacklist">{t('黑名单（拦截）')}</option>
      </select>
      <input
        type="text"
        class="bf-in"
        aria-label={t('URL 或域名规则模式')}
        placeholder="https://example.com/*"
        data-testid="acl-add-pattern"
        bind:value={newAclPattern}
      />
      <button
        type="submit"
        class="bf-pri"
        data-testid="acl-add-btn"
        disabled={aclBusy || effectiveAclProjId <= 0}
      >
        {t('添加规则')}
      </button>
    </form>

    {#if aclError}
      <p class="bf-fb is-err" role="alert" data-testid="acl-error">{aclError}</p>
    {/if}

    {#if aclRules.length === 0}
      <p class="bf-sub" data-testid="acl-empty">
        {aclLoaded
          ? t('当前未配置浏览器 URL 访问控制规则。')
          : t('正在加载浏览器 URL 访问控制规则…')}
      </p>
    {:else}
      <ul class="bf-be-list" data-testid="acl-rule-list">
        {#each aclRules as rule (rule.id > 0 ? rule.id : `${rule.projId}:${rule.mode}:${rule.pattern}`)}
          <li class="bf-row" data-testid="acl-rule-row">
            {#if editingRuleId === rule.id && rule.id > 0}
              <div class="bf-acl-edit-row" style="width:100%">
                <select
                  class="bf-in"
                  aria-label={t('编辑规则类型')}
                  data-testid="acl-edit-mode-{rule.id}"
                  bind:value={editMode}
                >
                  <option value="whitelist">{t('白名单（允许）')}</option>
                  <option value="blacklist">{t('黑名单（拦截）')}</option>
                </select>
                <input
                  type="text"
                  class="bf-in"
                  aria-label={t('编辑规则模式')}
                  data-testid="acl-edit-pattern-{rule.id}"
                  bind:value={editPattern}
                />
                <button
                  type="button"
                  class="bf-pri is-sm"
                  data-testid="acl-edit-save-{rule.id}"
                  disabled={aclBusy}
                  onclick={() => void handleSaveEditRule(rule)}
                >
                  {t('保存')}
                </button>
                <button
                  type="button"
                  class="bf-sec is-sm"
                  data-testid="acl-edit-cancel-{rule.id}"
                  onclick={cancelEditRule}
                >
                  {t('取消')}
                </button>
              </div>
            {:else}
              <span class="bf-mono bf-acl-pat" title={rule.pattern}>{rule.pattern}</span>
              <div class="bf-acl-acts">
                <span
                  class="bf-tag"
                  class:is-block={rule.enabled && rule.action === 'block'}
                  class:is-disabled={!rule.enabled}
                  data-testid="acl-rule-badge"
                >
                  {#if !rule.enabled}
                    {t('已停用')}
                  {:else}
                    {rule.action === 'allow' ? t('白名单') : t('黑名单')}
                  {/if}
                </span>
                <button
                  type="button"
                  class="bf-sec is-sm"
                  data-testid="acl-toggle-btn-{rule.id}"
                  disabled={aclBusy}
                  onclick={() => void handleToggleAclRule(rule)}
                >
                  {rule.enabled ? t('停用') : t('启用')}
                </button>
                <button
                  type="button"
                  class="bf-sec is-sm"
                  data-testid="acl-edit-btn-{rule.id}"
                  disabled={aclBusy}
                  onclick={() => startEditRule(rule)}
                >
                  {t('编辑')}
                </button>
                <button
                  type="button"
                  class="bf-sec is-sm is-danger"
                  data-testid="acl-delete-btn-{rule.id}"
                  disabled={aclBusy || rule.id <= 0}
                  onclick={() => void handleDeleteAclRule(rule)}
                >
                  {t('删除')}
                </button>
              </div>
            {/if}
          </li>
        {/each}
      </ul>
    {/if}
    {#if envMsg}<p class="bf-fb" role="status" data-testid="acl-status">{envMsg}</p>{/if}
  </div>
</details>

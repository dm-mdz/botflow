<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import {
    deleteBrowserAclRule,
    saveBrowserAclRule,
    type BrowserAclMode,
    type BrowserAclRule,
  } from '../settings/bot-exec-helpers';

  interface Props {
    projId: number;
    rules: readonly BrowserAclRule[];
    onChanged: () => Promise<void> | void;
    onError: (msg: string) => void;
  }

  let { projId, rules, onChanged, onError }: Props = $props();

  let newPattern = $state('');
  let newMode = $state<BrowserAclMode>('whitelist');
  let busy = $state(false);
  let editingId = $state<number | null>(null);
  let editMode = $state<BrowserAclMode>('whitelist');
  let editPattern = $state('');

  async function addRule(): Promise<void> {
    const pat = newPattern.trim();
    if (!pat || busy) return;
    busy = true;
    try {
      await saveBrowserAclRule({ projId, mode: newMode, pattern: pat, enabled: true });
      newPattern = '';
      await onChanged();
    } catch (err) {
      onError(err instanceof Error ? err.message : t('保存浏览器 ACL 规则失败'));
    } finally {
      busy = false;
    }
  }

  async function toggleRule(rule: BrowserAclRule): Promise<void> {
    if (busy) return;
    busy = true;
    try {
      await saveBrowserAclRule({
        id: rule.id > 0 ? rule.id : undefined,
        projId: rule.projId > 0 ? rule.projId : projId,
        mode: rule.mode,
        pattern: rule.pattern,
        enabled: !rule.enabled,
      });
      await onChanged();
    } catch (err) {
      onError(err instanceof Error ? err.message : t('切换浏览器 ACL 规则失败'));
    } finally {
      busy = false;
    }
  }

  function startEdit(rule: BrowserAclRule): void {
    editingId = rule.id;
    editMode = rule.mode;
    editPattern = rule.pattern;
  }

  async function saveEdit(rule: BrowserAclRule): Promise<void> {
    const pat = editPattern.trim();
    if (!pat || busy) return;
    busy = true;
    try {
      await saveBrowserAclRule({
        id: rule.id > 0 ? rule.id : undefined,
        projId: rule.projId > 0 ? rule.projId : projId,
        mode: editMode,
        pattern: pat,
        enabled: rule.enabled,
      });
      editingId = null;
      await onChanged();
    } catch (err) {
      onError(err instanceof Error ? err.message : t('保存浏览器 ACL 规则失败'));
    } finally {
      busy = false;
    }
  }

  async function removeRule(rule: BrowserAclRule): Promise<void> {
    if (busy || rule.id <= 0) return;
    busy = true;
    try {
      await deleteBrowserAclRule(rule.id, rule.projId > 0 ? rule.projId : projId);
      if (editingId === rule.id) editingId = null;
      await onChanged();
    } catch (err) {
      onError(err instanceof Error ? err.message : t('删除浏览器 ACL 规则失败'));
    } finally {
      busy = false;
    }
  }
</script>

<div class="bf-acl-panel" role="region" aria-label="网址访问控制面板" data-testid="browser-acl-panel">
  <div class="bf-acl-add">
    <input
      class="bf-url-in"
      aria-label="URL 规则模式"
      placeholder="https://example.com/*"
      data-testid="browser-acl-add-pattern"
      bind:value={newPattern}
    />
    <select
      class="bf-acl-sel"
      aria-label="URL 规则模式类型"
      data-testid="browser-acl-add-mode"
      bind:value={newMode}
    >
      <option value="whitelist">{t('白名单（允许）')}</option>
      <option value="blacklist">{t('黑名单（拦截）')}</option>
    </select>
    <button
      type="button"
      class="bf-go-btn"
      data-testid="browser-acl-add-btn"
      disabled={busy}
      onclick={() => void addRule()}
    >
      {t('添加规则')}
    </button>
  </div>

  {#each rules as rule (rule.id > 0 ? rule.id : `${rule.projId}:${rule.mode}:${rule.pattern}`)}
    <div class="bf-acl-row" data-testid="browser-acl-row">
      {#if editingId === rule.id && rule.id > 0}
        <select
          class="bf-acl-sel"
          aria-label="编辑规则类型"
          data-testid="browser-acl-edit-mode-{rule.id}"
          bind:value={editMode}
        >
          <option value="whitelist">{t('白名单（允许）')}</option>
          <option value="blacklist">{t('黑名单（拦截）')}</option>
        </select>
        <input
          class="bf-url-in"
          aria-label="编辑规则模式"
          data-testid="browser-acl-edit-pattern-{rule.id}"
          bind:value={editPattern}
        />
        <button
          type="button"
          class="bf-go-btn"
          data-testid="browser-acl-edit-save-{rule.id}"
          disabled={busy}
          onclick={() => void saveEdit(rule)}
        >
          {t('保存')}
        </button>
        <button
          type="button"
          class="bf-nav-act"
          data-testid="browser-acl-edit-cancel-{rule.id}"
          onclick={() => (editingId = null)}
        >
          {t('取消')}
        </button>
      {:else}
        <input
          type="checkbox"
          aria-label={`启用规则 ${rule.pattern}`}
          data-testid="browser-acl-toggle-{rule.id}"
          checked={rule.enabled}
          disabled={busy}
          onchange={() => void toggleRule(rule)}
        />
        <code class="bf-acl-code">{rule.pattern}</code>
        <span class="bf-acl-badge">{rule.mode === 'blacklist' ? t('黑名单') : t('白名单')}</span>
        <button
          type="button"
          class="bf-nav-act"
          data-testid="browser-acl-edit-{rule.id}"
          disabled={busy}
          onclick={() => startEdit(rule)}
        >
          {t('编辑')}
        </button>
        <button
          type="button"
          class="bf-nav-act is-danger"
          data-testid="browser-acl-delete-{rule.id}"
          disabled={busy || rule.id <= 0}
          onclick={() => void removeRule(rule)}
        >
          {t('删除')}
        </button>
      {/if}
    </div>
  {/each}
</div>

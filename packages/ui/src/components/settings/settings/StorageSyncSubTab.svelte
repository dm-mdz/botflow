<script lang="ts">
  import './settings_shared.css';
  import { untrack } from 'svelte';
  import { t } from '../../../lib/i18n/index.svelte';
import { callSettingsRpc } from '../../../bindings/actions/settings_rpc_actions';
  import { workspaceStore, type ProjectItem } from '../../../bindings/workspace.svelte';

  let syncPolicyByUid = $state<Record<string, boolean>>({});
  let savingUid = $state<string | null>(null);
  let errorMsg = $state<string | null>(null);

  const activeProjects = $derived(workspaceStore.projects.filter((p) => !p.archived));

  function projSyncKey(proj: ProjectItem): string {
    return proj.projUid || String(proj.id);
  }

  function isSyncEnabled(proj: ProjectItem): boolean {
    const key = projSyncKey(proj);
    return syncPolicyByUid[key] ?? true;
  }

  const enabledCount = $derived(activeProjects.filter((p) => isSyncEnabled(p)).length);

  async function loadSyncPolicies(): Promise<void> {
    try {
      const res = await callSettingsRpc<{
        policies?: Array<{ proj_uid?: string; sync_enabled?: boolean }>;
      }>('dev.sync.policy_get', {});
      const list = Array.isArray(res?.policies) ? res.policies : [];
      const next: Record<string, boolean> = {};
      for (const item of list) {
        if (typeof item.proj_uid === 'string' && item.proj_uid) {
          next[item.proj_uid] = item.sync_enabled !== false;
        }
      }
      syncPolicyByUid = next;
    } catch (err) {
      // Keep default sync policy when offline
      void err;
    }
  }

  $effect(() => {
    untrack(() => void loadSyncPolicies());
  });

  async function toggleSync(proj: ProjectItem, enabled: boolean): Promise<void> {
    const key = projSyncKey(proj);
    const prev = isSyncEnabled(proj);
    savingUid = key;
    errorMsg = null;
    syncPolicyByUid = { ...syncPolicyByUid, [key]: enabled };
    try {
      await callSettingsRpc('dev.sync.policy_set', {
        proj_uid: key,
        proj_id: proj.id,
        sync_enabled: enabled,
      });
    } catch (err) {
      syncPolicyByUid = { ...syncPolicyByUid, [key]: prev };
      errorMsg = err instanceof Error ? err.message : t('更新项目同步策略失败');
    } finally {
      savingUid = null;
    }
  }
</script>

<details class="bf-st-card bf-st-fold" data-testid="storage-sync-subtab">
  <summary class="bf-st-fold-sum" data-testid="storage-sync-summary">
    <span class="bf-st-card-title">{t('项目同步')}</span>
    <span class="bf-st-fold-right">
      <span class="bf-st-sub" data-testid="storage-sync-count">
        {t('已开启')} {enabledCount}/{activeProjects.length}
      </span>
      <span class="bf-st-fold-caret" aria-hidden="true"></span>
    </span>
  </summary>

  <div class="bf-st-fold-body">
    <p class="bf-st-sub">
      {t('按项目开启跨设备同步（{enabled}/{total}）', {
        enabled: enabledCount,
        total: activeProjects.length,
      })}
    </p>

    {#if errorMsg}
      <p class="bf-st-err" role="alert">{errorMsg}</p>
    {/if}

    {#if activeProjects.length === 0}
      <div class="bf-st-empty">
        {t('暂无活动项目，新建后可在此配置同步')}
      </div>
    {:else}
      <ul class="bf-st-list">
        {#each activeProjects as proj (proj.id)}
          {@const enabled = isSyncEnabled(proj)}
          {@const key = projSyncKey(proj)}
          <li class="bf-st-item">
            <label class="bf-sync-toggle">
              <div class="bf-st-meta">
                <span class="bf-st-lbl">{proj.name}</span>
                <span class="bf-st-mono">{proj.workspacePath || t('默认本地工作目录')}</span>
                {#if !enabled}
                  <span class="bf-sync-freeze-hint" data-testid="sync-freeze-hint-{proj.id}">
                    {t('已停用同步，其他设备副本不删除')}
                  </span>
                {/if}
              </div>
              <input
                type="checkbox"
                class="bf-st-chk"
                data-testid="sync-toggle-{proj.id}"
                disabled={savingUid === key}
                checked={enabled}
                onchange={(ev) =>
                  void toggleSync(proj, (ev.currentTarget as HTMLInputElement).checked)}
              />
            </label>
          </li>
        {/each}
      </ul>
    {/if}
  </div>
</details>

<style>
  .bf-sync-toggle {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: var(--space-3);
    width: 100%;
    cursor: pointer;
  }
  .bf-sync-freeze-hint {
    font-size: var(--bf-st-fs-caption, 0.75rem);
    color: var(--color-warning);
  }
</style>

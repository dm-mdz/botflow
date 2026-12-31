<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { projectGroupsStore, type ProjectGroupItem } from '../../bindings/project_groups.svelte';
  import { workspaceStore, type BotItem, type ProjectItem } from '../../bindings/workspace.svelte';
  import BotAvatar from './BotAvatar.svelte';
  import ModalShell from './ModalShell.svelte';
  import UiIcon from './UiIcon.svelte';

  interface Props {
    open: boolean;
    projects: readonly ProjectItem[];
    onClose: () => void;
  }

  let { open, projects, onClose }: Props = $props();
  let viewMode = $state<'list' | 'create' | 'edit'>('list');
  let editingGroupId = $state<string | null>(null);
  let draftName = $state('');
  let draftProjIds = $state<number[]>([]);

  const groups = $derived(projectGroupsStore.sortedGroups);
  const editingGroup = $derived(editingGroupId ? (groups.find((g) => g.id === editingGroupId) ?? null) : null);
  const draftProjSet = $derived(new Set(draftProjIds));

  const leadBotByProjId = $derived.by(() => {
    const map = new Map<number, BotItem | null>();
    for (const proj of projects) {
      const bots = workspaceStore.botsByProject(proj.id, false);
      const lead = (proj.managerBotId ? bots.find((b) => b.id === proj.managerBotId) : null) ?? bots[0] ?? null;
      map.set(proj.id, lead);
    }
    return map;
  });

  const otherGroupByProjId = $derived.by(() => {
    const map = new Map<number, string>();
    for (const g of groups) {
      if (g.id === editingGroupId) continue;
      for (const pid of g.projectIds) {
        if (!map.has(pid)) map.set(pid, g.name);
      }
    }
    return map;
  });

  const inCurrentGroup = $derived(projects.filter((p) => draftProjSet.has(p.id)));
  const ungroupedProjs = $derived(projects.filter((p) => !draftProjSet.has(p.id) && !otherGroupByProjId.has(p.id)));
  const inOtherGroupProjs = $derived(projects.filter((p) => !draftProjSet.has(p.id) && otherGroupByProjId.has(p.id)));

  function resetToList(): void {
    viewMode = 'list';
    editingGroupId = null;
    draftName = '';
    draftProjIds = [];
  }

  function handleClose(): void {
    resetToList();
    onClose();
  }

  function enterCreate(): void {
    editingGroupId = null;
    draftName = '';
    draftProjIds = [];
    viewMode = 'create';
  }

  function enterEdit(grp: ProjectGroupItem): void {
    editingGroupId = grp.id;
    draftName = grp.name;
    draftProjIds = [...grp.projectIds];
    viewMode = 'edit';
  }

  function toggleDraftProj(projId: number): void {
    draftProjIds = draftProjSet.has(projId)
      ? draftProjIds.filter((id) => id !== projId)
      : [...draftProjIds, projId];
  }

  function handleSave(ev?: SubmitEvent): void {
    ev?.preventDefault();
    const trimmed = draftName.trim();
    if (!trimmed) return;
    if (viewMode === 'create') {
      projectGroupsStore.createGroup(trimmed, draftProjIds);
    } else if (editingGroup) {
      projectGroupsStore.updateGroup(editingGroup.id, { name: trimmed, projectIds: draftProjIds });
    }
    resetToList();
  }

  function handleDelete(): void {
    if (!editingGroup) return;
    projectGroupsStore.deleteGroup(editingGroup.id);
    resetToList();
  }
</script>

{#snippet projRow(proj: ProjectItem, checked: boolean, otherGroupName?: string)}
  {@const lead = leadBotByProjId.get(proj.id)}
  <button
    type="button"
    role="checkbox"
    aria-checked={checked}
    class="bf-pgm-proj-row"
    class:is-checked={checked}
    data-testid="pg-proj-check-{proj.id}"
    onclick={() => toggleDraftProj(proj.id)}
  >
    <BotAvatar
      botId={lead?.id}
      avatarJson={lead?.avatarJson}
      name={lead?.name ?? proj.name}
      size={26}
      showStatus={false}
      animated={false}
    />
    <span class="bf-pgm-proj-name">{proj.name}</span>
    {#if otherGroupName}
      <span class="bf-pgm-other-pill" title={otherGroupName}>{otherGroupName}</span>
    {/if}
    <span class="bf-pgm-check" class:is-checked={checked} aria-hidden="true">
      {#if checked}<UiIcon name="check" size={13} />{/if}
    </span>
  </button>
{/snippet}

<ModalShell
  {open}
  title={viewMode === 'list' ? t('管理项目分组') : viewMode === 'create' ? t('新建分组') : t('编辑分组')}
  overlayId="project-group-manager-modal"
  size="md"
  onClose={handleClose}
>
  <div class="bf-pgm-wrap" data-testid="project-group-manager-modal">
    {#if viewMode === 'list'}
      <button type="button" class="bf-pgm-new-btn" data-testid="pg-new-group-btn" onclick={enterCreate}>
        <UiIcon name="plus" size={15} />
        <span>{t('新建分组')}</span>
      </button>

      {#if groups.length === 0}
        <p class="bf-pgm-empty" data-testid="pg-empty-hint">
          {t('暂无项目分组，新建后可将项目归类折叠展示')}
        </p>
      {:else}
        <div class="bf-pgm-list" data-testid="pg-group-list">
          {#each groups as grp (grp.id)}
            <button
              type="button"
              class="bf-pgm-grp-row"
              data-testid="pg-group-row-{grp.id}"
              onclick={() => enterEdit(grp)}
            >
              <span class="bf-pgm-grp-name">{grp.name}</span>
              <span class="bf-pgm-grp-cnt">{t('{count} 个项目', { count: grp.projectIds.length })}</span>
              <span class="bf-pgm-grp-chev" aria-hidden="true"><UiIcon name="chevron-right" size={15} /></span>
            </button>
          {/each}
        </div>
      {/if}

      <div class="bf-pgm-foot">
        <button type="button" class="bf-pgm-sec" data-testid="pg-close-btn" onclick={handleClose}>
          {t('完成')}
        </button>
      </div>
    {:else}
      <form class="bf-pgm-l2" onsubmit={handleSave} data-testid="pg-level2-form">
        <div class="bf-pgm-l2-head">
          <button type="button" class="bf-pgm-back" aria-label={t('返回')} data-testid="pg-back-btn" onclick={resetToList}>
            <UiIcon name="arrow-left" size={15} />
            <span>{t('返回')}</span>
          </button>
          <span class="bf-pgm-l2-title">{viewMode === 'create' ? t('新建分组') : t('编辑分组')}</span>
        </div>

        <label class="bf-pgm-field">
          <span class="bf-pgm-lbl">{t('分组名称')}</span>
          <input
            type="text"
            class="bf-pgm-input"
            maxlength="40"
            placeholder={t('输入分组名称…')}
            data-testid="pg-name-input"
            bind:value={draftName}
          />
        </label>

        <div class="bf-pgm-checklist" data-testid="pg-project-checklist">
          {#if projects.length === 0}
            <p class="bf-pgm-empty">{t('暂无项目')}</p>
          {:else}
            {#if inCurrentGroup.length > 0}
              <div class="bf-pgm-sec-grp" data-testid="pg-sec-current">
                <span class="bf-pgm-sec-lbl">{t('已在本组')} ({inCurrentGroup.length})</span>
                {#each inCurrentGroup as proj (proj.id)}
                  {@render projRow(proj, true)}
                {/each}
              </div>
            {/if}
            {#if ungroupedProjs.length > 0}
              <div class="bf-pgm-sec-grp" data-testid="pg-sec-ungrouped">
                <span class="bf-pgm-sec-lbl">{t('未分组')} ({ungroupedProjs.length})</span>
                {#each ungroupedProjs as proj (proj.id)}
                  {@render projRow(proj, false)}
                {/each}
              </div>
            {/if}
            {#if inOtherGroupProjs.length > 0}
              <div class="bf-pgm-sec-grp" data-testid="pg-sec-other">
                <span class="bf-pgm-sec-lbl">{t('已在其他组')} ({inOtherGroupProjs.length})</span>
                {#each inOtherGroupProjs as proj (proj.id)}
                  {@render projRow(proj, false, otherGroupByProjId.get(proj.id))}
                {/each}
              </div>
            {/if}
          {/if}
        </div>

        <div class="bf-pgm-l2-foot">
          {#if viewMode === 'edit' && editingGroup}
            <button
              type="button"
              class="bf-pgm-danger"
              title={t('删除分组仅解散折叠栏，不会删除任何项目。')}
              data-testid="pg-delete-btn"
              onclick={handleDelete}
            >
              <UiIcon name="trash" size={14} />
              <span>{t('删除分组')}</span>
            </button>
          {:else}
            <span></span>
          {/if}
          <button type="submit" class="bf-pgm-pri" disabled={!draftName.trim()} data-testid="pg-save-btn">
            {t('保存')}
          </button>
        </div>
      </form>
    {/if}
  </div>
</ModalShell>

<style>
  .bf-pgm-wrap { display: flex; flex-direction: column; gap: 12px; padding: 14px 16px 16px; }
  .bf-pgm-new-btn { display: inline-flex; align-items: center; justify-content: center; gap: 6px; width: 100%; min-height: 38px; border-radius: var(--radius-md); border: none; background: var(--color-accent); color: var(--color-text-inverse); font-size: 13.5px; font-weight: 600; cursor: pointer; }
  .bf-pgm-list { display: flex; flex-direction: column; gap: 6px; max-height: 320px; overflow-y: auto; }
  .bf-pgm-grp-row { display: flex; align-items: center; gap: 8px; width: 100%; min-height: 44px; padding: 8px 12px; border-radius: var(--radius-md); border: 1px solid var(--color-border-subtle); background: var(--color-surface-card); color: var(--color-text-primary); font-size: 13.5px; text-align: left; cursor: pointer; }
  .bf-pgm-grp-row:hover { border-color: var(--color-border-strong); background: var(--color-surface-elevated); }
  .bf-pgm-grp-name { flex: 1 1 auto; min-width: 0; font-weight: 600; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .bf-pgm-grp-cnt { flex-shrink: 0; font-size: 12px; color: var(--color-text-muted); padding: 2px 8px; border-radius: 999px; background: var(--color-surface-elevated); }
  .bf-pgm-grp-chev { display: inline-flex; color: var(--color-text-muted); flex-shrink: 0; }
  .bf-pgm-l2 { display: flex; flex-direction: column; gap: 12px; }
  .bf-pgm-l2-head { display: flex; align-items: center; gap: 8px; }
  .bf-pgm-back { display: inline-flex; align-items: center; gap: 4px; padding: 4px 8px 4px 4px; border-radius: var(--radius-sm); border: 1px solid var(--color-border-subtle); background: var(--color-surface-elevated); color: var(--color-text-primary); font-size: 12.5px; font-weight: 600; cursor: pointer; }
  .bf-pgm-l2-title { font-size: 13.5px; font-weight: 600; color: var(--color-text-secondary); }
  .bf-pgm-field { display: flex; flex-direction: column; gap: 5px; }
  .bf-pgm-lbl { font-size: 12px; font-weight: 600; color: var(--color-text-secondary); }
  .bf-pgm-input { width: 100%; box-sizing: border-box; padding: 8px 10px; border-radius: var(--radius-sm); border: 1px solid var(--color-border-strong); background: var(--color-surface-elevated); color: var(--color-text-primary); font-size: 13.5px; }
  .bf-pgm-checklist { display: flex; flex-direction: column; gap: 10px; max-height: 260px; overflow-y: auto; padding-right: 2px; }
  .bf-pgm-sec-grp { display: flex; flex-direction: column; gap: 4px; }
  .bf-pgm-sec-lbl { font-size: 11.5px; font-weight: 600; color: var(--color-text-muted); padding: 2px 4px; }
  .bf-pgm-proj-row { display: flex; align-items: center; gap: 10px; width: 100%; min-height: 40px; padding: 6px 10px; border-radius: var(--radius-sm); border: 1px solid transparent; background: transparent; color: var(--color-text-primary); font-size: 13px; text-align: left; cursor: pointer; }
  .bf-pgm-proj-row:hover { background: var(--color-surface-elevated); }
  .bf-pgm-proj-row.is-checked { border-color: color-mix(in srgb, var(--color-accent) 28%, transparent); background: color-mix(in srgb, var(--color-accent) 8%, transparent); }
  .bf-pgm-proj-name { flex: 1 1 auto; min-width: 0; font-weight: 500; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .bf-pgm-other-pill { flex-shrink: 0; max-width: 96px; padding: 2px 7px; border-radius: 999px; background: var(--color-surface-elevated); border: 1px solid var(--color-border-subtle); color: var(--color-text-muted); font-size: 11px; opacity: 0.85; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .bf-pgm-check { display: inline-flex; align-items: center; justify-content: center; width: 20px; height: 20px; border-radius: 999px; border: 1.5px solid var(--color-border-strong); flex-shrink: 0; color: var(--color-text-inverse); }
  .bf-pgm-check.is-checked { border-color: var(--color-accent); background: var(--color-accent); }
  .bf-pgm-empty { margin: 0; font-size: 12.5px; color: var(--color-text-muted); text-align: center; padding: 14px 0; }
  .bf-pgm-foot { display: flex; justify-content: flex-end; }
  .bf-pgm-l2-foot { display: flex; align-items: center; justify-content: space-between; gap: 8px; padding-top: 4px; border-top: 1px solid var(--color-border-subtle); }
  .bf-pgm-pri, .bf-pgm-sec, .bf-pgm-danger { display: inline-flex; align-items: center; justify-content: center; gap: 5px; min-height: 34px; padding: 0 14px; border-radius: var(--radius-sm); font-size: 13px; font-weight: 600; cursor: pointer; }
  .bf-pgm-pri { border: none; background: var(--color-accent); color: var(--color-text-inverse); }
  .bf-pgm-pri:disabled { opacity: 0.5; cursor: not-allowed; }
  .bf-pgm-sec { border: 1px solid var(--color-border-strong); background: var(--color-surface-elevated); color: var(--color-text-primary); }
  .bf-pgm-danger { border: 1px solid color-mix(in srgb, var(--color-danger) 30%, transparent); background: transparent; color: var(--color-danger); }
</style>

<script module lang="ts">
  let nextSwitcherSeq = 0;
</script>

<script lang="ts">
  import './project-switcher.css';
  import { untrack } from 'svelte';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { overlayGate } from '../../stores/overlay_gate.svelte';
  import { workspaceStore, type ProjectItem } from '../../stores/workspace.svelte';
  import ContextMenu from '../common/ContextMenu.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { attachPopoverDismiss } from '../common/popover-dismiss';
  import ProjectDeleteConfirmModal from './ProjectDeleteConfirmModal.svelte';
  import { buildProjectCtxItems } from './project-switcher-menu';

  interface Props {
    activeProjId: number | null;
    isAllProjects?: boolean;
    onSelectProject: (projId: number) => void;
    onSelectAllProjects?: () => void;
    onCreateProject?: () => void;
    onEditProject?: (proj: ProjectItem) => void;
    onCopyProject?: (proj: ProjectItem, mode: 'copy_team' | 'deep_copy') => void;
    onShareStructure?: (proj: ProjectItem) => void;
    onImportStructure?: () => void;
    onError?: (msg: string) => void;
  }

  let {
    activeProjId,
    isAllProjects,
    onSelectProject,
    onSelectAllProjects,
    onCreateProject,
    onEditProject,
    onCopyProject,
    onShareStructure,
    onImportStructure,
    onError,
  }: Props = $props();

  let open = $state(false);
  let showArchived = $state(false);
  let allProjectsSelected = $state(false);
  let actionError = $state<string | null>(null);
  let pendingDeleteProj = $state<ProjectItem | null>(null);
  let deletingProj = $state(false);
  let wrapEl: HTMLDivElement | undefined = $state();
  let ctxMenu = $state<{ open: boolean; x: number; y: number; proj: ProjectItem | null }>({
    open: false,
    x: 0,
    y: 0,
    proj: null,
  });

  const allProjects = $derived(workspaceStore.projects);
  const activeProjects = $derived(allProjects.filter((p) => !p.archived));
  const archivedProjects = $derived(allProjects.filter((p) => p.archived));
  const currentProject = $derived(
    (activeProjId !== null && activeProjId > 0 ? workspaceStore.getProject(activeProjId) : undefined) ??
      activeProjects[0] ??
      null,
  );
  const effectiveAll = $derived(isAllProjects !== undefined ? isAllProjects : allProjectsSelected);
  const triggerLabel = $derived(effectiveAll ? t('全部项目') : (currentProject?.name ?? t('项目')));

  $effect(() => {
    if (!open) return;
    const token = `popover:project-switcher:${++nextSwitcherSeq}`;
    untrack(() => void overlayGate.acquire(token));
    const detach = attachPopoverDismiss({
      id: 'project-switcher',
      getInsideElements: () => [wrapEl],
      onClose: () => (open = false),
      shouldIgnore: () => ctxMenu.open,
    });
    return () => {
      detach();
      untrack(() => void overlayGate.release(token));
    };
  });

  function handleSelectProj(id: number): void {
    allProjectsSelected = false;
    open = false;
    onSelectProject(id);
  }

  function handleSelectAll(): void {
    allProjectsSelected = true;
    open = false;
    if (onSelectAllProjects) {
      onSelectAllProjects();
      return;
    }
    const first = activeProjects[0];
    if (first) onSelectProject(first.id);
  }

  function reportActionError(err: unknown, fallback: string): void {
    const msg = err instanceof Error ? err.message : fallback;
    actionError = msg;
    onError?.(msg);
  }

  async function archiveProj(proj: ProjectItem): Promise<void> {
    actionError = null;
    try {
      await workspaceStore.archiveProject(proj.id, true);
    } catch (err) {
      reportActionError(err, `归档项目「${proj.name}」失败`);
    }
  }

  async function restoreProj(proj: ProjectItem): Promise<void> {
    actionError = null;
    try {
      await workspaceStore.archiveProject(proj.id, false);
    } catch (err) {
      reportActionError(err, `恢复项目「${proj.name}」失败`);
    }
  }

  async function deleteProj(proj: ProjectItem): Promise<void> {
    if (deletingProj) return;
    deletingProj = true;
    actionError = null;
    const wasActive = activeProjId === proj.id;
    try {
      await workspaceStore.deleteProject(proj.id);
    } catch (err) {
      reportActionError(err, `删除项目「${proj.name}」失败`);
      deletingProj = false;
      pendingDeleteProj = null;
      return;
    }
    deletingProj = false;
    pendingDeleteProj = null;
    const nextProj = workspaceStore.projects.find((p) => !p.archived) ?? workspaceStore.projects[0] ?? null;
    if (wasActive || (activeProjId !== null && !workspaceStore.getProject(activeProjId))) {
      allProjectsSelected = nextProj === null;
      if (nextProj) onSelectProject(nextProj.id);
      else onSelectAllProjects?.();
    }
    void workspaceStore.loadSnapshot().catch(() => undefined);
  }

  function requestDeleteProj(proj: ProjectItem): void {
    open = false;
    pendingDeleteProj = proj;
  }

  function openProjCtx(ev: MouseEvent, proj: ProjectItem): void {
    ev.preventDefault();
    ev.stopPropagation();
    ctxMenu = { open: true, x: ev.clientX, y: ev.clientY, proj };
  }

  const ctxItems = $derived(
    buildProjectCtxItems(ctxMenu.proj, {
      closePopover: () => (open = false),
      onEditProject,
      onCopyProject,
      onShareStructure,
      onImportStructure,
      onArchive: (p) => void archiveProj(p),
      onRestore: (p) => void restoreProj(p),
      onDelete: requestDeleteProj,
    }),
  );
</script>

<div class="bf-ps-wrap" bind:this={wrapEl}>
  <button
    type="button"
    class="bf-ps-trigger"
    class:is-open={open}
    aria-label={t('切换项目')}
    aria-expanded={open}
    data-testid="sidebar-project-select"
    onclick={() => (open = !open)}
  >
    <span class="bf-ps-label">{triggerLabel}</span>
    <span class="bf-ps-caret" aria-hidden="true">▾</span>
  </button>

  {#if open}
    <div class="bf-ps-pop" role="menu" aria-label={t('切换项目')} data-testid="project-switcher-popover">
      <div class="bf-ps-head">
        {isEn()
          ? `Switch Project · ${activeProjects.length} active · ${archivedProjects.length} archived`
          : `切换项目 · ${activeProjects.length} 个项目 · ${archivedProjects.length} 个已归档`}
      </div>
      {#if actionError}
        <div class="bf-ps-err" role="alert" data-testid="project-switcher-error">
          {actionError}
        </div>
      {/if}
      <div class="bf-ps-list">
        <button
          type="button"
          class="bf-ps-row"
          class:is-active={effectiveAll || !activeProjId}
          onclick={handleSelectAll}
        >
          <span class="bf-ps-name">{t('全部项目')}</span>
          {#if effectiveAll || !activeProjId}
            <span class="bf-ps-check"><UiIcon name="check" size={12} /></span>
          {/if}
        </button>

        {#each activeProjects as proj (proj.id)}
          <button
            type="button"
            class="bf-ps-row"
            class:is-active={!effectiveAll && activeProjId === proj.id}
            data-testid="project-switcher-item-{proj.id}"
            onclick={() => handleSelectProj(proj.id)}
            oncontextmenu={(ev) => openProjCtx(ev, proj)}
          >
            <span class="bf-ps-name">{proj.name}</span>
            {#if !effectiveAll && activeProjId === proj.id}
              <span class="bf-ps-check"><UiIcon name="check" size={12} /></span>
            {/if}
          </button>
        {/each}

        {#if archivedProjects.length > 0}
          <button
            type="button"
            class="bf-ps-arch-toggle"
            onclick={() => (showArchived = !showArchived)}
          >
            <span>{t('已归档项目')} ({archivedProjects.length})</span>
            <span>{showArchived ? '▾' : '▸'}</span>
          </button>
          {#if showArchived}
            {#each archivedProjects as proj (proj.id)}
              <div
                class="bf-ps-arch-row"
                role="group"
                oncontextmenu={(ev) => openProjCtx(ev, proj)}
              >
                <span class="bf-ps-name">{proj.name}</span>
                <button type="button" class="bf-ps-restore" onclick={() => void restoreProj(proj)}>
                  {t('恢复')}
                </button>
              </div>
            {/each}
          {/if}
        {/if}
      </div>

      <div class="bf-ps-foot">
        <button
          type="button"
          class="bf-ps-add"
          onclick={() => {
            open = false;
            onCreateProject?.();
          }}
        >
          + {t('新增项目')}
        </button>
      </div>
    </div>
  {/if}
</div>

<ContextMenu
  open={ctxMenu.open}
  x={ctxMenu.x}
  y={ctxMenu.y}
  header={ctxMenu.proj?.name}
  items={ctxItems}
  overlayId="project-switcher-ctx"
  onClose={() => (ctxMenu = { ...ctxMenu, open: false })}
/>

<ProjectDeleteConfirmModal
  project={pendingDeleteProj}
  busy={deletingProj}
  onCancel={() => {
    if (!deletingProj) pendingDeleteProj = null;
  }}
  onConfirm={(proj) => void deleteProj(proj)}
/>

<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import { sidebarTreeStore } from '../../../bindings/sidebar_tree.svelte';
  import type { ProjectItem } from '../../../bindings/workspace.svelte';
  import { UiIcon } from '../../../components/common';

  interface Props {
    archivedProjects: readonly ProjectItem[];
    onOpenProjectMenu: (ev: MouseEvent, proj: ProjectItem) => void;
    onRestoreProject?: (proj: ProjectItem) => void;
  }

  let { archivedProjects, onOpenProjectMenu, onRestoreProject }: Props = $props();
</script>

{#if archivedProjects.length > 0}
  <div class="bf-tree-arch-sec" data-testid="sidebar-archived-projects">
    <button
      type="button"
      class="bf-hidden-toggle"
      aria-expanded={sidebarTreeStore.archivedOpen}
      onclick={() => sidebarTreeStore.setArchivedOpen(!sidebarTreeStore.archivedOpen)}
    >
      <span>{t('已归档项目')} ({archivedProjects.length})</span>
      <UiIcon name={sidebarTreeStore.archivedOpen ? 'chevron-down' : 'chevron-right'} size={12} />
    </button>
    {#if sidebarTreeStore.archivedOpen}
      {#each archivedProjects as archProj (archProj.id)}
        <div class="bf-hidden-row" role="group" oncontextmenu={(ev) => onOpenProjectMenu(ev, archProj)}>
          <span class="bf-bot-name">{archProj.name}</span>
          {#if onRestoreProject}
            <button type="button" class="bf-unhide-btn" onclick={() => onRestoreProject(archProj)}>
              {t('恢复')}
            </button>
          {/if}
        </div>
      {/each}
    {/if}
  </div>
{/if}

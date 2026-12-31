<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import type { ProjectItem } from '../../../bindings/workspace.svelte';
  import { UiIcon } from '../../../components/common';
  import type { SidebarDragRowBindings } from './sidebar_tree_drag';

  interface Props {
    proj: ProjectItem;
    projOpen: boolean;
    busyCount: number;
    totalBotCount: number;
    isCurrent: boolean;
    actionsOpen?: boolean;
    isDragging: boolean;
    isDropInto: boolean;
    dragAttrs: SidebarDragRowBindings;
    onToggleProject: (projId: number) => void;
    onToggleActions?: (projId: number) => void;
    onOpenProjectMenu: (ev: MouseEvent, proj: ProjectItem) => void;
    onOpenProjectQuickAdd: (ev: MouseEvent, proj: ProjectItem) => void;
  }

  let {
    proj,
    projOpen,
    busyCount,
    totalBotCount,
    isCurrent,
    actionsOpen = false,
    isDragging,
    isDropInto,
    dragAttrs,
    onToggleProject,
    onToggleActions,
    onOpenProjectMenu,
    onOpenProjectQuickAdd,
  }: Props = $props();

  let lpTimer: ReturnType<typeof setTimeout> | null = null;
  let lpOrigin: { x: number; y: number } | null = null;
  let suppressClick = false;

  function clearLongPress(): void {
    if (lpTimer) clearTimeout(lpTimer);
    lpTimer = null;
    lpOrigin = null;
  }

  $effect(() => () => clearLongPress());

  function onRowPointerDown(ev: PointerEvent): void {
    if (!onToggleActions || (ev.pointerType !== 'touch' && ev.pointerType !== 'pen')) return;
    clearLongPress();
    lpOrigin = { x: ev.clientX, y: ev.clientY };
    lpTimer = setTimeout(() => {
      lpTimer = null;
      suppressClick = true;
      onToggleActions(proj.id);
    }, 420);
  }

  function onRowPointerMove(ev: PointerEvent): void {
    if (!lpOrigin || !lpTimer) return;
    if (Math.hypot(ev.clientX - lpOrigin.x, ev.clientY - lpOrigin.y) > 8) clearLongPress();
  }

  function handleToggleClick(): void {
    if (suppressClick) {
      suppressClick = false;
      return;
    }
    onToggleProject(proj.id);
  }
</script>

<div
  class="bf-tree-proj-row"
  class:is-current={isCurrent}
  class:is-actions-open={actionsOpen}
  class:is-dragging={isDragging}
  class:is-drop-into={isDropInto}
  role="group"
  {...dragAttrs}
  oncontextmenu={(ev) => onOpenProjectMenu(ev, proj)}
>
  <button
    type="button"
    class="bf-tree-proj-btn"
    aria-expanded={projOpen}
    title={proj.workspacePath || proj.name}
    data-testid="sidebar-proj-toggle-{proj.id}"
    onpointerdown={onRowPointerDown}
    onpointermove={onRowPointerMove}
    onpointerup={clearLongPress}
    onpointercancel={clearLongPress}
    onclick={handleToggleClick}
  >
    <span class="bf-tree-chev"><UiIcon name={projOpen ? 'chevron-down' : 'chevron-right'} size={13} /></span>
    <span class="bf-tree-proj-name">{proj.name}</span>
  </button>

  <div class="bf-tree-proj-meta">
    {#if busyCount > 0}
      <span class="bf-tree-busy-pill" data-testid="sidebar-proj-busy-{proj.id}">
        {t('{count} 忙', { count: busyCount })}
      </span>
    {:else if totalBotCount > 0}
      <span class="bf-tree-cnt" title={t('共 {count} 个成员', { count: totalBotCount })}>{totalBotCount}</span>
    {/if}
    <button
      type="button"
      class="bf-tree-act"
      title={t('新建 Bot 或群聊')}
      aria-label={t('新建 Bot 或群聊')}
      data-testid="sidebar-proj-add-{proj.id}"
      onclick={(ev) => onOpenProjectQuickAdd(ev, proj)}
    >
      <UiIcon name="plus" size={12} />
    </button>
    <button
      type="button"
      class="bf-tree-act"
      title={t('更多项目操作')}
      aria-label={t('更多项目操作')}
      data-testid="sidebar-proj-more-{proj.id}"
      onclick={(ev) => { ev.stopPropagation(); onOpenProjectMenu(ev, proj); }}
    >
      ⋯
    </button>
  </div>
</div>

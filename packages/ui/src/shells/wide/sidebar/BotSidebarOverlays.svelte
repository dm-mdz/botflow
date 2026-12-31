<script lang="ts">
  import type { ConversationItem } from '../../../bindings/chat.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { tasksStore } from '../../../bindings/tasks.svelte';
  import type { BotItem, ProjectItem } from '../../../bindings/workspace.svelte';
  import { ContextMenu } from '../../../components/common';
  import type { ContextMenuItem } from '../../../components/common';

  export type ProjectStructureMode = 'share' | 'import' | 'pause' | 'group_info';
  export type ProjectCopyMode = 'copy_team' | 'deep_copy';

  export interface SidebarCtxMenuState {
    open: boolean;
    x: number;
    y: number;
    header?: string;
    items: ContextMenuItem[];
  }

  export interface SidebarStructModalState {
    open: boolean;
    mode: ProjectStructureMode;
    project: ProjectItem | null;
    bot: BotItem | null;
    conv: ConversationItem | null;
  }

  export interface SidebarCopyModalState {
    open: boolean;
    mode: ProjectCopyMode;
    project: ProjectItem | null;
  }

  interface Props {
    ctxMenu: SidebarCtxMenuState;
    structModal: SidebarStructModalState;
    copyModal: SidebarCopyModalState;
    onCloseCtx: () => void;
    onCloseStruct: () => void;
    onCloseCopy: () => void;
    onSelectProject: (projId: number) => void;
  }

  let {
    ctxMenu,
    structModal,
    copyModal,
    onCloseCtx,
    onCloseStruct,
    onCloseCopy,
  }: Props = $props();

  $effect(() => {
    if (!structModal.open) return;
    if (structModal.mode === 'pause' && structModal.bot) {
      void tasksStore.pauseScope('bot', structModal.bot.id).catch(() => undefined);
    } else if (structModal.mode === 'group_info' && structModal.conv) {
      routerStore.openGroupModal('edit', structModal.conv.id);
    } else if (structModal.mode === 'share' || structModal.mode === 'import') {
      routerStore.openProjectStructureModal(
        structModal.mode,
        structModal.project?.id ?? (routerStore.projId || 1),
      );
    }
    onCloseStruct();
  });

  $effect(() => {
    if (!copyModal.open) return;
    if (copyModal.project) {
      routerStore.openProjectCopyModal(copyModal.project.id, copyModal.mode);
    }
    onCloseCopy();
  });
</script>

<ContextMenu {...ctxMenu} overlayId="sidebar-ctx" onClose={onCloseCtx} />

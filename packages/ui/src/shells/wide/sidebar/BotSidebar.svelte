<script lang="ts">
  import './bot_sidebar.css';
  import './bot_sidebar_items.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import { dedupePendingItems } from '../../../lib/pending_items';
  import { chatStore, type ConversationItem } from '../../../bindings/chat.svelte';
  import { prefsStore } from '../../../bindings/prefs.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { tasksStore } from '../../../bindings/tasks.svelte';
  import { todosStore } from '../../../bindings/todos.svelte';
  import { workspaceStore, type BotItem, type ProjectItem } from '../../../bindings/workspace.svelte';
  import type { ContextMenuItem } from '../../../components/common';
  import BotSidebarOverlays, {
    type ProjectStructureMode,
    type SidebarCopyModalState,
    type SidebarCtxMenuState,
    type SidebarStructModalState,
  } from './BotSidebarOverlays.svelte';
  import ProjectDeleteConfirmModal from './ProjectDeleteConfirmModal.svelte';
  import SessionSwitchModal from './SessionSwitchModal.svelte';
  import SidebarHeader from './SidebarHeader.svelte';
  import SidebarHiddenDrawer from './SidebarHiddenDrawer.svelte';
  import SidebarProjectTree from './SidebarProjectTree.svelte';
  import { buildProjectCtxItems } from './project_switcher_menu';
  import {
    archiveSidebarProject,
    forkSidebarBot,
    retireSidebarWorker,
    spawnSidebarWorker,
  } from './sidebar_actions';
  import {
    attachSidebarResize,
    buildBotMenuItems,
    buildGroupConvMenuItems,
    buildQuickAddMenuItems,
    markBotAndConvRead,
    resolveBotGroupName,
  } from './sidebar_menu_builder';

  interface Props {
    activeProjId?: number | null;
    activeConvId?: number | null;
    isAllProjects?: boolean;
    portraitMode?: boolean;
    onOpenDrawer?: () => void;
    onSelectProject?: (projId: number) => void;
    onSelectAllProjects?: () => void;
    onSelectBotConv?: (projId: number, bot: BotItem) => void;
    onSelectConv?: (projId: number, conv: ConversationItem) => void;
    onCreateProject?: () => void;
    onEditProject?: (proj: ProjectItem) => void;
    onCreateBot?: (projId: number | null) => void;
    onEditBot?: (bot: BotItem) => void;
    onCreateGroup?: (projId: number | null) => void;
    onToggleNotifications?: () => void;
  }

  let props: Props = $props();

  let searchQuery = $state('');
  let searchInputEl: HTMLInputElement | undefined = $state();
  let resizing = $state(false);
  let actionError = $state<string | null>(null);
  let pendingDeleteProj = $state<ProjectItem | null>(null);
  let deletingProj = $state(false);
  let pendingSwitchSessionBot = $state<BotItem | null>(null);
  let ctxMenu = $state<SidebarCtxMenuState>({ open: false, x: 0, y: 0, items: [] });
  let structModal = $state<SidebarStructModalState>({
    open: false,
    mode: 'share',
    project: null,
    bot: null,
    conv: null,
  });
  let copyModal = $state<SidebarCopyModalState>({ open: false, mode: 'copy_team', project: null });

  const resolvedProjId = $derived.by<number | null>(() => {
    const cand = props.activeProjId !== undefined ? props.activeProjId : routerStore.projId || null;
    if (cand && workspaceStore.getProject(cand)) return cand;
    return workspaceStore.projects.find((p) => !p.archived)?.id ?? workspaceStore.projects[0]?.id ?? null;
  });
  const resolvedConvId = $derived(
    props.activeConvId !== undefined ? props.activeConvId : routerStore.convId || null,
  );
  const activeProjects = $derived(workspaceStore.projects.filter((p) => !p.archived));
  const pendingNotifs = $derived(
    dedupePendingItems(todosStore.items, tasksStore.decisions).totalCount,
  );
  const allHiddenBots = $derived.by(() => {
    const activeIds = new Set(activeProjects.map((p) => p.id));
    return workspaceStore.bots.filter(
      (b) => b.hidden && !b.ephemeral && activeIds.has(b.projId),
    );
  });

  $effect(() => {
    return routerStore.registerSearchFocus(() => {
      if (routerStore.activePane !== 'chat') return;
      searchInputEl?.focus();
      searchInputEl?.select();
    });
  });

  function startResize(ev: PointerEvent): void {
    resizing = true;
    attachSidebarResize(
      ev,
      prefsStore.sidebarWidth,
      (w) => prefsStore.set('sidebarWidth', Math.min(480, Math.max(180, Math.round(w)))),
      () => (resizing = false),
    );
  }

  function openMenu(x: number, y: number, header: string, items: ContextMenuItem[]): void {
    ctxMenu = { open: true, x, y, header, items };
  }

  function projectGroupNames(projId: number): string[] {
    const bots = workspaceStore.botsByProject(projId, false);
    return Array.from(
      new Set([
        ...workspaceStore.groupsByProject(projId).map((g) => g.name),
        ...bots.map((b) => resolveBotGroupName(projId, b)),
      ]),
    ).filter(Boolean);
  }

  function handleSelectProject(projId: number): void {
    if (props.onSelectProject) {
      props.onSelectProject(projId);
      return;
    }
    routerStore.projId = projId;
    routerStore.homeScopeAll = false;
    routerStore.navigate('home');
  }

  function handleSelectBot(projId: number, bot: BotItem): void {
    markBotAndConvRead(projId, bot.id);
    if (props.onSelectBotConv) {
      props.onSelectBotConv(projId, bot);
      return;
    }
    const convId = chatStore.resolveDirectConvId(bot.id, projId, bot.dmConvId, bot.name);
    routerStore.projId = projId;
    routerStore.selectedBotId = bot.id;
    routerStore.convId = convId;
    routerStore.homeScopeAll = false;
    routerStore.navigate('chat');
    void chatStore.loadHistory(convId).catch(() => undefined);
  }

  function handleSelectConv(projId: number, conv: ConversationItem): void {
    if (props.onSelectConv) {
      props.onSelectConv(projId, conv);
      return;
    }
    routerStore.projId = projId;
    routerStore.convId = conv.id;
    routerStore.homeScopeAll = false;
    routerStore.navigate('chat');
    void chatStore.loadHistory(conv.id).catch(() => undefined);
  }

  function handleCreateProject(): void {
    if (props.onCreateProject) props.onCreateProject();
    else routerStore.projectModalMode = 'create';
  }

  function handleEditProject(proj: ProjectItem): void {
    if (props.onEditProject) props.onEditProject(proj);
    else {
      routerStore.projId = proj.id;
      routerStore.projectModalMode = 'edit';
    }
  }

  function handleCreateBot(pid: number | null): void {
    if (props.onCreateBot) props.onCreateBot(pid);
    else {
      if (pid) routerStore.projId = pid;
      routerStore.botModalMode = 'create';
      routerStore.botModalTargetId = null;
    }
  }

  function handleEditBot(bot: BotItem): void {
    if (props.onEditBot) props.onEditBot(bot);
    else {
      routerStore.projId = bot.projId;
      routerStore.botModalTargetId = bot.id;
      routerStore.botModalMode = 'edit';
    }
  }

  function handleCreateGroup(pid: number | null): void {
    if (props.onCreateGroup) props.onCreateGroup(pid);
    else {
      if (pid) routerStore.projId = pid;
      routerStore.openGroupModal('create');
    }
  }

  function openStruct(
    mode: ProjectStructureMode,
    patch: Partial<{ project: ProjectItem | null; bot: BotItem | null; conv: ConversationItem | null }>,
  ): void {
    const { project = null, bot = null, conv = null } = patch;
    structModal = { open: true, mode, project, bot, conv };
  }

  function openQuickAddMenu(ev: MouseEvent): void {
    ev.stopPropagation();
    const r = (ev.currentTarget as HTMLElement).getBoundingClientRect();
    const items: ContextMenuItem[] = [
      { id: 'quick-add-project', label: t('新建项目'), icon: 'folder-plus', onClick: handleCreateProject },
      { id: 'quick-add-div', divider: true },
      ...buildQuickAddMenuItems(resolvedProjId, handleCreateBot, handleCreateGroup),
      { id: 'quick-add-div-2', divider: true },
      { id: 'quick-import-struct', label: t('导入人员结构'), icon: 'download', onClick: () => openStruct('import', {}) },
    ];
    openMenu(r.left, r.bottom + 4, t('新建'), items);
  }

  function openProjectQuickAdd(ev: MouseEvent, proj: ProjectItem): void {
    ev.stopPropagation();
    const r = (ev.currentTarget as HTMLElement).getBoundingClientRect();
    openMenu(r.left, r.bottom + 4, proj.name, buildQuickAddMenuItems(proj.id, handleCreateBot, handleCreateGroup));
  }

  async function runAction(fn: () => Promise<string | null>): Promise<void> {
    actionError = null;
    actionError = await fn();
  }

  async function deleteProj(proj: ProjectItem): Promise<void> {
    if (deletingProj) return;
    deletingProj = true;
    actionError = null;
    const wasActive = resolvedProjId === proj.id;
    try {
      await workspaceStore.deleteProject(proj.id);
    } catch (err) {
      actionError = err instanceof Error ? err.message : t('删除项目失败');
      deletingProj = false;
      pendingDeleteProj = null;
      return;
    }
    deletingProj = false;
    pendingDeleteProj = null;
    const nextProj = workspaceStore.projects.find((p) => !p.archived) ?? workspaceStore.projects[0] ?? null;
    if (wasActive || (resolvedProjId !== null && !workspaceStore.getProject(resolvedProjId))) {
      if (nextProj) handleSelectProject(nextProj.id);
      else if (props.onSelectAllProjects) props.onSelectAllProjects();
    }
    void workspaceStore.loadSnapshot().catch(() => undefined);
  }

  function openProjectMenu(ev: MouseEvent, proj: ProjectItem): void {
    ev.preventDefault();
    ev.stopPropagation();
    const baseItems = buildProjectCtxItems(proj, {
      closePopover: () => undefined,
      onEditProject: handleEditProject,
      onCopyProject: (project, mode) => (copyModal = { open: true, mode, project }),
      onShareStructure: (p) => openStruct('share', { project: p }),
      onImportStructure: () => openStruct('import', {}),
      onArchive: (p) => void runAction(() => archiveSidebarProject(p, true)),
      onRestore: (p) => void runAction(() => archiveSidebarProject(p, false)),
      onDelete: (p) => (pendingDeleteProj = p),
    });
    const headItems: ContextMenuItem[] = proj.archived
      ? []
      : [
          {
            id: 'proj-open-overview',
            label: t('查看本项目进展'),
            icon: 'home',
            onClick: () => handleSelectProject(proj.id),
          },
          ...buildQuickAddMenuItems(proj.id, handleCreateBot, handleCreateGroup),
          { id: 'proj-div-head', divider: true },
        ];
    openMenu(ev.clientX, ev.clientY, proj.name, [...headItems, ...baseItems]);
  }

  function openBotMenu(
    ev: MouseEvent,
    projId: number,
    bot: BotItem,
    isPrimaryManager: boolean,
  ): void {
    ev.preventDefault();
    const items = buildBotMenuItems({
      projId,
      bot,
      isManager: isPrimaryManager,
      groupNames: projectGroupNames(projId),
      onCreateGroup: handleCreateGroup,
      onEditBot: handleEditBot,
      onForkBot: (target) => void runAction(() => forkSidebarBot(target)),
      onSpawnWorker: (target) => void runAction(() => spawnSidebarWorker(target)),
      onRetireWorker: (target) => void runAction(() => retireSidebarWorker(target)),
      onSwitchSession: (target) => (pendingSwitchSessionBot = target),
      onRequestPause: (target) => openStruct('pause', { bot: target }),
      onError: (msg) => (actionError = msg),
    });
    openMenu(ev.clientX, ev.clientY, bot.name, items);
  }

  function openGroupConvMenu(ev: MouseEvent, projId: number, conv: ConversationItem): void {
    ev.preventDefault();
    const items = buildGroupConvMenuItems(
      conv,
      projectGroupNames(projId),
      (target) => openStruct('group_info', { conv: target }),
      (msg) => (actionError = msg),
    );
    openMenu(ev.clientX, ev.clientY, conv.title, items);
  }
</script>

<aside
  class="bf-sidebar"
  class:is-portrait={props.portraitMode}
  aria-label={t('项目与 Bot 列表')}
  style:width={props.portraitMode ? undefined : `${prefsStore.sidebarWidth}px`}
  data-testid={props.portraitMode ? 'phone-bots-tab' : undefined}
>
  <SidebarHeader
    bind:searchQuery
    bind:searchInputEl
    {pendingNotifs}
    {actionError}
    activeProjectCount={activeProjects.length}
    onOpenDrawer={props.onOpenDrawer}
    onOpenQuickAdd={openQuickAddMenu}
    onToggleNotifications={() =>
      props.onToggleNotifications
        ? props.onToggleNotifications()
        : (routerStore.notificationsOpen = !routerStore.notificationsOpen)}
    onDismissError={() => (actionError = null)}
    onCreateProject={handleCreateProject}
  />

  <SidebarProjectTree
    activeProjId={resolvedProjId}
    activeConvId={resolvedConvId}
    {searchQuery}
    onSelectProject={handleSelectProject}
    onSelectBot={handleSelectBot}
    onSelectConv={handleSelectConv}
    onOpenProjectMenu={openProjectMenu}
    onOpenProjectQuickAdd={openProjectQuickAdd}
    onOpenBotMenu={openBotMenu}
    onOpenGroupConvMenu={openGroupConvMenu}
    onRestoreProject={(p) => void runAction(() => archiveSidebarProject(p, false))}
    onCreateProject={handleCreateProject}
  />

  <SidebarHiddenDrawer hiddenBots={allHiddenBots} />
  {#if !props.portraitMode}
    <button
      type="button"
      class="bf-side-resizer"
      class:is-dragging={resizing}
      aria-label={t('调整侧边栏宽度')}
      title={t('拖拽调整宽度（双击还原）')}
      data-testid="sidebar-resizer"
      onpointerdown={startResize}
      ondblclick={() => prefsStore.set('sidebarWidth', 240)}
    ></button>
  {/if}
</aside>

<BotSidebarOverlays
  {ctxMenu}
  {structModal}
  {copyModal}
  onCloseCtx={() => (ctxMenu = { ...ctxMenu, open: false })}
  onCloseStruct={() => (structModal = { ...structModal, open: false })}
  onCloseCopy={() => (copyModal = { ...copyModal, open: false })}
  onSelectProject={handleSelectProject}
/>

<ProjectDeleteConfirmModal
  project={pendingDeleteProj}
  busy={deletingProj}
  onCancel={() => {
    if (!deletingProj) pendingDeleteProj = null;
  }}
  onConfirm={(proj) => void deleteProj(proj)}
/>

<SessionSwitchModal
  bot={pendingSwitchSessionBot}
  onClose={() => (pendingSwitchSessionBot = null)}
/>

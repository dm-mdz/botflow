<script lang="ts">
  import { untrack } from 'svelte';
  import { runManualBotListRefresh } from '../../../app/app_lifecycle';
  import { t } from '../../../lib/i18n/index.svelte';
  import { chatStore, isHumanDirectConv, type ConversationItem } from '../../../bindings/chat.svelte';
  import { sidebarTreeStore } from '../../../bindings/sidebar_tree.svelte';
  import { workspaceStore, type BotItem, type ProjectItem } from '../../../bindings/workspace.svelte';
  import { PullRefreshIndicator } from '../../../components/common';
  import { attachTouchPullRefresh, type PullRefreshPhase } from '../../../components/common';
  import { UiIcon } from '../../../components/common';
  import SidebarArchivedProjects from './SidebarArchivedProjects.svelte';
  import SidebarBotRow from './SidebarBotRow.svelte';
  import SidebarCollabList from './SidebarCollabList.svelte';
  import SidebarProjectRowHeader from './SidebarProjectRowHeader.svelte';
  import {
    buildSidebarBlockDropBindings, buildSidebarDragRowBindings,
    buildSidebarLockedRowDropBindings, buildSidebarTailDropBindings, commitSidebarSubReparent,
    dropPosForItem, isSameDragItem, makeSidebarParentKey,
    type SidebarDragItem, type SidebarDragLevel, type SidebarDropIndicator,
  } from './sidebar_tree_drag';
  import { seedTreeExpandMaps } from './sidebar_tree_expand';
  import { buildProjectTreeNode, sortActiveSidebarProjects } from './sidebar_tree_model';

  interface Props {
    activeProjId: number | null;
    activeConvId: number | null;
    searchQuery: string;
    onSelectProject?: (projId: number) => void;
    onSelectBot: (projId: number, bot: BotItem) => void;
    onSelectConv: (projId: number, conv: ConversationItem) => void;
    onOpenProjectMenu: (ev: MouseEvent, proj: ProjectItem) => void;
    onOpenProjectQuickAdd: (ev: MouseEvent, proj: ProjectItem) => void;
    onOpenBotMenu: (ev: MouseEvent, projId: number, bot: BotItem, isPrimaryManager: boolean) => void;
    onOpenGroupConvMenu: (ev: MouseEvent, projId: number, conv: ConversationItem) => void;
    onRestoreProject?: (proj: ProjectItem) => void;
    onCreateProject?: () => void;
  }

  let {
    activeProjId, activeConvId, searchQuery, onSelectBot, onSelectConv,
    onOpenProjectMenu, onOpenProjectQuickAdd, onOpenBotMenu, onOpenGroupConvMenu,
    onRestoreProject, onCreateProject,
  }: Props = $props();

  const normalizedQuery = $derived(searchQuery.trim().toLowerCase());
  const dragEnabled = $derived(normalizedQuery.length === 0);
  const allProjects = $derived(workspaceStore.projects);
  const activeProjects = $derived(sortActiveSidebarProjects(allProjects));
  const archivedProjects = $derived(allProjects.filter((p) => p.archived));

  let draggingItem = $state<SidebarDragItem | null>(null);
  let dropIndicator = $state<SidebarDropIndicator | null>(null);
  let actionsOpenKey = $state<string | null>(null);
  let scrollEl = $state<HTMLDivElement | null>(null);
  let pullPhase = $state<PullRefreshPhase>('idle');
  let pullPx = $state(0);

  const isTouchLikeViewport = () => typeof window !== 'undefined' && Boolean(window.matchMedia?.('(hover: none), (pointer: coarse)').matches);
  const toggleRowActions = (key: string) => { actionsOpenKey = actionsOpenKey === key ? null : key; };
  function handleSelectBot(projId: number, bot: BotItem): void {
    actionsOpenKey = null;
    onSelectBot(projId, bot);
  }

  $effect(() => {
    const el = scrollEl;
    if (!el) return;
    return attachTouchPullRefresh(el, {
      onRefresh: () => runManualBotListRefresh(),
      onStateChange: (phase, px) => {
        pullPhase = phase;
        pullPx = px;
      },
    });
  });

  const treeNodes = $derived(
    activeProjects
      .map((proj) => buildProjectTreeNode(proj, normalizedQuery))
      .filter((node) => node.matchesSearch),
  );

  $effect(() => {
    if (!dragEnabled) {
      untrack(() => { draggingItem = null; });
      untrack(() => { dropIndicator = null; });
    }
  });

  function commitReorder(level: SidebarDragLevel, nextIds: number[]): void {
    const p = level === 'project' ? workspaceStore.reorderProjects(nextIds) : workspaceStore.reorderBots(nextIds);
    void p.catch(() => {});
  }

  const dragStateAccess = {
    getDragging: () => draggingItem,
    setDragging: (v: SidebarDragItem | null) => { draggingItem = v; },
    getIndicator: () => dropIndicator,
    setIndicator: (v: SidebarDropIndicator | null) => { dropIndicator = v; },
    onCommitOrder: commitReorder,
    onReparentSub: (subBotId: number, projId: number, targetLeadId: number | null) =>
      commitSidebarSubReparent(subBotId, projId, targetLeadId, (id) => sidebarTreeStore.setLeadExpanded(id, true)),
  };

  function dragBindings(level: SidebarDragLevel, id: number, parentKey: string, siblingIds: readonly number[], allowDrag = true) {
    return buildSidebarDragRowBindings({ enabled: dragEnabled && allowDrag, item: { level, id, parentKey }, siblingIds, ...dragStateAccess });
  }
  function blockDropBindings(level: 'project' | 'lead', id: number, parentKey: string, siblingIds: readonly number[], headerSelector: string) {
    return buildSidebarBlockDropBindings({ enabled: dragEnabled, level, id, parentKey, siblingIds, headerSelector, ...dragStateAccess });
  }
  function lockedDropBindings() { return buildSidebarLockedRowDropBindings(dragStateAccess); }
  function tailDropBindings(level: SidebarDragLevel, parentKey: string, siblingIds: readonly number[], ignoreSelector?: string) {
    return buildSidebarTailDropBindings({ enabled: dragEnabled, level, parentKey, siblingIds, ignoreSelector, ...dragStateAccess });
  }

  function isProjExpanded(projId: number): boolean {
    if (normalizedQuery) return true;
    if (projId in sidebarTreeStore.projExpandOverrides) return Boolean(sidebarTreeStore.projExpandOverrides[projId]);
    return !sidebarTreeStore.initialExpandSeeded && projId === activeProjId;
  }

  function isLeadExpanded(projId: number, leadId: number, isPrimary: boolean): boolean {
    if (normalizedQuery) return true;
    if (leadId in sidebarTreeStore.leadExpandOverrides) return Boolean(sidebarTreeStore.leadExpandOverrides[leadId]);
    return !sidebarTreeStore.initialExpandSeeded && projId === activeProjId && isPrimary;
  }

  function ensureProjectConvsLoaded(projId: number): void {
    if (projId <= 0 || sidebarTreeStore.loadedConvProjects.has(projId)) return;
    if (chatStore.conversationsByProject(projId, true).length > 0) {
      sidebarTreeStore.loadedConvProjects.add(projId);
      return;
    }
    sidebarTreeStore.loadedConvProjects.add(projId);
    void chatStore.loadConversations(projId).catch(() => {
      sidebarTreeStore.loadedConvProjects.delete(projId);
    });
  }

  function toggleProject(projId: number): void {
    const next = !isProjExpanded(projId);
    sidebarTreeStore.setProjExpanded(projId, next);
    if (isTouchLikeViewport()) actionsOpenKey = next ? `proj:${projId}` : null;
    if (next) ensureProjectConvsLoaded(projId);
  }

  function toggleLead(leadId: number, projId: number, isPrimary: boolean): void {
    const cur = isLeadExpanded(projId, leadId, isPrimary);
    sidebarTreeStore.setLeadExpanded(leadId, !cur);
    if (!cur) ensureProjectConvsLoaded(projId);
  }

  function isBotActive(bot: BotItem): boolean {
    if (!activeConvId) return false;
    if (bot.dmConvId && bot.dmConvId === activeConvId) return true;
    const conv = chatStore.getConversation(activeConvId);
    return Boolean(isHumanDirectConv(conv) && conv!.memberBotIds.includes(bot.id));
  }

  function hasUnread(bot: BotItem): boolean {
    if (isBotActive(bot)) return false;
    const dmConv = bot.dmConvId ? chatStore.getConversation(bot.dmConvId) : undefined;
    const conv = isHumanDirectConv(dmConv)
      ? dmConv
      : chatStore.conversationsByProject(bot.projId).find((c) => isHumanDirectConv(c) && c.memberBotIds.includes(bot.id));
    return (conv?.unreadCount ?? 0) > 0;
  }

  $effect(() => {
    const pid = activeProjId;
    const validProjIds = new Set(allProjects.map((p) => p.id));
    const validBotIds = new Set(workspaceStore.bots.map((b) => b.id));
    const seedInput = treeNodes.map((n) => ({
      projId: n.project.id,
      leads: n.leads.map((l) => ({ leadId: l.lead.id, isPrimary: l.isPrimary })),
    }));
    untrack(() => {
      if (validProjIds.size > 0) {
        sidebarTreeStore.pruneStaleIds(validProjIds, validBotIds.size > 0 ? validBotIds : undefined);
      }
      if (pid && pid > 0) ensureProjectConvsLoaded(pid);
      const seeded = seedTreeExpandMaps(
        seedInput, pid,
        sidebarTreeStore.projExpandOverrides, sidebarTreeStore.leadExpandOverrides,
        sidebarTreeStore.initialExpandSeeded, sidebarTreeStore.touchedProjects, sidebarTreeStore.touchedLeads,
      );
      sidebarTreeStore.applySeeded(seeded);
    });
  });
</script>

{#snippet subBotItem(projId: number, sub: BotItem, parentKey: string, siblingIds: readonly number[])}
  {@const subDropPos = dropPosForItem(dropIndicator, 'sub', sub.id, parentKey)}
  <div
    class="bf-bot-wrap bf-tree-sub-wrap"
    class:is-ephemeral-worker={Boolean(sub.ephemeral)} class:is-active={isBotActive(sub)}
    class:is-actions-open={actionsOpenKey === `bot:${sub.id}`}
    class:is-dragging={isSameDragItem(draggingItem, 'sub', sub.id, parentKey)}
    class:is-drop-before={subDropPos === 'before'} class:is-drop-after={subDropPos === 'after'}
    role="treeitem" tabindex={-1} aria-selected={isBotActive(sub)}
    {...dragBindings('sub', sub.id, parentKey, siblingIds, !sub.ephemeral)}
    oncontextmenu={(ev) => onOpenBotMenu(ev, projId, sub, false)}
  >
    <SidebarBotRow {projId} bot={sub} mode="sub" unread={hasUnread(sub)} onSelectBot={handleSelectBot} onToggleActions={(id) => toggleRowActions(`bot:${id}`)} {onOpenBotMenu} />
  </div>
{/snippet}

<div
  bind:this={scrollEl}
  class="bf-scroll bf-tree-scroll"
  role="tree"
  aria-label={t('项目树')}
  data-tree-guides="true"
  {...tailDropBindings('project', 'root', treeNodes.map((n) => n.project.id), '.bf-tree-arch-sec')}
>
  <PullRefreshIndicator phase={pullPhase} pullPx={pullPx} testId="sidebar-pull-refresh-indicator" />
  {#if treeNodes.length === 0}
    <div class="bf-tree-empty" data-testid="sidebar-tree-empty">
      {#if normalizedQuery}
        <span>{t('没有匹配的项目或 Bot')}</span>
      {:else}
        <span>{t('暂无项目')}</span>
        {#if onCreateProject}
          <button type="button" class="bf-tree-empty-btn" onclick={onCreateProject}>+ {t('新建项目')}</button>
        {/if}
      {/if}
    </div>
  {:else}
    {#each treeNodes as node (node.project.id)}
      {@const proj = node.project}
      {@const projOpen = isProjExpanded(proj.id)}
      {@const projDropPos = dropPosForItem(dropIndicator, 'project', proj.id, 'root')}
      {@const activeProjIds = treeNodes.map((n) => n.project.id)}
      <div
        class="bf-tree-proj" class:is-current={proj.id === activeProjId}
        class:is-drop-before={projDropPos === 'before'} class:is-drop-after={projDropPos === 'after'}
        role="treeitem" aria-selected={proj.id === activeProjId} aria-expanded={projOpen}
        data-testid="sidebar-tree-proj-{proj.id}"
        {...blockDropBindings('project', proj.id, 'root', activeProjIds, '.bf-tree-proj-row')}
      >
        <SidebarProjectRowHeader
          {proj} {projOpen} busyCount={node.busyCount} totalBotCount={node.totalBotCount}
          isCurrent={proj.id === activeProjId} actionsOpen={actionsOpenKey === `proj:${proj.id}`}
          isDragging={isSameDragItem(draggingItem, 'project', proj.id, 'root')} isDropInto={projDropPos === 'into'}
          dragAttrs={dragBindings('project', proj.id, 'root', activeProjIds)}
          onToggleProject={toggleProject} onToggleActions={(id) => toggleRowActions(`proj:${id}`)}
          {onOpenProjectMenu} {onOpenProjectQuickAdd}
        />

        {#if projOpen}
          {@const projLeadParentKey = makeSidebarParentKey('lead', proj.id)}
          {@const projLeadIds = node.leads.map((l) => l.lead.id)}
          {@const directParentKey = makeSidebarParentKey('sub', proj.id, 0)}
          {@const directSubIds = node.directBots.filter((b) => !b.ephemeral).map((b) => b.id)}
          <div class="bf-tree-branch bf-tree-l2" role="group" {...tailDropBindings('lead', projLeadParentKey, projLeadIds)}>
            {#if node.directorBot}
              {@const director = node.directorBot}
              <div
                class="bf-bot-wrap bf-tree-lead-wrap bf-tree-director-wrap"
                class:is-active={isBotActive(director)} class:is-actions-open={actionsOpenKey === `bot:${director.id}`}
                role="treeitem" tabindex={-1} aria-selected={isBotActive(director)}
                draggable={false} data-drag-locked="true" data-director-bot="true"
                data-testid="sidebar-director-row-{director.id}"
                {...lockedDropBindings()} oncontextmenu={(ev) => onOpenBotMenu(ev, proj.id, director, true)}
              >
                <SidebarBotRow projId={proj.id} bot={director} mode="lead" isDirector={true} unread={hasUnread(director)} onSelectBot={handleSelectBot} onToggleActions={(id) => toggleRowActions(`bot:${id}`)} {onOpenBotMenu} />
              </div>
            {/if}

            {#each node.leads as leadNode (leadNode.lead.id)}
              {@const lead = leadNode.lead}
              {@const hasChildren = leadNode.subBots.length > 0 || leadNode.collabConvs.length > 0}
              {@const leadOpen = hasChildren && isLeadExpanded(proj.id, lead.id, leadNode.isPrimary)}
              {@const leadDropPos = dropPosForItem(dropIndicator, 'lead', lead.id, projLeadParentKey)}
              <div
                class="bf-tree-lead-block" class:is-drop-before={leadDropPos === 'before'} class:is-drop-after={leadDropPos === 'after'}
                role="treeitem" aria-selected={isBotActive(lead)} aria-expanded={hasChildren ? leadOpen : undefined}
                {...blockDropBindings('lead', lead.id, projLeadParentKey, projLeadIds, '.bf-tree-lead-wrap')}
              >
                <div
                  class="bf-bot-wrap bf-tree-lead-wrap"
                  class:is-active={isBotActive(lead)} class:is-actions-open={actionsOpenKey === `bot:${lead.id}`}
                  class:is-dragging={isSameDragItem(draggingItem, 'lead', lead.id, projLeadParentKey)} class:is-drop-into={leadDropPos === 'into'}
                  role="group" {...dragBindings('lead', lead.id, projLeadParentKey, projLeadIds)}
                  oncontextmenu={(ev) => onOpenBotMenu(ev, proj.id, lead, false)}
                >
                  {#if hasChildren}
                    <button
                      type="button"
                      class="bf-tree-lead-chev"
                      aria-label={leadOpen ? t('收起下挂成员') : t('展开下挂成员')}
                      aria-expanded={leadOpen}
                      data-testid="sidebar-lead-toggle-{lead.id}"
                      onclick={(ev) => { ev.stopPropagation(); toggleLead(lead.id, proj.id, leadNode.isPrimary); }}
                    >
                      <UiIcon name={leadOpen ? 'chevron-down' : 'chevron-right'} size={12} />
                    </button>
                  {:else}
                    <span class="bf-tree-lead-spacer" aria-hidden="true"></span>
                  {/if}
                  <SidebarBotRow projId={proj.id} bot={lead} mode="lead" isDirector={false} unread={hasUnread(lead)} busySubCount={leadNode.busySubCount} onSelectBot={handleSelectBot} onToggleActions={(id) => toggleRowActions(`bot:${id}`)} {onOpenBotMenu} />
                  {#if leadNode.subBots.length > 0}
                    <span class="bf-tree-lead-cnt" data-testid="sidebar-lead-count-{lead.id}">{leadNode.subBots.length}</span>
                  {/if}
                </div>

                {#if leadOpen}
                  {@const leadSubParentKey = makeSidebarParentKey('sub', proj.id, lead.id)}
                  {@const leadSubIds = leadNode.subBots.filter((b) => !b.ephemeral).map((b) => b.id)}
                  <div class="bf-tree-branch bf-tree-l3" role="group" {...tailDropBindings('sub', leadSubParentKey, leadSubIds)}>
                    {#each leadNode.subBots as sub (sub.id)}
                      {@render subBotItem(proj.id, sub, leadSubParentKey, leadSubIds)}
                    {/each}
                    {#if leadNode.collabConvs.length > 0}
                      <SidebarCollabList projId={proj.id} convs={leadNode.collabConvs} {activeConvId} {onSelectConv} {onOpenGroupConvMenu} />
                    {/if}
                  </div>
                {/if}
              </div>
            {/each}

            {#if node.directBots.length > 0}
              <div
                class="bf-tree-branch bf-tree-direct-list"
                class:is-drop-into={dropPosForItem(dropIndicator, 'sub', 0, directParentKey) === 'into'}
                role="group"
                {...tailDropBindings('sub', directParentKey, directSubIds)}
              >
                {#each node.directBots as sub (sub.id)}
                  {@render subBotItem(proj.id, sub, directParentKey, directSubIds)}
                {/each}
              </div>
            {/if}

            {#if !node.directorBot && node.leads.length === 0 && node.directBots.length === 0 && node.orphanCollabConvs.length === 0}
              <div class="bf-tree-no-bots">{t('暂无成员')}</div>
            {/if}

            {#if node.orphanCollabConvs.length > 0}
              <SidebarCollabList projId={proj.id} convs={node.orphanCollabConvs} {activeConvId} {onSelectConv} {onOpenGroupConvMenu} />
            {/if}
          </div>
        {/if}
      </div>
    {/each}
  {/if}

  <SidebarArchivedProjects {archivedProjects} {onOpenProjectMenu} {onRestoreProject} />
</div>

<style>
  .bf-tree-l2,
  .bf-tree-l3,
  .bf-tree-direct-list { border-left: 1px solid var(--color-border-subtle); }
  .bf-bot-wrap.is-active { background: var(--color-surface-hover); box-shadow: inset 0 0 0 1px var(--color-border-subtle); border-radius: 8px; }
  .bf-tree-lead-cnt { margin-left: auto; padding: 0 6px; font-size: 0.72rem; font-variant-numeric: tabular-nums; color: var(--color-text-muted); flex-shrink: 0; }
  .bf-tree-sub-wrap.is-ephemeral-worker { margin-left: 14px; padding-left: 6px; border-left: 1px solid var(--color-border-subtle); }
</style>

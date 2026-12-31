<script lang="ts">
  import './home_project_card.css';
  import { resolveBotStatusDisplay } from '../../../lib/bot_status';
  import { t } from '../../../lib/i18n/index.svelte';
  import {
    resolveContainerTailDrop,
    resolveEffectiveDrop,
    resolveElementDropRect,
    resolveRawPointerPosition,
    type ListDropPosition,
  } from '../../../lib/list_dnd_helpers';
  import { routerStore } from '../../../bindings/router.svelte';
  import { tasksStore } from '../../../bindings/tasks.svelte';
  import { workspaceStore, type BotItem, type ProjectItem } from '../../../bindings/workspace.svelte';
  import { SegmentedBar, type StageSegmentItem } from '../../../components/common';
  import { UiIcon } from '../../../components/common';
  import HomeBotStrip from './HomeBotStrip.svelte';
  import HomeTaskBoard from './HomeTaskBoard.svelte';
  import HomeTaskUtilizationBadge from './HomeTaskUtilizationBadge.svelte';
  import ProjectStageEditor from './ProjectStageEditor.svelte';
  import {
    HOME_MODULE_LABELS,
    canAcceptHomeModuleDrop,
    clearHomeModuleDrag,
    loadHomeModuleOrder,
    readHomeModuleDrag,
    reorderHomeModules,
    saveHomeModuleOrder,
    shiftHomeModule,
    startHomeModuleDrag,
    type HomeModuleId,
  } from './home_module_order';
  import {
    persistProjectStages,
    resolveProjectStages,
    summarizeStages,
    type ProjectStageRow,
  } from './project_stages';

  interface Props {
    proj: ProjectItem;
    onOpenProject: (projId: number) => void;
    onOpenBotConv: (projId: number, bot: BotItem) => void;
    onEditProject?: () => void;
    onCreateBot?: () => void;
  }

  let { proj, onOpenProject, onOpenBotConv, onCreateBot }: Props = $props();

  let stageEditorOpen = $state(false);
  let moduleOrder = $derived(loadHomeModuleOrder(proj.id));
  let draggingMod = $state<HomeModuleId | null>(null);
  let dropIndicator = $state<{ targetId: HomeModuleId; position: ListDropPosition } | null>(null);

  const liveProj = $derived(workspaceStore.getProject(proj.id) ?? proj);
  const stageRows = $derived(resolveProjectStages(liveProj));

  const projBots = $derived(workspaceStore.botsByProject(proj.id));
  const hasWorkingBots = $derived(
    projBots.some((b) => {
      const st = resolveBotStatusDisplay(b).status;
      return st === 'busy' || st === 'thinking' || st === 'error';
    }),
  );
  const visibleModules = $derived(
    moduleOrder.filter((id) => id !== 'active-bots' || hasWorkingBots),
  );
  const projTasks = $derived(tasksStore.tasks.filter((tk) => tk.projId === proj.id));
  const projSummary = $derived(tasksStore.getProjectSummary(proj.id));
  const stageSummary = $derived(summarizeStages(stageRows, liveProj.stage));

  const stageOverallPct = $derived.by(() => {
    const tot = stageRows.reduce((s, r) => s + Math.max(0, r.total), 0);
    const done = stageRows.reduce((s, r) => s + Math.min(r.done, r.total), 0);
    if (tot > 0) return Math.round((done / tot) * 100);
    if (projSummary && projSummary.totalCount > 0) {
      return Math.round((projSummary.doneTotalCount / projSummary.totalCount) * 100);
    }
    if (projTasks.length === 0) return 0;
    const doneTasks = projTasks.filter((tk) => tk.status === 'DONE').length;
    return Math.round((doneTasks / projTasks.length) * 100);
  });

  const stageSegments = $derived.by<StageSegmentItem[]>(() => {
    const hasBlocked = projTasks.some((tk) => tk.status === 'BLOCKED');
    let foundActive = false;
    return stageRows.map((st) => {
      const pct = st.total > 0 ? Math.min(100, Math.round((st.done / st.total) * 100)) : 0;
      const isDone = st.total > 0 && st.done >= st.total;
      const isCurrent = !isDone && !foundActive;
      if (isCurrent) foundActive = true;
      return {
        id: st.id,
        label: st.name,
        detail: `${st.done}/${st.total}`,
        fillPct: isDone ? 100 : isCurrent && pct === 0 && hasBlocked ? 100 : pct,
        tone: isDone ? 'ok' : isCurrent && hasBlocked ? 'danger' : pct > 0 || isCurrent ? 'accent' : 'muted',
        active: isCurrent,
      };
    });
  });

  const counts = $derived.by(() => {
    if (projSummary) {
      const cbs = projSummary.countsByStatus;
      if (Object.keys(cbs).length > 0) {
        const pending = cbs.todo ?? ((cbs.TODO ?? 0) + (cbs.OPEN ?? 0));
        const running = cbs.doing ?? ((cbs.DOING ?? 0) + (cbs.IN_PROGRESS ?? 0) + (cbs.RUNNING ?? 0));
        const review = (cbs.review ?? ((cbs.REVIEW ?? 0) + (cbs.SUBMITTED ?? 0))) +
          (cbs.blocked ?? ((cbs.BLOCKED ?? 0) + (cbs.PAUSED ?? 0)));
        return { pending, running, review, done: projSummary.doneTotalCount };
      }
    }
    let pending = 0;
    let running = 0;
    let review = 0;
    let done = 0;
    for (const tk of projTasks) {
      if (tk.status === 'OPEN') pending += 1;
      else if (tk.status === 'IN_PROGRESS') running += 1;
      else if (tk.status === 'REVIEW' || tk.status === 'BLOCKED') review += 1;
      else if (tk.status === 'DONE') done += 1;
    }
    return { pending, running, review, done: projSummary ? projSummary.doneTotalCount : done };
  });

  function handleSaveStages(nextRows: ProjectStageRow[]): void {
    const clean = nextRows.filter((r) => r.name.trim().length > 0);
    void persistProjectStages(proj.id, clean);
    stageEditorOpen = false;
  }

  function beginModuleDrag(ev: DragEvent, modId: HomeModuleId): void {
    ev.stopPropagation();
    draggingMod = modId;
    dropIndicator = null;
    startHomeModuleDrag({ projId: proj.id, moduleId: modId }, ev.dataTransfer);
  }

  function handleModuleDragOver(ev: DragEvent, targetModId: HomeModuleId): void {
    const drag = readHomeModuleDrag(ev.dataTransfer);
    if (!drag) return;
    ev.stopPropagation();
    if (!canAcceptHomeModuleDrop(proj.id, targetModId, drag)) {
      if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      dropIndicator = null;
      return;
    }
    const rawPosition = resolveRawPointerPosition(ev, resolveElementDropRect(ev.currentTarget), 'vertical');
    const resolved = resolveEffectiveDrop({
      ids: visibleModules,
      draggedId: drag.moduleId,
      targetId: targetModId,
      rawPosition,
    });
    if (!resolved) {
      if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      dropIndicator = null;
      return;
    }
    ev.preventDefault();
    if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'move';
    dropIndicator = { targetId: resolved.targetId, position: resolved.position };
  }

  function handleModuleDragLeave(ev: DragEvent, targetModId: HomeModuleId): void {
    if (
      ev.currentTarget instanceof Node &&
      ev.relatedTarget instanceof Node &&
      ev.currentTarget.contains(ev.relatedTarget)
    ) {
      return;
    }
    if (dropIndicator?.targetId === targetModId) dropIndicator = null;
  }

  function handleModuleDrop(ev: DragEvent, targetModId: HomeModuleId): void {
    const drag = readHomeModuleDrag(ev.dataTransfer);
    if (!drag) return;
    ev.stopPropagation();
    const rawPosition =
      dropIndicator?.targetId === targetModId
        ? dropIndicator.position
        : resolveRawPointerPosition(ev, resolveElementDropRect(ev.currentTarget), 'vertical');
    draggingMod = null;
    dropIndicator = null;
    clearHomeModuleDrag();
    if (!canAcceptHomeModuleDrop(proj.id, targetModId, drag)) return;
    const resolved = resolveEffectiveDrop({
      ids: visibleModules,
      draggedId: drag.moduleId,
      targetId: targetModId,
      rawPosition,
    });
    if (!resolved) return;
    ev.preventDefault();
    saveHomeModuleOrder(
      proj.id,
      reorderHomeModules(moduleOrder, drag.moduleId, resolved.targetId, resolved.position),
    );
  }

  function handleCardTailDragOver(ev: DragEvent): void {
    const drag = readHomeModuleDrag(ev.dataTransfer);
    if (!drag) return;
    if (drag.projId !== proj.id) {
      if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      dropIndicator = null;
      return;
    }
    const resolved = resolveContainerTailDrop(visibleModules, drag.moduleId);
    if (!resolved) {
      if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      dropIndicator = null;
      return;
    }
    ev.preventDefault();
    if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'move';
    dropIndicator = { targetId: resolved.targetId, position: resolved.position };
  }

  function handleCardTailDrop(ev: DragEvent): void {
    const drag = readHomeModuleDrag(ev.dataTransfer);
    if (!drag) return;
    draggingMod = null;
    dropIndicator = null;
    clearHomeModuleDrag();
    if (drag.projId !== proj.id) return;
    const resolved = resolveContainerTailDrop(visibleModules, drag.moduleId);
    if (!resolved) return;
    ev.preventDefault();
    saveHomeModuleOrder(
      proj.id,
      reorderHomeModules(moduleOrder, drag.moduleId, resolved.targetId, resolved.position),
    );
  }

  function handleModuleDragEnd(): void {
    draggingMod = null;
    dropIndicator = null;
    clearHomeModuleDrag();
  }

  function handleGripKeydown(ev: KeyboardEvent, modId: HomeModuleId): void {
    if (!ev.altKey) return;
    const dir = ev.key === 'ArrowUp' ? -1 : ev.key === 'ArrowDown' ? 1 : 0;
    if (dir === 0) return;
    ev.preventDefault();
    const next = shiftHomeModule(moduleOrder, modId, dir, visibleModules);
    saveHomeModuleOrder(proj.id, next);
  }
</script>

<article
  class="bf-proj-block"
  data-testid="home-project-card-{proj.id}"
  ondragover={handleCardTailDragOver}
  ondrop={handleCardTailDrop}
>
  {#each visibleModules as modId (modId)}
    <div
      class="bf-hm-slot"
      class:is-dragging={draggingMod === modId}
      class:is-drop-before={dropIndicator?.targetId === modId && dropIndicator.position === 'before'}
      class:is-drop-after={dropIndicator?.targetId === modId && dropIndicator.position === 'after'}
      role="region"
      aria-label="{proj.name} · {HOME_MODULE_LABELS[modId]}"
      data-testid="home-module-{proj.id}-{modId}"
      data-home-module={modId}
      data-proj-id={proj.id}
      ondragover={(e) => handleModuleDragOver(e, modId)}
      ondragleave={(e) => handleModuleDragLeave(e, modId)}
      ondrop={(e) => handleModuleDrop(e, modId)}
      ondragend={handleModuleDragEnd}
    >
      <button
        type="button"
        class="bf-hm-grip"
        draggable="true"
        title="拖动调整本模块顺序（仅限当前项目内）"
        aria-label="拖动调整{HOME_MODULE_LABELS[modId]}顺序（支持 Alt+上下方向键）"
        data-testid="home-module-grip-{proj.id}-{modId}"
        ondragstart={(e) => beginModuleDrag(e, modId)}
        ondragend={handleModuleDragEnd}
        onkeydown={(e) => handleGripKeydown(e, modId)}
      >
        <UiIcon name="grip" size={14} />
      </button>

      {#if modId === 'stages'}
        <div class="bf-proj-card">
          <div class="bf-proj-top">
            <div class="bf-proj-lead">
              <button type="button" class="bf-proj-title" onclick={() => onOpenProject(proj.id)}>
                <span>{proj.name}</span>
                <span aria-hidden="true">›</span>
              </button>
              <span class="bf-stage-summary">{t('阶段')}：{stageSummary}</span>
            </div>
            <button
              type="button"
              class="bf-stage-btn"
              data-testid="proj-stage-toggle-{proj.id}"
              onclick={() => (stageEditorOpen = !stageEditorOpen)}
            >
              {stageEditorOpen ? t('收起阶段') : t('设置阶段')}
            </button>
          </div>

          {#if stageSegments.length > 0}
            <div class="bf-stage-prog" data-testid="proj-stage-progress-{proj.id}">
              <SegmentedBar
                stages={stageSegments}
                height={8}
                ariaLabel="{proj.name} 阶段进展"
              />
              <span class="bf-stage-total-pct">{stageOverallPct}%</span>
            </div>
          {/if}

          <div class="bf-proj-card-foot">
            <div class="bf-dots">
              <span><i class="bf-d bf-d-p"></i>{t('待开始')} {counts.pending}</span>
              <span><i class="bf-d bf-d-r"></i>{t('进行中')} {counts.running}</span>
              <span><i class="bf-d bf-d-v"></i>{t('待验收')} {counts.review}</span>
              <span><i class="bf-d bf-d-d"></i>{t('已接收')} {counts.done}</span>
            </div>
            <HomeTaskUtilizationBadge projId={proj.id} testIdPrefix="proj-card" />
          </div>

          {#if stageEditorOpen}
            <ProjectStageEditor
              initialRows={stageRows}
              onCancel={() => (stageEditorOpen = false)}
              onSave={handleSaveStages}
            />
          {/if}
        </div>
      {:else if modId === 'active-bots'}
        <HomeBotStrip
          projId={proj.id}
          projName={proj.name}
          bots={projBots}
          section="active"
          {onOpenBotConv}
          {onCreateBot}
        />
      {:else if modId === 'bot-strip'}
        <HomeBotStrip
          projId={proj.id}
          projName={proj.name}
          bots={projBots}
          section="idle"
          {onOpenBotConv}
          {onCreateBot}
        />
      {:else}
        <HomeTaskBoard
          projId={proj.id}
          {onOpenBotConv}
          onOpenTasks={(pid) => {
            routerStore.projId = pid;
            routerStore.navigate('tasks');
          }}
        />
      {/if}
    </div>
  {/each}
</article>

<style>
  .bf-proj-card-foot {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: var(--space-3);
    flex-wrap: wrap;
  }
</style>

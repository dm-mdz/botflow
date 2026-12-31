<script lang="ts">
  import { formatCompactTokens } from '../../lib/format';
  import { attachBoardLongPressDnd, IDLE_BOARD_DRAG_STATE, type BoardDragSnapshot, type BoardDragState, type BoardDropAction } from '../../lib/board_longpress_dnd';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { acctUsageStore } from '../../bindings/acct_usage.svelte';
  import { presenceStore } from '../../bindings/presence.svelte';
  import { projectGroupsStore } from '../../bindings/project_groups.svelte';
  import { streamStore } from '../../bindings/stream.svelte';
  import { formatLeadDuration, formatThroughputRate, tasksStore, type TaskBoardUtilization } from '../../bindings/tasks.svelte';
  import { workspaceStore, type BotItem, type ProjectItem } from '../../bindings/workspace.svelte';
  import { BotAvatar, ProjectGroupBar, ProjectGroupManagerSheet, PullRefreshIndicator, SegmentedBar, UiIcon, attachTouchPullRefresh, type PullRefreshPhase } from '../../components/common';
  import { openCompactBotDmFast } from '../../app/compact_open_bot_dm';
  import { computeProjectProgress, resolveProjectPrimaryBot, sortPhoneProjects } from './compact_types';

  interface Props { activeProjId: number; onSelectProject: (projId: number) => void; onOpenChat: (convId: number, projId: number, botId?: number) => void; onOpenBotSpace: (botId: number, projId: number) => void; }

  let { activeProjId, onSelectProject, onOpenChat }: Props = $props();
  let scrollEl = $state<HTMLDivElement | null>(null), pullPhase = $state<PullRefreshPhase>('idle'), pullPx = $state(0);
  let utilOpen = $state(false), utilProjId = $state(0), utilSaving = $state(false), utilFeedback = $state<string | null>(null);
  let draftBotIds = $state<number[]>([]);
  let groupMgrOpen = $state(false), expandedBotProjIds = $state<Record<number, boolean>>({});
  let dragState = $state<BoardDragState>(IDLE_BOARD_DRAG_STATE);
  let viewportWidth = $state(typeof window !== 'undefined' ? window.innerWidth : 0);

  const activeProjects = $derived(sortPhoneProjects(workspaceStore.projects));
  const projectRows = $derived.by(() =>
    activeProjects.map((proj) => {
      const bots = workspaceStore.botsByProject(proj.id, false);
      const primaryBot = resolveProjectPrimaryBot(proj, bots);
      const projTasks = tasksStore.tasks.filter((tk) => tk.projId === proj.id);
      const summary = tasksStore.summaryByProj[proj.id];
      const done = summary ? summary.doneTotalCount : projTasks.filter((tk) => tk.status === 'DONE').length;
      const total = summary ? summary.totalCount : projTasks.length;
      const activeTask = projTasks.find((tk) => tk.status === 'IN_PROGRESS' || tk.status === 'REVIEW');
      const progress = computeProjectProgress(proj, { done, total, latestTitle: activeTask?.title ?? projTasks[0]?.title });
      const busyCount = bots.filter((b) => presenceStore.isBusy(b.id) || Boolean(streamStore.activeBotPhase[b.id])).length;
      const thinking = bots.some((b) => presenceStore.byBot[b.id]?.state === 'THINKING');
      return { proj, bots, primaryBot, progress, busyCount, thinking, isSelected: proj.id === activeProjId };
    }),
  );
  const runningProjectsCount = $derived(projectRows.filter((r) => r.busyCount > 0).length);
  const groupedPartition = $derived(projectGroupsStore.partition(projectRows, (r) => r.proj.id));
  const activeUtil = $derived(utilProjId > 0 ? tasksStore.utilizationByProj[utilProjId] : undefined);
  const activeProjBots = $derived(utilProjId > 0 ? workspaceStore.botsByProject(utilProjId, false) : []);

  function formatUtilDetail(u: TaskBoardUtilization): string {
    const base = t('有效 {eb}/{et} ({ep}%) · 总 {tb}/{tt} ({tp}%)', { eb: u.effective_busy, et: u.effective_total, ep: u.effective_pct, tb: u.total_busy, tt: u.total_bots, tp: u.total_pct });
    const tp = u.throughput;
    if (!tp) return base;
    const fp = tp.first_pass_pct !== undefined ? ` · ${t('一次通过率')} ${tp.first_pass_pct}%` : '';
    return `${base} · ${t('近 1h')} ${tp.completed_1h} · ${t('今日')} ${tp.completed_today} · ${t('近 24h')} ${tp.completed_24h} · ${t('近 7d')} ${tp.completed_7d}${fp}`;
  }
  const syncUtilDraft = (projId = utilProjId): void => {
    draftBotIds = [...((projId > 0 ? tasksStore.utilizationByProj[projId] : undefined)?.excluded_bot_ids ?? [])];
  };
  function openUtilEditor(projId: number): void {
    utilProjId = projId;
    syncUtilDraft(projId);
    utilFeedback = null;
    utilOpen = true;
  }
  const toggleUtilBot = (botId: number): void => { draftBotIds = draftBotIds.includes(botId) ? draftBotIds.filter((id) => id !== botId) : [...draftBotIds, botId]; };

  async function saveUtilWhitelist(botIds: readonly number[]): Promise<void> {
    if (utilSaving || utilProjId <= 0) return;
    utilSaving = true;
    utilFeedback = null;
    try {
      const res = await tasksStore.saveUtilizationWhitelist(utilProjId, [], botIds);
      if (res.conflict) {
        syncUtilDraft(utilProjId);
        utilFeedback = t('白名单已被其他端更新，已自动刷新最新状态');
        return;
      }
      utilOpen = false;
    } catch (err) {
      syncUtilDraft(utilProjId);
      utilFeedback = err instanceof Error ? err.message : t('保存失败');
    } finally {
      utilSaving = false;
    }
  }

  /** T1-TC-20: exact today token usage (today=0 MUST display '0', never lifetime total fallback). */
  const todayTokensLabel = $derived.by(() => {
    const now = new Date();
    const todayStr = `${now.getFullYear()}-${String(now.getMonth() + 1).padStart(2, '0')}-${String(now.getDate()).padStart(2, '0')}`;
    let total = 0;
    for (const rec of acctUsageStore.usageRecords) {
      if (rec.date === todayStr) total += (rec.inputTokens ?? 0) + (rec.outputTokens ?? 0);
    }
    return formatCompactTokens(total);
  });

  async function refreshMaster(): Promise<void> {
    await Promise.allSettled([workspaceStore.loadSnapshot(), projectGroupsStore.refresh(), activeProjId > 0 ? tasksStore.refresh(activeProjId) : Promise.resolve()]);
  }

  function getBoardDragSnapshot(): BoardDragSnapshot {
    const groupProjectIds: Record<string, number[]> = {};
    for (const g of groupedPartition.grouped) groupProjectIds[g.group.id] = g.items.map((r) => r.proj.id);
    return { groupIds: groupedPartition.grouped.map((g) => g.group.id), groupProjectIds, ungroupedProjectIds: groupedPartition.ungrouped.map((r) => r.proj.id) };
  }
  function handleBoardDrop(action: BoardDropAction): void {
    if (action.type === 'reorder-groups') return void projectGroupsStore.reorderGroups(action.orderedIds);
    if (action.type === 'move-to-group') return void projectGroupsStore.moveProjectInGroup(action.projId, action.targetGroupId, action.targetIndex);
    const groupedIds = groupedPartition.grouped.flatMap((g) => g.items.map((r) => r.proj.id));
    if (action.type === 'reorder-ungrouped') return void workspaceStore.reorderProjects([...groupedIds, ...action.orderedIds]);
    projectGroupsStore.moveProjectInGroup(action.projId, null);
    void workspaceStore.reorderProjects([...groupedIds.filter((id) => id !== action.projId), ...action.orderedUngroupedIds]);
  }

  $effect(() => {
    const el = scrollEl;
    if (!el) return;
    return attachTouchPullRefresh(el, { enabled: () => !dragState.active, onRefresh: refreshMaster, onStateChange: (phase, px) => { pullPhase = phase; pullPx = px; } });
  });
  $effect(() => {
    const el = scrollEl;
    if (!el) return;
    return attachBoardLongPressDnd(el, { getSnapshot: getBoardDragSnapshot, onStateChange: (s) => { dragState = s; }, onCommit: handleBoardDrop });
  });
  $effect(() => {
    if (typeof window === 'undefined') return;
    const onResize = (): void => { viewportWidth = window.innerWidth; };
    window.addEventListener('resize', onResize);
    return () => window.removeEventListener('resize', onResize);
  });
  const toggleProjBots = (projId: number): void => { expandedBotProjIds = { ...expandedBotProjIds, [projId]: !expandedBotProjIds[projId] }; };
  const openBotDm = (proj: ProjectItem, bot?: BotItem | null): Promise<void> => openCompactBotDmFast({ proj, bot: bot ?? undefined, onSelectProject, onOpenChat });
</script>

{#snippet projCard(row: (typeof projectRows)[number], groupId: string | null = null)}
  {@const botsExpanded = Boolean(expandedBotProjIds[row.proj.id])}
  {@const overflowCount = Math.max(0, row.bots.length - 5)}
  {@const rowUtil = tasksStore.utilizationByProj[row.proj.id]}
  {@const rowTp = rowUtil?.throughput}
  {@const rowUtilDetail = rowUtil ? formatUtilDetail(rowUtil) : ''}
  {@const compactMetric = (viewportWidth > 0 && viewportWidth < 375) || isEn()}
  {@const rateLabel = rowTp ? formatThroughputRate(rowTp.rate_per_hour) : ''}
  {@const cardDragging = dragState.active && dragState.kind === 'project' && Number(dragState.dragId) === row.proj.id}
  {@const cardDropMode = dragState.dropTarget?.kind === 'project' && Number(dragState.dropTarget.targetId) === row.proj.id ? dragState.dropTarget.mode : null}
  <article class="ph-card ph-proj-card" class:is-primary-highlight={row.isSelected} class:is-dragging={cardDragging} class:is-drop-before={cardDropMode === 'before'} class:is-drop-after={cardDropMode === 'after'} style:transform={cardDragging ? `translate3d(0, ${dragState.deltaY}px, 0) scale(1.02)` : undefined} data-board-drag-kind="project" data-board-drag-id={String(row.proj.id)} data-board-group-id={groupId ?? ''} data-testid="phone-project-card-{row.proj.id}">
    <div class="ph-proj-head">
      <button type="button" class="ph-proj-ident-btn" onclick={() => void openBotDm(row.proj, row.primaryBot)}>
        <BotAvatar botId={row.primaryBot?.id} avatarJson={row.primaryBot?.avatarJson} name={row.primaryBot?.name ?? row.proj.name} size={38} showStatus={true} showProps={row.busyCount > 0} animated={row.busyCount > 0} />
        <h2 class="ph-proj-title">{row.proj.name}</h2>
      </button>
      <div class="ph-proj-badges">
        <span class="ph-pill" class:is-blue={row.thinking || row.busyCount > 0} class:is-green={!row.thinking && row.busyCount === 0} data-testid="phone-proj-status-{row.proj.id}">
          <span class="ph-dot" class:is-busy={row.thinking || row.busyCount > 0} class:is-online={!row.thinking && row.busyCount === 0} aria-hidden="true"></span>
          <span>{row.thinking ? t('思考中') : row.busyCount > 0 ? t('运行中') : t('空闲')}</span>
        </span>
      </div>
    </div>
    <button type="button" class="ph-proj-card-btn" onclick={() => void openBotDm(row.proj, row.primaryBot)}>
      <p class="ph-proj-sub">{row.progress.latestLabel}</p>
      <div class="ph-proj-prog-row">
        <div class="ph-proj-bar"><SegmentedBar percent={row.progress.pct} segments={5} tone={row.progress.isComplete ? 'ok' : 'accent'} height={6} gap={5} ariaLabel={row.proj.name} /></div>
        <span class="ph-proj-prog-txt">{row.progress.done}/{row.progress.total} · {row.progress.pct}%</span>
      </div>
    </button>
    {#if row.bots.length > 0 || rowUtil}
      <div class="ph-proj-foot" data-testid="phone-proj-footer-{row.proj.id}">
        <div class="ph-proj-bots-row" class:is-expanded={botsExpanded} data-testid="phone-proj-bots-row-{row.proj.id}">
          {#each row.bots as bot (bot.id)}
            {@const botBusy = presenceStore.isBusy(bot.id) || Boolean(streamStore.activeBotPhase[bot.id])}
            <button type="button" class="ph-proj-bot-chip" aria-label={bot.name} data-testid="phone-proj-bot-{bot.id}" onclick={(ev) => { ev.stopPropagation(); void openBotDm(row.proj, bot); }}>
              <BotAvatar botId={bot.id} avatarJson={bot.avatarJson} name={bot.name} size={viewportWidth > 0 && viewportWidth <= 390 ? 28 : 32} showStatus={true} showProps={botBusy} animated={botBusy} />
            </button>
          {/each}
        </div>
        {#if overflowCount > 0}
          <button type="button" class="ph-proj-bot-more" aria-expanded={botsExpanded} aria-label={botsExpanded ? t('收起') : t('展开其余 {count} 位 Bot', { count: overflowCount })} data-testid="phone-proj-bot-more-{row.proj.id}" onclick={(ev) => { ev.stopPropagation(); toggleProjBots(row.proj.id); }}>{botsExpanded ? t('收起') : `+${overflowCount}`}</button>
        {/if}
        {#if rowUtil}
          <button type="button" class="ph-util-corner" aria-expanded={utilOpen && utilProjId === row.proj.id} aria-haspopup="dialog" aria-label={rowUtilDetail} title={rowUtilDetail} data-testid="phone-proj-utilization-{row.proj.id}" onclick={(ev) => { ev.stopPropagation(); openUtilEditor(row.proj.id); }}>
            <span class="ph-util-l1">{compactMetric ? `LD ${rowUtil.effective_busy}/${rowUtil.effective_total}` : t('负载 {busy}/{total}', { busy: rowUtil.effective_busy, total: rowUtil.effective_total })}</span>
            {#if rowTp}<span class="ph-util-l2" data-testid="phone-proj-throughput-{row.proj.id}">{compactMetric ? rateLabel : t('任务 {rate}', { rate: rateLabel })}</span>{/if}
          </button>
        {/if}
      </div>
    {/if}
  </article>
{/snippet}

<div bind:this={scrollEl} class="ph-scroll ph-master-scroll" class:is-board-dragging={dragState.active} data-testid="phone-master-stage">
  <PullRefreshIndicator phase={pullPhase} {pullPx} testId="phone-master-ptr" />
  <div class="ph-summary-pill ph-card" data-testid="phone-master-summary">
    <span class="ph-dot is-online" aria-hidden="true"></span>
    <span class="ph-summary-txt">{t('{projects} 项目 · {running} 运行中 · 今日 {tokens}', { projects: projectRows.length, running: runningProjectsCount, tokens: todayTokensLabel })}</span>
    {#if projectRows.length > 0}
      <button type="button" class="ph-summary-grp-btn" data-testid="phone-master-groups-btn" onclick={() => (groupMgrOpen = true)}><UiIcon name="folder" size={13} /><span>{t('分组')}</span></button>
    {/if}
  </div>

  {#if projectRows.length === 0}
    <div class="ph-empty" data-testid="phone-master-empty"><span>{t('暂无活跃项目，点击右上角新建或等待主控同步')}</span></div>
  {:else if groupedPartition.grouped.length === 0}
    <div class="ph-proj-list" data-board-drop-zone="ungrouped">{#each projectRows as row (row.proj.id)}{@render projCard(row, null)}{/each}</div>
  {:else}
    {#each groupedPartition.grouped as entry (entry.group.id)}
      {@const grpDragging = dragState.active && dragState.kind === 'group' && String(dragState.dragId) === entry.group.id}
      {@const grpDropMode = dragState.dropTarget?.kind === 'group' && String(dragState.dropTarget.targetId) === entry.group.id ? dragState.dropTarget.mode : null}
      <ProjectGroupBar group={entry.group} entries={entry.items.map((r) => ({ proj: r.proj, leadBot: r.primaryBot, busy: r.busyCount > 0 }))} draggable={true} isDragging={grpDragging} dropMode={grpDropMode} dragDeltaY={grpDragging ? dragState.deltaY : 0} onToggle={(id) => projectGroupsStore.toggleCollapsed(id)} onClickLeadBot={(p, b) => void openBotDm(p, b)}>
        <div class="ph-proj-list">{#each entry.items as row (row.proj.id)}{@render projCard(row, entry.group.id)}{/each}</div>
      </ProjectGroupBar>
    {/each}
    {#if groupedPartition.ungrouped.length > 0}
      <div class="ph-proj-list" class:is-drop-into={dragState.dropTarget?.kind === 'ungrouped-zone'} data-board-drop-zone="ungrouped">{#each groupedPartition.ungrouped as row (row.proj.id)}{@render projCard(row, null)}{/each}</div>
    {:else if dragState.active && dragState.kind === 'project' && dragState.sourceGroupId}
      <div class="ph-ungroup-drop" class:is-drop-into={dragState.dropTarget?.kind === 'ungrouped-zone'} data-board-drop-zone="ungrouped" data-testid="phone-board-ungroup-drop">{t('移出分组')}</div>
    {/if}
  {/if}
</div>

<ProjectGroupManagerSheet open={groupMgrOpen} projects={activeProjects} onClose={() => (groupMgrOpen = false)} />

{#if utilOpen && activeUtil}
  <!-- svelte-ignore a11y_click_events_have_key_events, a11y_no_static_element_interactions -->
  <div class="ph-sheet-scrim" data-testid="phone-util-whitelist-scrim" onclick={(ev) => { if (ev.target === ev.currentTarget && !utilSaving) utilOpen = false; }}>
    <div class="ph-sheet-card ph-util-sheet" role="dialog" aria-modal="true" aria-label={t('有效利用率白名单')} data-testid="phone-util-whitelist-sheet">
      <div class="ph-sheet-handle" aria-hidden="true"></div>
      <div class="ph-util-head"><strong>{t('排除不计入有效利用率')}</strong><button type="button" class="ph-util-link" disabled={utilSaving} data-testid="phone-util-reset" onclick={() => void saveUtilWhitelist([])}>{t('重置')}</button></div>
      <div class="ph-util-body" data-testid="phone-util-whitelist-body">
        {#if activeUtil.throughput}
          {@const atp = activeUtil.throughput}
          <div class="ph-tp-box" data-testid="phone-util-throughput-panel">
            <div class="ph-tp-head"><span class="ph-util-lbl">{t('任务吞吐量')}</span><span class="ph-tp-rate">{formatThroughputRate(atp.rate_per_hour)}</span></div>
            <div class="ph-tp-grid">
              <div class="ph-tp-cell"><span>{t('近 1h')}</span><strong>{atp.completed_1h}</strong></div>
              <div class="ph-tp-cell"><span>{t('今日')}</span><strong>{atp.completed_today}</strong></div>
              <div class="ph-tp-cell"><span>{t('近 24h')}</span><strong>{atp.completed_24h}</strong></div>
              <div class="ph-tp-cell"><span>{t('近 7d')}</span><strong>{atp.completed_7d}</strong></div>
            </div>
            {#if atp.windows?.today}
              <div class="ph-tp-fp"><span>{t('主 {top} / 子 {sub}', { top: atp.windows.today.top_level, sub: atp.windows.today.subtask })}</span><strong>{t('平均耗时')} {formatLeadDuration(atp.windows.today.avg_lead_ms)}</strong></div>
            {/if}
            {#if atp.first_pass_pct !== undefined}
              <div class="ph-tp-fp"><span>{t('一次通过率')}</span><strong>{atp.first_pass_pct}%</strong></div>
            {/if}
          </div>
        {/if}
        {#if activeProjBots.length > 0}
          <div class="ph-util-sec">
            <span class="ph-util-lbl">{t('按 Bot 排除')}</span>
            {#each activeProjBots as bot (bot.id)}
              <label class="ph-util-item"><input type="checkbox" checked={draftBotIds.includes(bot.id)} disabled={utilSaving} data-testid="phone-util-bot-{bot.id}" onchange={() => toggleUtilBot(bot.id)} /><span>{bot.name}</span></label>
            {/each}
          </div>
        {:else}
          <p class="ph-util-fb">{isEn() ? 'No bots in this project' : '当前项目暂无可排除的 Bot'}</p>
        {/if}
        {#if utilFeedback}<p class="ph-util-fb" role="status" data-testid="phone-util-feedback">{utilFeedback}</p>{/if}
      </div>
      <div class="ph-util-foot">
        <button type="button" class="ph-util-act" disabled={utilSaving} data-testid="phone-util-cancel" onclick={() => (utilOpen = false)}>{t('取消')}</button>
        <button type="button" class="ph-util-act is-pri" disabled={utilSaving} data-testid="phone-util-save" onclick={() => void saveUtilWhitelist(draftBotIds)}>{t('保存')}</button>
      </div>
    </div>
  </div>
{/if}

<style>
  .ph-master-scroll { display: flex; flex-direction: column; gap: 12px; }
  .ph-master-scroll.is-board-dragging { touch-action: none; user-select: none; -webkit-user-select: none; }
  .ph-summary-pill { display: flex; align-items: center; gap: 8px; flex-shrink: 0; padding: 12px 16px; border-radius: 16px; font-size: 14px; font-weight: 500; color: var(--ph-text-2); }
  .ph-summary-txt { flex: 1 1 auto; min-width: 0; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .ph-summary-grp-btn { display: inline-flex; align-items: center; gap: 4px; flex-shrink: 0; padding: 4px 10px; border-radius: 999px; border: 1px solid var(--ph-border-strong); background: var(--ph-surface-2); color: var(--ph-text); font-size: 12px; font-weight: 600; cursor: pointer; }
  .ph-proj-badges { display: inline-flex; align-items: center; gap: 6px; flex-shrink: 0; }
  .ph-proj-ident-btn { border: none; background: transparent; padding: 0; margin: 0; min-width: 0; flex: 1 1 auto; display: flex; align-items: center; gap: 10px; text-align: left; color: inherit; cursor: pointer; }
  .ph-util-corner { display: flex; flex-direction: column; align-items: flex-end; justify-content: center; gap: 1px; flex-shrink: 0; padding: 4px 8px; min-height: 28px; border-radius: 10px; border: 1px solid var(--ph-border-strong); background: var(--ph-surface-2); color: var(--ph-blue); cursor: pointer; text-align: right; font-variant-numeric: tabular-nums; line-height: 1.2; }
  .ph-util-l1 { font-size: 11px; font-weight: 600; white-space: nowrap; }
  .ph-util-l2 { font-size: 10.5px; font-weight: 500; color: var(--ph-text-2); white-space: nowrap; }
  .ph-tp-box { display: flex; flex-direction: column; gap: 8px; padding: 10px; border-radius: 12px; background: var(--ph-surface-2); border: 1px solid var(--ph-border); flex-shrink: 0; }
  .ph-tp-head, .ph-tp-fp { display: flex; align-items: center; justify-content: space-between; gap: 8px; font-size: 12px; color: var(--ph-text-2); }
  .ph-tp-rate { font-family: var(--font-mono); font-weight: 600; color: var(--ph-blue); }
  .ph-tp-grid { display: grid; grid-template-columns: repeat(4, minmax(0, 1fr)); gap: 6px; }
  .ph-tp-cell { display: flex; flex-direction: column; align-items: center; gap: 2px; padding: 6px 4px; border-radius: 8px; background: var(--ph-surface); font-size: 11px; color: var(--ph-text-muted); }
  .ph-tp-cell strong, .ph-tp-fp strong { font-family: var(--font-mono); font-size: 13px; color: var(--ph-text); }
  .ph-util-sheet { display: flex; flex-direction: column; gap: 12px; max-height: min(82vh, 82dvh); overflow: hidden; padding-bottom: 0; }
  .ph-util-head { display: flex; align-items: center; justify-content: space-between; gap: 8px; flex-shrink: 0; font-size: 14px; color: var(--ph-text); }
  .ph-util-link { border: none; background: transparent; color: var(--ph-blue); font-size: 13px; font-weight: 600; cursor: pointer; padding: 2px 4px; }
  .ph-util-body { display: flex; flex-direction: column; gap: 12px; flex: 1 1 auto; min-height: 0; overflow-y: auto; overscroll-behavior: contain; -webkit-overflow-scrolling: touch; padding-bottom: 8px; }
  .ph-util-sec { display: flex; flex-direction: column; gap: 6px; flex-shrink: 0; }
  .ph-util-lbl { font-size: 12px; font-weight: 600; color: var(--ph-text-muted); }
  .ph-util-item { display: flex; align-items: center; gap: 8px; font-size: 14px; color: var(--ph-text); padding: 4px 0; }
  .ph-util-fb { margin: 0; font-size: 12px; color: var(--ph-rose); }
  .ph-util-foot { position: sticky; bottom: 0; display: flex; justify-content: flex-end; gap: 8px; flex-shrink: 0; background: var(--ph-surface); border-top: 1px solid var(--ph-border); padding: 10px 0 calc(12px + var(--bf-safe-bottom, 0px)); }
  .ph-util-act { min-height: 34px; padding: 0 14px; border-radius: 999px; border: 1px solid var(--ph-border-strong); background: var(--ph-surface-2); color: var(--ph-text); font-size: 13px; font-weight: 600; cursor: pointer; }
  .ph-util-act.is-pri { background: var(--ph-blue); border-color: var(--ph-blue); color: var(--color-text-inverse); }
  .ph-proj-list { display: flex; flex-direction: column; gap: 12px; flex-shrink: 0; }
  .ph-proj-list.is-drop-into, .ph-ungroup-drop.is-drop-into { border-color: var(--color-accent); background: var(--color-accent-subtle); border-radius: 14px; }
  .ph-ungroup-drop { display: flex; align-items: center; justify-content: center; min-height: 46px; padding: 10px 14px; border-radius: 14px; border: 2px dashed var(--ph-border-strong); color: var(--ph-text-2); font-size: 13px; font-weight: 600; flex-shrink: 0; }
  .ph-proj-card { position: relative; padding: 14px 15px 13px; display: flex; flex-direction: column; gap: 11px; flex-shrink: 0; -webkit-touch-callout: none; }
  .ph-proj-card.is-dragging { z-index: var(--z-sticky); border-color: var(--color-accent); box-shadow: var(--shadow-float); opacity: 0.96; pointer-events: none; }
  .ph-proj-card.is-drop-before::before, .ph-proj-card.is-drop-after::after { content: ''; position: absolute; left: 10px; right: 10px; height: 2px; border-radius: 2px; background: var(--color-accent); pointer-events: none; }
  .ph-proj-card.is-drop-before::before { top: -7px; }
  .ph-proj-card.is-drop-after::after { bottom: -7px; }
  .ph-proj-card-btn { border: none; background: transparent; padding: 0; margin: 0; width: 100%; text-align: left; color: inherit; cursor: pointer; display: flex; flex-direction: column; gap: 10px; }
  .ph-proj-head { display: flex; align-items: center; justify-content: space-between; gap: 10px; }
  .ph-proj-title { margin: 0; font-size: 18px; font-weight: 700; color: var(--ph-text); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .ph-proj-sub { margin: 0; font-size: 13px; color: var(--ph-text-2); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .ph-proj-prog-row { display: flex; align-items: center; gap: 10px; }
  .ph-proj-bar { flex: 1 1 auto; min-width: 0; }
  .ph-proj-prog-txt { font-size: 12px; font-family: var(--font-mono); color: var(--ph-text-muted); white-space: nowrap; flex-shrink: 0; }
  .ph-proj-foot { display: flex; align-items: flex-end; justify-content: space-between; gap: 8px; padding-top: 2px; min-width: 0; }
  .ph-proj-bots-row { display: flex; align-items: center; gap: 10px; padding: 8px 6px 6px; margin: -8px -6px -6px; min-width: 0; flex: 1 1 auto; overflow-x: auto; scrollbar-width: none; -webkit-overflow-scrolling: touch; overscroll-behavior-x: contain; }
  .ph-proj-bots-row::-webkit-scrollbar { display: none; }
  .ph-proj-bots-row.is-expanded { flex-wrap: wrap; overflow-x: visible; }
  .ph-proj-bots-row.is-expanded { row-gap: 12px; column-gap: 10px; }
  .ph-proj-bot-chip { border: none; background: transparent; padding: 0; cursor: pointer; display: inline-flex; align-items: center; justify-content: center; flex-shrink: 0; }
  .ph-proj-bot-more { display: inline-flex; align-items: center; justify-content: center; min-width: 28px; height: 28px; padding: 0 7px; border-radius: 999px; background: var(--ph-surface-2); border: 1px solid var(--ph-border-strong); color: var(--ph-text-2); font-size: 11px; font-weight: 600; flex-shrink: 0; cursor: pointer; touch-action: manipulation; }
</style>

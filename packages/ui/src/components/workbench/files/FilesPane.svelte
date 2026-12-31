<script lang="ts">
  import './files_pane.css';
  import './files_pane_tree.css';
  import { untrack, tick } from 'svelte';
  import { formatBytes } from '../../../lib/format';
  import { t } from '../../../lib/i18n/index.svelte';
  import { hasNativeFsDialog } from '../../../app/host_platform_adapter';
  import { filesStore } from '../../../bindings/files.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import {
    attachTouchPullRefresh,
    PullRefreshIndicator,
    UiIcon,
    type PullRefreshPhase,
  } from '../../common';
  import FilesBotFilter from './FilesBotFilter.svelte';
  import FilesExplorerToolbar from './FilesExplorerToolbar.svelte';
  import FilesExplorerView from './FilesExplorerView.svelte';
  import * as ah from './file_attach_helpers';
  import * as fem from './file_explorer_model';
  import * as fsm from './file_selection_model';

  let { projId, paneVisible = true, enablePtr, onPickFile }: fsm.FilesPaneProps & { enablePtr?: boolean } = $props();

  const resolvedProjId = $derived<number>(
    projId !== undefined && projId !== null
      ? projId
      : routerStore.projId > 0
        ? routerStore.projId
        : (workspaceStore.projects.find((p) => !p.archived)?.id ??
            workspaceStore.projects[0]?.id ??
            0),
  );
  const activeProj = $derived(
    resolvedProjId > 0 ? (workspaceStore.getProject(resolvedProjId) ?? null) : null,
  );

  let items = $state<ah.AttachItem[]>([]);
  let filePathInput = $state('');
  let ui = $state({ loading: false, cleaning: false, confirmClear: false, addOpen: false });
  let feedback = $state<string | null>(null);
  let paneEl = $state<HTMLElement | null>(null);
  let ptrPhase = $state<PullRefreshPhase>('idle');
  let ptrPullPx = $state(0);
  let lastPreviewId = $state<number | null>(null);
  let activeCategory = $state<fem.FileCategoryId>('home');
  let activeBotFilter = $state<string>('all');
  let searchQuery = $state('');
  let selectedIds = $state<number[]>([]);
  let anchorId = $state<number | null>(null);
  let prefs = $state<fem.ExplorerPrefs>(fem.loadExplorerPrefs());

  const mergedItems = $derived.by<ah.AttachItem[]>(() => {
    if (items.length > 0) return items;
    const storeList =
      resolvedProjId > 0 ? filesStore.forProject(resolvedProjId) : filesStore.items;
    return storeList.map((f) => ({
      id: f.id,
      proj_id: f.projId,
      bot_id: f.botId,
      file_path: f.filePath || f.name,
      mime_type: f.mime,
      size_bytes: f.sizeBytes,
      created_ms: f.createdAtMs,
    }));
  });

  const projBots = $derived(
    resolvedProjId > 0 ? workspaceStore.botsByProject(resolvedProjId) : workspaceStore.bots,
  );
  const ownerNameOf = (item: ah.AttachItem): string =>
    ah.resolveAttachOwnerName(item, workspaceStore.bots);
  const botFilterOptions = $derived(fem.buildBotFilterOptions(mergedItems, projBots));
  const botScopedItems = $derived(
    mergedItems.filter((item) => fem.matchesBotFilter(item, activeBotFilter)),
  );
  const folders = $derived(fem.buildFolderSummaries(botScopedItems));
  const visibleItems = $derived(
    fem.filterAndSortFiles(mergedItems, {
      category: activeCategory,
      query: searchQuery,
      sortKey: prefs.sortKey,
      sortDir: prefs.sortDir,
      botFilter: activeBotFilter,
      ownerNameOf,
    }),
  );
  const selectedSummary = $derived(fsm.summarizeSelectedItems(visibleItems, selectedIds));
  const selectedIdSet = $derived(new Set(selectedSummary.ids));
  const allSelected = $derived(
    visibleItems.length > 0 && selectedSummary.count === visibleItems.length,
  );

  const updatePrefs = (patch: Partial<fem.ExplorerPrefs>): void =>
    fem.saveExplorerPrefs((prefs = { ...prefs, ...patch }));

  const handleHeaderSort = (key: fem.ExplorerSortKey): void => {
    const asc = prefs.sortKey === key ? prefs.sortDir !== 'asc' : key === 'name' || key === 'type';
    updatePrefs({ sortKey: key, sortDir: asc ? 'asc' : 'desc' });
  };

  async function focusPathInputWithHint(): Promise<void> {
    ui.addOpen = true;
    [lastPreviewId, feedback] = [null, t('iPad 控制端无本机目录选择框，请直接输入主电脑路径')];
    await tick();
    paneEl?.querySelector<HTMLInputElement>('[data-testid="file-path-input"]')?.focus();
  }

  async function handlePickFile(): Promise<void> {
    if (!onPickFile && !hasNativeFsDialog()) {
      await focusPathInputWithHint();
      return;
    }
    try {
      const p = await ah.pickAttachFilePath(onPickFile);
      if (p) filePathInput = p;
    } catch (err) {
      [lastPreviewId, feedback] = [null, err instanceof Error ? err.message : t('打开文件选择器失败')];
    }
  }

  async function refreshList(): Promise<void> {
    ui.loading = true;
    items = await fsm.listAttachItems(resolvedProjId, ah.deduplicateAttachItems);
    ui.loading = false;
  }

  let lastFetchedProjId: number | null = null;
  let lastFetchedAt = 0;

  $effect(() => {
    const pid = resolvedProjId;
    if (!paneVisible) return;
    const now = Date.now();
    if (lastFetchedProjId === pid && lastFetchedAt > 0 && now - lastFetchedAt < 5000) return;
    if (lastFetchedProjId !== pid) untrack(() => { activeBotFilter = 'all'; });
    lastFetchedProjId = pid;
    lastFetchedAt = now;
    void refreshList();
  });

  $effect(() => {
    const el = paneEl;
    if (!el) return;
    return attachTouchPullRefresh(el, {
      onRefresh: refreshList,
      onStateChange: (phase, px) => {
        ptrPhase = phase;
        ptrPullPx = px;
      },
      ...(enablePtr !== undefined ? { enabled: () => enablePtr } : {}),
    });
  });

  async function handleAdd(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    const pathVal = filePathInput.trim();
    if (!pathVal) return void ([lastPreviewId, feedback] = [null, t('请输入工作区内文件路径')]);
    [lastPreviewId, feedback] = [null, null];
    try {
      await fsm.addAttachItem(
        resolvedProjId,
        pathVal,
        ah.inferMime(pathVal),
        activeProj?.workspacePath,
      );
      [filePathInput, feedback] = ['', t('已登记资料附件')];
      await refreshList();
    } catch (err) {
      feedback = err instanceof Error ? err.message : t('登记附件失败');
    }
  }

  async function handlePreview(item: ah.AttachItem): Promise<void> {
    [lastPreviewId, feedback] = [null, null];
    try {
      const res = await ah.issueAttachPreviewToken(item, resolvedProjId, activeProj?.workspacePath);
      if (res) [lastPreviewId, feedback] = [item.id, t('预览链接已就绪：{url}', { url: res.url })];
    } catch (err) {
      feedback = err instanceof Error ? err.message : t('生成预览失败');
    }
  }

  const openFileSmart = (item: ah.AttachItem): void =>
    fsm.openFileSmart(item, activeProj?.workspacePath);

  function handleSelectFile(item: ah.AttachItem, ev?: MouseEvent, forceMulti = false): void {
    const next = fsm.computeNextSelection(
      visibleItems.map((i) => i.id),
      selectedSummary.ids,
      anchorId,
      item.id,
      { multi: forceMulti || Boolean(ev?.ctrlKey || ev?.metaKey), range: Boolean(ev?.shiftKey) },
    );
    [selectedIds, anchorId] = [next.ids, next.anchorId];
  }

  async function runAttachmentCleanup(
    params: Record<string, unknown>,
    isClearAll: boolean,
  ): Promise<void> {
    [ui.cleaning, lastPreviewId] = [true, null];
    try {
      feedback = await fsm.executeAttachCleanup(
        { proj_id: resolvedProjId, ...params },
        activeProj?.workspacePath,
        isClearAll,
        formatBytes,
      );
      [selectedIds, anchorId, ui.confirmClear] = [[], null, false];
      await refreshList();
    } catch (err) {
      feedback = err instanceof Error ? err.message : t('清理缓存失败');
    } finally {
      ui.cleaning = false;
    }
  }

  const clearSelection = (): void => void ([selectedIds, anchorId] = [[], null]);
  const toggleSelectAll = (): void =>
    void ([selectedIds, anchorId] = allSelected
      ? [[], null]
      : [visibleItems.map((i) => i.id), visibleItems[0]?.id ?? null]);
  const applyMarquee = (ids: number[], additive: boolean): void => {
    selectedIds = additive ? Array.from(new Set([...selectedSummary.ids, ...ids])) : ids;
    if (ids.length > 0) anchorId = ids[0]!;
  };
  const deleteSelected = (): void =>
    void (selectedSummary.count > 0 && runAttachmentCleanup({ ids: selectedSummary.ids }, false));
  const handlePaneKeydown = (ev: KeyboardEvent): void => {
    if (!fsm.isSelectAllShortcut(ev)) return;
    ev.preventDefault();
    if (!allSelected) toggleSelectAll();
  };
</script>

<!-- svelte-ignore a11y_no_noninteractive_element_interactions -->
<section
  bind:this={paneEl}
  class="bf-files"
  aria-label={t('资料空间')}
  data-testid="files-pane"
  onkeydown={handlePaneKeydown}
>
  <PullRefreshIndicator phase={ptrPhase} pullPx={ptrPullPx} />
  <FilesExplorerToolbar
    {activeCategory}
    {searchQuery}
    {prefs}
    workdirLabel={activeProj?.workspacePath ?? t('工作区资料')}
    loading={ui.loading}
    cleaning={ui.cleaning}
    selectedCount={selectedSummary.count}
    {allSelected}
    hasItems={visibleItems.length > 0}
    confirmClearOpen={ui.confirmClear}
    addOpen={ui.addOpen}
    {filePathInput}
    canPickFile={ah.canPickNativeAttachFile(onPickFile)}
    onNavigateCategory={(cat) => ((activeCategory = cat), clearSelection())}
    onRefresh={() => void refreshList()}
    onSearchChange={(q) => (searchQuery = q)}
    onUpdatePrefs={updatePrefs}
    onToggleAddOpen={() => {
      if (!ui.addOpen && !hasNativeFsDialog()) {
        void focusPathInputWithHint();
      } else {
        ui.addOpen = !ui.addOpen;
      }
    }}
    onInputPath={(v) => (filePathInput = v)}
    onPickFile={() => void handlePickFile()}
    onSubmitAdd={(ev) => void handleAdd(ev)}
    onToggleSelectAll={toggleSelectAll}
    onDeleteSelected={deleteSelected}
    onRequestCleanupCache={() => (ui.confirmClear = !ui.confirmClear)}
    onConfirmCleanupCache={() => void runAttachmentCleanup({ clear_all: true }, true)}
    onCancelCleanupCache={() => (ui.confirmClear = false)}
  />

  <FilesBotFilter
    options={botFilterOptions}
    value={activeBotFilter}
    onChange={(next) => ((activeBotFilter = next), clearSelection())}
  />

  {#if feedback}
    <div class="bf-fl-fb-bar" role="status" data-testid="files-feedback">
      <span data-testid={lastPreviewId !== null ? `file-preview-url-${lastPreviewId}` : undefined}
        >{feedback}</span
      >
      <button
        type="button"
        class="bf-fe-ico-btn"
        aria-label={t('关闭提示')}
        onclick={() => ([feedback, lastPreviewId] = [null, null])}
        ><UiIcon name="x" size={12} /></button
      >
    </div>
  {/if}

  <div class="bf-fe-body">
    <nav
      id="files-category-nav"
      class="bf-fe-nav"
      class:is-collapsed={prefs.navCollapsed}
      aria-label={t('资料分类导航')}
      aria-hidden={prefs.navCollapsed}
      data-collapsed={prefs.navCollapsed ? 'true' : 'false'}
      data-testid="files-category-nav"
    >
      {#each fem.FILE_CATEGORIES as cat (cat.id)}
        {@const count =
          cat.id === 'home'
            ? botScopedItems.length
            : (folders.find((f) => f.id === cat.id)?.count ?? 0)}
        <button
          type="button"
          class="bf-fe-nav-item"
          class:is-active={activeCategory === cat.id}
          tabindex={prefs.navCollapsed ? -1 : 0}
          data-testid="files-nav-{cat.id}"
          onclick={() => ((activeCategory = cat.id), clearSelection())}
        >
          <UiIcon name={cat.icon} size={14} />
          <span class="bf-fe-nav-lbl">{t(cat.shortLabel)}</span>
          <span class="bf-fe-nav-cnt">{count}</span>
        </button>
      {/each}
    </nav>

    <FilesExplorerView
      projId={resolvedProjId}
      items={visibleItems}
      {folders}
      showFolders={activeCategory === 'home' && !searchQuery.trim()}
      viewMode={prefs.viewMode}
      sortKey={prefs.sortKey}
      sortDir={prefs.sortDir}
      selectedIds={selectedIdSet}
      workdir={activeProj?.workspacePath ?? null}
      loading={ui.loading}
      resolveOwnerName={ownerNameOf}
      onOpenFolder={(cat) => ((activeCategory = cat), clearSelection())}
      onSelectFile={handleSelectFile}
      onToggleCheck={(item) => handleSelectFile(item, undefined, true)}
      onMarqueeSelect={applyMarquee}
      onOpenFile={openFileSmart}
      onDeleteSelected={deleteSelected}
      onPreviewToken={(it) => void handlePreview(it)}
      onHeaderSort={handleHeaderSort}
    />
  </div>

  <footer class="bf-fe-status" data-testid="files-status-bar">
    <span class="bf-fe-status-txt">
      {t('共 {count} 个项目', { count: visibleItems.length })}{#if selectedSummary.count > 0}
        · {t('已选 {count} 个项目 ({size})', { count: selectedSummary.count, size: formatBytes(selectedSummary.totalBytes) })}{/if}
    </span>
    <div class="bf-fe-status-views">
      {#each fsm.QUICK_FILE_VIEWS as [mode, label, ico] (mode)}
        <button
          type="button"
          class="bf-fe-ico-btn"
          class:is-active={prefs.viewMode === mode}
          title={t(label)}
          aria-label={t('{label}视图', { label: t(label) })}
          data-testid="files-quick-{mode}"
          onclick={() => updatePrefs({ viewMode: mode })}><UiIcon name={ico} size={13} /></button
        >
      {/each}
    </div>
  </footer>
</section>

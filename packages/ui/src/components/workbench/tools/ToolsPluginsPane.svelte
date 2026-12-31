<script lang="ts">
  import { untrack } from 'svelte';
  import './tools_shared.css';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { clusterStore, formatDeviceLabel } from '../../../bindings/cluster.svelte';
  import { connStore } from '../../../bindings/conn.svelte';
  import { mcpNoticeStore } from '../../../bindings/mcp_notice.svelte';
  import { pluginsStore } from '../../../bindings/plugins.svelte';
  import { t } from '../../../lib/i18n/index.svelte';
  import { routerStore, type WorkbenchTab } from '../../../bindings/router.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { UiIcon } from '../../common';
  import type { IconName } from '../../common';
  import { PluginManageCard } from '../../settings';
  import MemoryTab from '../workbench/MemoryTab.svelte';
  import McpConnectionsSection from './McpConnectionsSection.svelte';
  import PromptsSubPane from './PromptsSubPane.svelte';
  import SkillsSubPane from './SkillsSubPane.svelte';
  import { dedupeMcpList, dedupeSkillList, mergeAssetsFromC } from './tools_c_sync';
  import {
    createDefaultToolsState,
    type McpConnectionItem,
    type PromptTemplateItem,
    type SkillItem,
    type ToolsSubTab,
  } from './tools_data';
  import {
    persistChangedToolsAssets,
    runClaudeDesktopMcpImport,
    runHostAssetsScan,
    type HostAssetsScanKind,
  } from './tools_plugins_sync_helpers';

  interface Props {
    projId?: number | string | null;
    onOpenWorkbenchTab?: (tab: WorkbenchTab) => void;
  }

  const NAV_ITEMS: ReadonlyArray<{
    id: ToolsSubTab | 'memory';
    icon: IconName;
    label: string;
    testId: string;
  }> = [
    { id: 'tools', icon: 'blocks', label: '工具与插件', testId: 'tools-nav-tools' },
    { id: 'skills', icon: 'sparkles', label: '技能', testId: 'tools-nav-skills' },
    { id: 'prompts', icon: 'message', label: '提示词', testId: 'tools-nav-prompts' },
    { id: 'memory', icon: 'brain', label: '全局记忆', testId: 'tools-nav-memory' },
  ];

  let { projId = null }: Props = $props();

  let activeSub = $state<ToolsSubTab | 'memory'>('tools');
  let toolsPill = $state<'connections' | 'plugins'>('connections');
  let selectedProjId = $state<string | 'all'>('all');
  let selectedScope = $state<string>('all');
  let toolsState = $state(createDefaultToolsState());
  let importNotice = $state<string | null>(null);
  let claudeFileEl = $state<HTMLInputElement | null>(null);
  let selectedHostId = $state<string>('');
  let hostScanning = $state<boolean>(false);
  let assetsHydratePromise: Promise<void> | null = null;
  let lastAutoScanKey = '';

  function ensureAssetsHydrated(): Promise<void> {
    if (connStore.status !== 'connected') return Promise.resolve();
    if (!assetsHydratePromise) {
      assetsHydratePromise = mergeAssetsFromC(toolsState)
        .then((merged) => { if (merged) toolsState = merged; })
        .catch(() => undefined);
    }
    return assetsHydratePromise;
  }

  const onlineHosts = $derived(clusterStore.getDesktopComputeNodes().filter((n) => n.online));
  const resolvedHostId = $derived.by(() => {
    if (selectedHostId && onlineHosts.some((h) => h.deviceId === selectedHostId)) return selectedHostId;
    return onlineHosts.find((h) => h.isPrimary)?.deviceId ?? onlineHosts[0]?.deviceId ?? clusterStore.status.primaryDeviceId ?? '';
  });
  const resolvedProjId = $derived(
    projId !== null && projId !== undefined ? String(projId) : routerStore.projId > 0 ? String(routerStore.projId) : null,
  );

  $effect(() => {
    if (resolvedProjId && selectedProjId === 'all') untrack(() => { selectedProjId = resolvedProjId; });
  });

  $effect(() => {
    if (connStore.status !== 'connected') return;
    void ensureAssetsHydrated();
  });

  $effect(() => {
    if (connStore.status !== 'connected') return;
    const hostKey = resolvedHostId || '__primary__';
    if (hostKey === lastAutoScanKey) return;
    lastAutoScanKey = hostKey;
    void autoScanHostAndPlugins(resolvedHostId);
  });

  const projects = $derived(workspaceStore.projects.filter((p) => !p.archived));
  const scopedBots = $derived(
    selectedProjId === 'all' ? workspaceStore.bots : workspaceStore.bots.filter((b) => String(b.projId) === selectedProjId),
  );
  const isLiveCore = () => connStore.status === 'connected';

  async function persistKind<T extends McpConnectionItem | SkillItem | PromptTemplateItem>(
    kind: 'mcp' | 'skill' | 'prompt',
    prevItems: readonly T[],
    nextItems: readonly T[],
  ): Promise<void> {
    if (!isLiveCore()) return;
    const idMap = await persistChangedToolsAssets(kind, prevItems, nextItems);
    if (Object.keys(idMap).length === 0) return;
    if (kind === 'mcp') {
      toolsState = { ...toolsState, mcpList: toolsState.mcpList.map((m) => (idMap[m.id] ? { ...m, coreAssetId: idMap[m.id] } : m)) };
    } else if (kind === 'skill') {
      toolsState = { ...toolsState, skills: toolsState.skills.map((s) => (idMap[s.id] ? { ...s, coreAssetId: idMap[s.id] } : s)) };
    } else {
      toolsState = { ...toolsState, prompts: toolsState.prompts.map((p) => (idMap[p.id] ? { ...p, coreAssetId: idMap[p.id] } : p)) };
    }
  }

  function updateMcp(next: McpConnectionItem[]): void {
    const prev = toolsState.mcpList;
    const deduped = dedupeMcpList(next);
    toolsState = { ...toolsState, mcpList: deduped };
    mcpNoticeStore.markDirty();
    void persistKind('mcp', prev, deduped);
  }
  function updateSkills(next: SkillItem[]): void {
    const prev = toolsState.skills;
    const deduped = dedupeSkillList(next);
    toolsState = { ...toolsState, skills: deduped };
    void persistKind('skill', prev, deduped);
  }
  function updatePrompts(next: PromptTemplateItem[]): void {
    const prev = toolsState.prompts;
    toolsState = { ...toolsState, prompts: next };
    void persistKind('prompt', prev, next);
  }

  function addLiveMcp(added: McpConnectionItem[]): void {
    toolsState = { ...toolsState, mcpList: dedupeMcpList([...added, ...toolsState.mcpList]) };
    mcpNoticeStore.markDirty();
  }

  async function autoScanHostAndPlugins(targetDeviceId: string): Promise<void> {
    hostScanning = true;
    try {
      await ensureAssetsHydrated();
      await Promise.allSettled([importLocalConfig('all', targetDeviceId, true), pluginsStore.refresh()]);
    } finally {
      hostScanning = false;
    }
  }

  async function importLocalConfig(kind: HostAssetsScanKind = 'all', targetDeviceId = resolvedHostId, silentEmpty = false): Promise<void> {
    await ensureAssetsHydrated();
    const notice = await runHostAssetsScan({
      kind,
      targetDeviceId,
      silentEmpty,
      liveCore: isLiveCore(),
      toolsState,
      getToolsState: () => toolsState,
      selectedProjId,
      selectedScope,
      onAddLiveMcp: addLiveMcp,
      onUpdateOfflineMcp: updateMcp,
      onUpdateSkills: updateSkills,
    });
    if (notice !== null) importNotice = notice;
  }

  async function handleClaudeImport(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const file = input.files?.[0];
    if (!file) return;
    importNotice = await runClaudeDesktopMcpImport({
      text: await file.text(),
      liveCore: isLiveCore(),
      existingMcp: toolsState.mcpList,
      selectedProjId,
      selectedScope,
      onAddLiveMcp: addLiveMcp,
      onUpdateOfflineMcp: updateMcp,
    });
    input.value = '';
  }

  function changeProj(v: string | 'all'): void {
    selectedProjId = v;
    selectedScope = 'all';
  }
</script>

<section class="bf-tools-shell" aria-label={t('工具与插件自定义中心')} data-testid="tools-plugins-pane">
  <aside class="bf-tools-side" aria-label={t('自定义')}>
    <div class="bf-tools-side-title">{t('自定义')}</div>
    {#each NAV_ITEMS as nav (nav.id)}
      <button type="button" class="bf-tools-nav" class:is-active={activeSub === nav.id} data-testid={nav.testId} onclick={() => (activeSub = nav.id)}>
        <UiIcon name={nav.icon} size={15} />
        <span>{t(nav.label)}</span>
      </button>
    {/each}
    <p class="bf-tools-side-cap">{t('全局能力与配置 · 统一管理工具、技能、提示词与全局记忆。')}</p>
  </aside>

  <div class="bf-tools-body">
    {#if activeSub === 'tools'}
      <header class="bf-tools-head">
        <div>
          <h1 class="bf-tools-h1">{t('工具与插件')}</h1>
          <p class="bf-tools-desc">{t('管理全局 MCP 与已安装插件。')}</p>
        </div>
        <div class="bf-tools-row">
          {#if onlineHosts.length > 0}
            <select
              class="bf-tools-sel"
              aria-label={t('选择在线宿主')}
              data-testid="tools-host-select"
              value={resolvedHostId}
              onchange={(ev) => { selectedHostId = (ev.currentTarget as HTMLSelectElement).value; }}
            >
              {#each onlineHosts as host (host.deviceId)}
                <option value={host.deviceId}>
                  {formatDeviceLabel(host.deviceId, host)}{host.isPrimary ? ` (${t('主控')})` : ''}
                </option>
              {/each}
            </select>
          {/if}
          <button type="button" class="bf-tools-btn" onclick={() => void importLocalConfig()}>
            {isControlOnlyHost() ? t('导入主设备配置') : t('导入本机配置')}
          </button>
          <button type="button" class="bf-tools-btn" onclick={() => claudeFileEl?.click()}>
            {t('从 Claude 桌面版导入工具')}
          </button>
          <input bind:this={claudeFileEl} type="file" accept=".json" class="bf-tools-hidden" onchange={handleClaudeImport} />
        </div>
      </header>

      {#if hostScanning && toolsState.mcpList.length === 0 && pluginsStore.plugins.length === 0}
        <div class="bf-tools-notice" role="status" data-testid="tools-scan-skeleton">{t('正在扫描在线宿主 MCP 与插件资产…')}</div>
      {/if}
      {#if importNotice}
        <div class="bf-tools-notice" role="status">{importNotice}</div>
      {/if}

      <div class="bf-tools-row" role="tablist">
        <button type="button" role="tab" class="bf-tools-pill" class:is-active={toolsPill === 'connections'} aria-selected={toolsPill === 'connections'} data-testid="tools-pill-connections" onclick={() => (toolsPill = 'connections')}>MCP</button>
        <button type="button" role="tab" class="bf-tools-pill" class:is-active={toolsPill === 'plugins'} aria-selected={toolsPill === 'plugins'} data-testid="tools-pill-plugins" onclick={() => (toolsPill = 'plugins')}>{t('已安装插件')}</button>
      </div>

      {#if toolsPill === 'plugins'}
        <PluginManageCard />
      {:else}
        <McpConnectionsSection mcpList={toolsState.mcpList} onUpdateMcp={updateMcp} />
      {/if}
    {:else if activeSub === 'skills'}
      <SkillsSubPane {projects} bots={scopedBots} {selectedProjId} {selectedScope} skills={toolsState.skills} onChangeProj={changeProj} onChangeScope={(v) => (selectedScope = v)} onUpdateSkills={updateSkills} />
    {:else if activeSub === 'prompts'}
      <PromptsSubPane {projects} bots={scopedBots} {selectedProjId} {selectedScope} prompts={toolsState.prompts} onChangeProj={changeProj} onChangeScope={(v) => (selectedScope = v)} onUpdatePrompts={updatePrompts} />
    {:else}
      <div class="bf-tools-sub" data-testid="tools-global-memory">
        <header class="bf-tools-head">
          <div>
            <h1 class="bf-tools-h1">{t('全局记忆')}</h1>
            <p class="bf-tools-desc">{t('跨项目与全员共享的通用规则、术语与长期记忆配置。')}</p>
          </div>
        </header>
        <MemoryTab projId={resolvedProjId ? Number(resolvedProjId) || null : null} />
      </div>
    {/if}
  </div>
</section>

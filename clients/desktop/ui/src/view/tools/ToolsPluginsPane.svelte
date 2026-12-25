<script lang="ts">
  import './tools-shared.css';
  import { clientDiagRing, extractDiagErr } from '../../lib/client-diag-ring';
  import { rpcClient } from '../../rpc/client';
  import { isControlOnlyHost } from '../../rpc/host_bridge';
  import { connStore } from '../../stores/conn.svelte';
  import { mcpNoticeStore } from '../../stores/mcp_notice.svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { routerStore, type WorkbenchTab } from '../../stores/router.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import type { IconName } from '../common/icon-paths';
  import PluginManageCard from '../plugins/PluginManageCard.svelte';
  import MemoryTab from '../workbench/MemoryTab.svelte';
  import McpConnectionsSection from './McpConnectionsSection.svelte';
  import PromptsSubPane from './PromptsSubPane.svelte';
  import SkillsSubPane from './SkillsSubPane.svelte';
  import {
    deleteAssetFromC,
    importMcpEntriesToC,
    mergeAssetsFromC,
    syncAssetAssignmentToC,
    upsertSingleAssetToC,
  } from './tools-c-sync';
  import {
    createDefaultToolsState,
    parseClaudeDesktopMcpJson,
    type McpConnectionItem,
    type PromptTemplateItem,
    type SkillItem,
    type ToolsSubTab,
  } from './tools-data';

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
  let assetsSynced = false;

  const resolvedProjId = $derived(
    projId !== null && projId !== undefined
      ? String(projId)
      : routerStore.projId > 0
        ? String(routerStore.projId)
        : null,
  );

  $effect(() => {
    if (resolvedProjId && selectedProjId === 'all') selectedProjId = resolvedProjId;
  });

  $effect(() => {
    if (connStore.status !== 'connected' || assetsSynced) return;
    assetsSynced = true;
    void mergeAssetsFromC(toolsState)
      .then((merged) => {
        if (merged) toolsState = merged;
      })
      .catch(() => undefined);
  });

  const projects = $derived(workspaceStore.projects.filter((p) => !p.archived));
  const scopedBots = $derived(
    selectedProjId === 'all'
      ? workspaceStore.bots
      : workspaceStore.bots.filter((b) => String(b.projId) === selectedProjId),
  );

  function isLiveCore(): boolean {
    return connStore.status === 'connected';
  }

  function assetSignature(kind: 'mcp' | 'skill' | 'prompt', item: McpConnectionItem | SkillItem | PromptTemplateItem): string {
    if (kind === 'mcp') {
      const m = item as McpConnectionItem;
      return JSON.stringify([m.name, m.command, m.transport, m.url ?? '', m.enabled, m.args ?? [], m.env ?? null, m.headers ?? null]);
    }
    if (kind === 'skill') {
      const s = item as SkillItem;
      return JSON.stringify([s.name, s.summary, s.enabled, s.triggerName ?? '', s.contentOrPath ?? '']);
    }
    const p = item as PromptTemplateItem;
    return JSON.stringify([p.title, p.category, p.content, p.mode ?? 'slash_template', p.enabled !== false]);
  }

  async function persistChangedItems<T extends McpConnectionItem | SkillItem | PromptTemplateItem>(
    kind: 'mcp' | 'skill' | 'prompt',
    prevItems: readonly T[],
    nextItems: readonly T[],
  ): Promise<void> {
    if (!isLiveCore()) return;
    const prevById = new Map(prevItems.map((i) => [i.id, i]));
    const removedCoreIds = prevItems
      .filter((prev) => !nextItems.some((item) => item.id === prev.id) && prev.coreAssetId)
      .map((prev) => prev.coreAssetId!);
    await Promise.all(removedCoreIds.map((cid) => deleteAssetFromC(cid)));

    const idMap: Record<string, number> = {};
    for (const item of nextItems) {
      const prev = prevById.get(item.id);
      const specChanged = !prev || assetSignature(kind, prev) !== assetSignature(kind, item);
      const scopeChanged = Boolean(prev && (prev.scope !== item.scope || prev.projId !== item.projId));
      let coreId = item.coreAssetId ?? 0;
      if (specChanged) {
        const cid =
          kind === 'mcp'
            ? await upsertSingleAssetToC('mcp', item as McpConnectionItem)
            : kind === 'skill'
              ? await upsertSingleAssetToC('skill', item as SkillItem)
              : await upsertSingleAssetToC('prompt', item as PromptTemplateItem);
        if (cid && cid > 0) {
          coreId = cid;
          idMap[item.id] = cid;
        }
      }
      if (coreId > 0 && (scopeChanged || (!prev && (item.scope !== 'all' || item.projId !== 'all')))) {
        await syncAssetAssignmentToC(coreId, item.projId, item.scope);
      }
    }

    if (Object.keys(idMap).length > 0) {
      if (kind === 'mcp') {
        toolsState = {
          ...toolsState,
          mcpList: toolsState.mcpList.map((m) => (idMap[m.id] ? { ...m, coreAssetId: idMap[m.id] } : m)),
        };
      } else if (kind === 'skill') {
        toolsState = {
          ...toolsState,
          skills: toolsState.skills.map((s) => (idMap[s.id] ? { ...s, coreAssetId: idMap[s.id] } : s)),
        };
      } else {
        toolsState = {
          ...toolsState,
          prompts: toolsState.prompts.map((p) => (idMap[p.id] ? { ...p, coreAssetId: idMap[p.id] } : p)),
        };
      }
    }
  }

  function updateMcp(next: McpConnectionItem[]): void {
    const prev = toolsState.mcpList;
    toolsState = { ...toolsState, mcpList: next };
    mcpNoticeStore.markDirty();
    void persistChangedItems('mcp', prev, next);
  }

  function updateSkills(next: SkillItem[]): void {
    const prev = toolsState.skills;
    toolsState = { ...toolsState, skills: next };
    void persistChangedItems('skill', prev, next);
  }

  function updatePrompts(next: PromptTemplateItem[]): void {
    const prev = toolsState.prompts;
    toolsState = { ...toolsState, prompts: next };
    void persistChangedItems('prompt', prev, next);
  }

  type HostAssetsScanKind = 'all' | 'mcp' | 'skill';
  interface HostScanResp {
    mcp?: Array<{ name?: string; source?: string; transport?: string; command?: string; url?: string; args?: string[]; redacted_keys?: string[] }>;
    skills?: Array<{ name?: string; source?: string; description?: string; path?: string }>;
  }

  async function importLocalConfig(kind: HostAssetsScanKind = 'all'): Promise<void> {
    try {
      const resp = await rpcClient.call<HostScanResp>('tool.host.assets.scan', { kind });
      let redactedCount = 0, addedMcp = 0, skipped = 0, failedMcp = 0;
      const mcpCandidates: McpConnectionItem[] = [];
      for (const row of Array.isArray(resp?.mcp) ? resp.mcp : []) {
        const name = String(row?.name ?? '').trim();
        if (!name) continue;
        if (Array.isArray(row.redacted_keys)) redactedCount += row.redacted_keys.length;
        const rawTr = String(row.transport ?? '').toLowerCase();
        const url = typeof row.url === 'string' ? row.url.trim() : '';
        const transport: 'stdio' | 'sse' | 'http' = rawTr === 'http' ? 'http' : rawTr === 'sse' ? 'sse' : url ? 'sse' : 'stdio';
        const command = transport === 'stdio' ? String(row.command ?? '').trim() : url || String(row.command ?? '').trim();
        const args = Array.isArray(row.args) ? row.args.map(String) : undefined;
        mcpCandidates.push({
          id: `scan-mcp-${Date.now()}-${mcpCandidates.length}`, name, command, transport,
          ...(args && args.length > 0 ? { args } : {}), ...(url ? { url } : {}),
          projId: selectedProjId, scope: selectedScope, enabled: true, source: 'local',
        });
      }
      if (mcpCandidates.length > 0) {
        if (isLiveCore()) {
          const res = await importMcpEntriesToC(mcpCandidates, toolsState.mcpList);
          if (res.addedItems.length > 0) { toolsState = { ...toolsState, mcpList: [...res.addedItems, ...toolsState.mcpList] }; mcpNoticeStore.markDirty(); }
          addedMcp = res.addedItems.length; skipped += res.skippedNames.length; failedMcp += res.failedNames.length;
        } else {
          const seen = new Set(toolsState.mcpList.map((m) => m.name.trim().toLowerCase()));
          const unique = mcpCandidates.filter((m) => { const k = m.name.trim().toLowerCase(); if (seen.has(k)) { skipped += 1; return false; } seen.add(k); return true; });
          if (unique.length > 0) updateMcp([...unique, ...toolsState.mcpList]);
          addedMcp = unique.length;
        }
      }
      const seenSkills = new Set(toolsState.skills.map((s) => s.name.trim().toLowerCase()));
      const newSkills: SkillItem[] = [];
      for (const row of Array.isArray(resp?.skills) ? resp.skills : []) {
        const name = String(row?.name ?? '').trim();
        if (!name) continue;
        const key = name.toLowerCase();
        if (seenSkills.has(key)) { skipped += 1; continue; }
        seenSkills.add(key);
        newSkills.push({
          id: `scan-skill-${Date.now()}-${newSkills.length}`, name, kind: 'imported',
          summary: String(row.description ?? '').trim() || String(row.source ?? '').trim() || t('自定义技能规则'),
          ...(typeof row.path === 'string' && row.path.trim() ? { contentOrPath: row.path.trim() } : {}),
          projId: selectedProjId, scope: selectedScope, enabled: true,
        });
      }
      if (newSkills.length > 0) updateSkills([...newSkills, ...toolsState.skills]);
      if (addedMcp === 0 && newSkills.length === 0 && skipped === 0) {
        importNotice = failedMcp > 0 ? t('操作失败') : t('主设备未扫描到新的 MCP 或技能配置');
        return;
      }
      const summary = t('已扫描主设备：新增 MCP {mcp} 项、技能 {skills} 项（跳过重名 {skipped} 项）', { mcp: addedMcp, skills: newSkills.length, skipped });
      importNotice = redactedCount > 0 ? `${summary}；${t('已自动脱敏 {count} 处敏感凭证', { count: redactedCount })}` : summary;
    } catch (err) {
      const { rc, err_name } = extractDiagErr(err, 'HOST_SCAN_FAIL');
      clientDiagRing.record('CLI_WS', 3, 'RPC_FAIL', { method: 'tool.host.assets.scan', rc, err_name }, { coalesceKey: `tool.host.assets.scan:${rc}` });
      importNotice = t('操作失败');
    }
  }

  async function handleClaudeImport(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const file = input.files?.[0];
    if (!file) return;
    try {
      const imported = parseClaudeDesktopMcpJson(await file.text(), selectedProjId, selectedScope);
      if (imported.length === 0) {
        importNotice = t('未在所选 JSON 中找到 mcpServers 配置项。');
      } else if (isLiveCore()) {
        const res = await importMcpEntriesToC(imported, toolsState.mcpList);
        if (res.addedItems.length > 0) {
          toolsState = { ...toolsState, mcpList: [...res.addedItems, ...toolsState.mcpList] };
          mcpNoticeStore.markDirty();
        }
        const parts = [`新增 ${res.addedItems.length}`];
        if (res.skippedNames.length > 0) parts.push(`跳过重名 ${res.skippedNames.length}`);
        if (res.failedNames.length > 0) parts.push(`失败 ${res.failedNames.length}`);
        importNotice = `${t('从本机导入 MCP')}：${parts.join(' · ')}`;
      } else {
        const existingNames = new Set(toolsState.mcpList.map((m) => m.name.trim().toLowerCase()));
        const unique = imported.filter((m) => !existingNames.has(m.name.trim().toLowerCase()));
        if (unique.length > 0) updateMcp([...unique, ...toolsState.mcpList]);
        importNotice = t('已从 Claude 桌面版配置导入 {count} 个 MCP 工具连接。', { count: unique.length });
      }
    } catch {
      importNotice = t('解析配置文件失败，请选择有效的 claude_desktop_config.json。');
    }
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
      <button
        type="button"
        class="bf-tools-nav"
        class:is-active={activeSub === nav.id}
        data-testid={nav.testId}
        onclick={() => (activeSub = nav.id)}
      >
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
          <button type="button" class="bf-tools-btn" onclick={() => void importLocalConfig()}>
            {isControlOnlyHost() ? t('导入主设备配置') : t('导入本机配置')}
          </button>
          <button type="button" class="bf-tools-btn" onclick={() => claudeFileEl?.click()}>
            {t('从 Claude 桌面版导入工具')}
          </button>
          <input
            bind:this={claudeFileEl}
            type="file"
            accept=".json"
            class="bf-tools-hidden"
            onchange={handleClaudeImport}
          />
        </div>
      </header>

      {#if importNotice}
        <div class="bf-tools-notice" role="status">{importNotice}</div>
      {/if}

      <div class="bf-tools-row" role="tablist">
        <button
          type="button"
          role="tab"
          class="bf-tools-pill"
          class:is-active={toolsPill === 'connections'}
          aria-selected={toolsPill === 'connections'}
          data-testid="tools-pill-connections"
          onclick={() => (toolsPill = 'connections')}
        >
          MCP
        </button>
        <button
          type="button"
          role="tab"
          class="bf-tools-pill"
          class:is-active={toolsPill === 'plugins'}
          aria-selected={toolsPill === 'plugins'}
          data-testid="tools-pill-plugins"
          onclick={() => (toolsPill = 'plugins')}
        >
          {t('已安装插件')}
        </button>
      </div>

      {#if toolsPill === 'plugins'}
        <PluginManageCard />
      {:else}
        <McpConnectionsSection
          mcpList={toolsState.mcpList}
          onUpdateMcp={updateMcp}
        />
      {/if}
    {:else if activeSub === 'skills'}
      <SkillsSubPane
        {projects}
        bots={scopedBots}
        {selectedProjId}
        {selectedScope}
        skills={toolsState.skills}
        onChangeProj={changeProj}
        onChangeScope={(v) => (selectedScope = v)}
        onUpdateSkills={updateSkills}
      />
    {:else if activeSub === 'prompts'}
      <PromptsSubPane
        {projects}
        bots={scopedBots}
        {selectedProjId}
        {selectedScope}
        prompts={toolsState.prompts}
        onChangeProj={changeProj}
        onChangeScope={(v) => (selectedScope = v)}
        onUpdatePrompts={updatePrompts}
      />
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

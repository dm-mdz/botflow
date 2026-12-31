<script lang="ts">
  import './tools_shared.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { acctUsageStore } from '../../../bindings/acct_usage.svelte';
  import type { BotItem, ProjectItem } from '../../../bindings/workspace.svelte';
  import { formatShellCommand, redactMcpHeaders, splitShellCommand, type McpConnectionItem } from './tools_data';

  interface Props {
    projects?: readonly ProjectItem[];
    bots?: readonly BotItem[];
    selectedProjId?: string | 'all';
    selectedScope?: string;
    mcpList: readonly McpConnectionItem[];
    onChangeProj?: (projId: string | 'all') => void;
    onChangeScope?: (scope: string) => void;
    onUpdateMcp: (next: McpConnectionItem[]) => void;
  }

  let {
    mcpList,
    onUpdateMcp,
  }: Props = $props();

  let adding = $state(false);
  let nameInput = $state('');
  let cmdInput = $state('');
  let transportInput = $state<'stdio' | 'sse' | 'http'>('stdio');

  const activeProviders = $derived(acctUsageStore.providers);

  function addMcp(): void {
    const name = nameInput.trim();
    const raw = cmdInput.trim();
    if (!name || !raw) return;
    const isRemote = transportInput === 'http' || transportInput === 'sse';
    const parsedStdio = isRemote ? null : splitShellCommand(raw);
    const created: McpConnectionItem = {
      id: `mcp-${Date.now()}`,
      name,
      command: isRemote ? raw : (parsedStdio?.command || raw),
      ...(isRemote ? { url: raw } : { args: parsedStdio?.args ?? [] }),
      transport: transportInput,
      projId: 'all',
      scope: 'all',
      enabled: true,
      source: 'custom',
    };
    onUpdateMcp([created, ...mcpList]);
    nameInput = '';
    cmdInput = '';
    adding = false;
  }

  function toggleMcp(id: string): void {
    onUpdateMcp(mcpList.map((m) => (m.id === id ? { ...m, enabled: !m.enabled } : m)));
  }

  function removeMcp(id: string): void {
    onUpdateMcp(mcpList.filter((m) => m.id !== id));
  }
</script>

<section class="bf-tools-card" aria-label="MCP" data-testid="tools-mcp-section">
  <div class="bf-tools-head">
    <h3 class="bf-sec-title">MCP</h3>
    <div class="bf-tools-row">
      <button
        type="button"
        class="bf-tools-btn is-primary"
        data-testid="tools-add-mcp-btn"
        onclick={() => (adding = !adding)}
      >
        {t('+ 添加 MCP')}
      </button>
    </div>
  </div>

  {#if adding}
    <div class="bf-tools-form" data-testid="tools-mcp-form">
      <div class="bf-tools-row">
        <input
          class="bf-tools-input bf-grow"
          type="text"
          placeholder={t('MCP 名称，例如 postgres-readonly')}
          bind:value={nameInput}
        />
        <select class="bf-tools-select" bind:value={transportInput} aria-label={t('传输协议')}>
          <option value="stdio">stdio</option>
          <option value="sse">SSE</option>
          <option value="http">Streamable HTTP</option>
        </select>
      </div>
      <input
        class="bf-tools-input"
        type="text"
        placeholder={t('启动命令或服务 URL，例如 npx -y @modelcontextprotocol/server-git')}
        bind:value={cmdInput}
      />
      <div class="bf-tools-row">
        <button type="button" class="bf-tools-btn" onclick={() => (adding = false)}>{t('取消')}</button>
        <button type="button" class="bf-tools-btn is-primary" onclick={addMcp}>{t('保存连接')}</button>
      </div>
    </div>
  {/if}

  {#if mcpList.length === 0 && activeProviders.length === 0}
    <p class="bf-empty" data-testid="mcp-connections-empty">
      {isControlOnlyHost()
        ? t('暂无 MCP，点击上方「+ 添加 MCP」或从主设备导入。')
        : t('暂无 MCP，点击上方「+ 添加 MCP」或从本机导入。')}
    </p>
  {:else}
    <div class="bf-list">
      {#each mcpList as item (item.id)}
        <div class="bf-row">
          <div class="bf-row-main">
            <div class="bf-tools-row">
              <span class="bf-row-name">{item.name}</span>
              <span class="bf-tools-tag">{item.transport}</span>
              <span class="bf-tools-tag">
                {item.source === 'claude' ? t('Claude 导入') : isControlOnlyHost() ? t('核心 MCP') : t('本机 MCP')}
              </span>
            </div>
            <code class="bf-cmd">{item.url || formatShellCommand(item.command, item.args)}</code>
            {#if item.headers && Object.keys(item.headers).length > 0}
              <span class="bf-sub" data-testid="mcp-headers-masked-{item.id}">
                {Object.entries(redactMcpHeaders(item.headers))
                  .map(([k, v]) => `${k}: ${v}`)
                  .join(' · ')}
              </span>
            {/if}
          </div>
          <div class="bf-tools-row">
            <button
              type="button"
              class="bf-tools-btn"
              class:is-on={item.enabled}
              onclick={() => toggleMcp(item.id)}
            >
              {item.enabled ? t('已启用') : t('已停用')}
            </button>
            <button type="button" class="bf-tools-btn is-danger" onclick={() => removeMcp(item.id)}>
              {t('移除')}
            </button>
          </div>
        </div>
      {/each}

      {#each activeProviders as prov (prov.id)}
        <div class="bf-row">
          <div class="bf-row-main">
            <div class="bf-tools-row">
              <span class="bf-row-name">{prov.label}</span>
              <span class="bf-tools-tag">{t('账号通道 · {vendor}', { vendor: prov.vendor })}</span>
            </div>
            <span class="bf-sub">{prov.baseUrl ?? t('默认官方接入点')}</span>
          </div>
          <span class="bf-pill" class:is-ok={prov.active}>
            {prov.active ? t('连接正常') : t('待检测')}
          </span>
        </div>
      {/each}
    </div>
  {/if}
</section>

<style>
  .bf-sec-title {
    margin: 0;
    font-size: 0.92rem;
    font-weight: 600;
  }
  .bf-grow {
    flex: 1;
    min-width: 160px;
  }
  .bf-list {
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
  }
  .bf-empty {
    margin: 0;
    padding: var(--space-3);
    border-radius: var(--radius-sm);
    border: 1px dashed var(--color-border-subtle);
    color: var(--color-text-muted);
    font-size: 0.78rem;
    text-align: center;
  }
  .bf-row {
    padding: var(--space-2) var(--space-3);
    border-radius: var(--radius-sm);
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    display: flex;
    justify-content: space-between;
    align-items: center;
    gap: var(--space-3);
    flex-wrap: wrap;
    min-width: 0;
    max-width: 100%;
    box-sizing: border-box;
  }
  .bf-row-main {
    min-width: 0;
    flex: 1 1 0%;
    max-width: 100%;
  }
  .bf-row-name {
    font-size: 0.84rem;
    font-weight: 600;
  }
  .bf-cmd {
    display: block;
    margin-top: 3px;
    max-width: 100%;
    overflow-wrap: anywhere;
    word-break: break-word;
    white-space: pre-wrap;
    font-family: var(--font-mono);
    font-size: 0.74rem;
    color: var(--color-text-secondary);
  }
  .bf-sub {
    display: block;
    max-width: 100%;
    overflow-wrap: anywhere;
    word-break: break-word;
    font-size: 0.74rem;
    color: var(--color-text-muted);
  }
  .bf-pill {
    padding: 2px 8px;
    border-radius: var(--radius-pill);
    font-size: 0.72rem;
    background: var(--color-warning-subtle);
    color: var(--color-warning);
  }
  .bf-pill.is-ok {
    background: var(--color-success-subtle);
    color: var(--color-success);
  }
</style>

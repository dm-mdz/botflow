<script lang="ts">
  import './settings-shared.css';
  import './proxy-pool.css';
  import { untrack } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { getVendorDisplayName } from '../../lib/vendor-connection';
  import { rpcClient } from '../../rpc/client';
  import { pushRouter, TOPICS } from '../../rpc/push_router';
  import { catalogStore } from '../../stores/catalog.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import { formatTerminalOpenError } from '../workbench/term-errors';
  import {
    fetchEnvConflicts,
    fetchHarnessVersions,
    resolveHarnessRowAction,
    saveHarnessCustomPath,
    type EnvConflictRow,
    type HarnessCliRow,
    type HarnessRowAction,
  } from './network-helpers';

  let rows = $state<HarnessCliRow[]>([]);
  let conflicts = $state<EnvConflictRow[]>([]);
  let loaded = $state(false);
  let busy = $state(false);
  let harnessErr = $state<string | null>(null);
  let envErr = $state<string | null>(null);
  let activeTermId = $state<number | null>(null);
  let activeTermVendor = $state<string | null>(null);
  let activeTermMode = $state<'install' | 'login'>('install');
  let termOutput = $state('');
  let termErr = $state<string | null>(null);
  let termBusy = $state(false);
  let unsubTerm: (() => void) | null = null;
  let editingVendor = $state<string | null>(null);
  let customPathDraft = $state('');
  let pathSavingVendor = $state<string | null>(null);

  function statusLabel(status: HarnessCliRow['status']): string {
    if (status === 'ok') return t('已就绪');
    if (status === 'unauthenticated') return t('已安装未登录');
    if (status === 'missing_cli') return t('缺少本地引擎');
    if (status === 'outdated') return t('版本不兼容');
    if (status === 'missing') return t('未安装');
    return t('版本未知');
  }

  function statusBadgeClass(status: HarnessCliRow['status']): string {
    if (status === 'ok') return 'is-ok';
    if (status === 'unauthenticated' || status === 'outdated' || status === 'unknown') return 'is-warn';
    return 'is-err';
  }

  function cleanupTermSub(): void {
    unsubTerm?.();
    unsubTerm = null;
  }

  $effect(() => {
    untrack(() => void probeAll(false));
    return () => cleanupTermSub();
  });

  async function probeAll(force = false): Promise<void> {
    if (busy) return;
    busy = true;
    harnessErr = null;
    envErr = null;
    const [hRes, eRes] = await Promise.allSettled([
      fetchHarnessVersions(force),
      fetchEnvConflicts(),
    ]);
    if (hRes.status === 'fulfilled') {
      rows = hRes.value;
      if (force) void catalogStore.refreshCatalog(false);
    } else {
      harnessErr = hRes.reason instanceof Error ? hRes.reason.message : t('本地引擎检测失败');
    }
    if (eRes.status === 'fulfilled') {
      conflicts = eRes.value;
    } else {
      envErr = eRes.reason instanceof Error ? eRes.reason.message : t('环境变量冲突检测失败');
    }
    loaded = true;
    busy = false;
  }

  function openCustomPathEditor(row: HarnessCliRow): void {
    if (editingVendor === row.vendor) {
      editingVendor = null;
      return;
    }
    editingVendor = row.vendor;
    customPathDraft = row.customPath ?? '';
  }

  async function handleSaveCustomPath(vendor: string, nextPath: string): Promise<void> {
    if (pathSavingVendor) return;
    pathSavingVendor = vendor;
    harnessErr = null;
    try {
      const updated = await saveHarnessCustomPath(vendor, nextPath);
      if (updated.length > 0) {
        rows = updated;
      } else {
        rows = await fetchHarnessVersions(true);
      }
      editingVendor = null;
    } catch (err) {
      harnessErr = err instanceof Error ? err.message : t('保存可执行路径失败');
    } finally {
      pathSavingVendor = null;
    }
  }

  async function handleStartTermAction(vendor: string, action: HarnessRowAction): Promise<void> {
    if (!action.command || termBusy) return;
    termBusy = true;
    termErr = null;
    termOutput = '';
    activeTermMode = action.kind;
    cleanupTermSub();
    const firstProj = workspaceStore.projects[0];
    const projId = firstProj?.id ?? 0;
    const fallbackCwd = firstProj?.workspacePath;
    try {
      const openRes = await rpcClient.call<{ term_id?: number | string }>('tool.term.open', {
        proj_id: projId,
        cols: 100,
        rows: 24,
      });
      const termId = Number(openRes?.term_id ?? 0);
      if (!termId) {
        throw new Error(
          action.kind === 'login'
            ? t('打开登录终端失败，请稍后重试')
            : t('打开安装终端失败，请稍后重试'),
        );
      }
      activeTermId = termId;
      activeTermVendor = vendor;
      unsubTerm = pushRouter.onTopic(TOPICS.TOPIC_TERM_STREAM, (payload) => {
        if (Number(payload.term_id ?? 0) !== termId) return;
        const chunk = String(payload.data ?? payload.chunk ?? '');
        if (chunk) termOutput = `${termOutput}${chunk}`.slice(-8000);
      });
      await rpcClient.call('tool.term.write', { term_id: termId, data: `${action.command}\n` });
    } catch (err) {
      termErr = formatTerminalOpenError(err, fallbackCwd);
    } finally {
      termBusy = false;
    }
  }

  async function handleRefreshHistory(): Promise<void> {
    if (!activeTermId || termBusy) return;
    termBusy = true;
    termErr = null;
    try {
      const res = await rpcClient.call<{ raw_ring?: string }>('tool.term.history', {
        term_id: activeTermId,
      });
      if (typeof res?.raw_ring === 'string') termOutput = res.raw_ring.slice(-8000);
    } catch (err) {
      termErr = err instanceof Error ? err.message : t('读取终端输出失败');
    } finally {
      termBusy = false;
    }
  }

  async function handleCloseTerm(): Promise<void> {
    if (!activeTermId) return;
    const closingId = activeTermId;
    cleanupTermSub();
    activeTermId = null;
    activeTermVendor = null;
    try {
      await rpcClient.call('tool.term.close', { term_id: closingId });
    } catch (err) {
      termErr = err instanceof Error ? err.message : t('关闭终端失败');
    }
  }
</script>

<div class="bf-st-stack" data-testid="harness-install-card">
  <div class="bf-st-card">
    <div class="bf-st-row">
      <div>
        <strong class="bf-st-lbl">{t('本地 AI 引擎与安装')}</strong>
        <span class="bf-st-sub">
          {busy ? t('正在检测本地 AI 引擎…') : t('检测本机已安装的本地 AI 引擎与版本')}
        </span>
      </div>
      <button
        type="button"
        class="bf-st-pri"
        data-testid="harness-reprobe-btn"
        disabled={busy}
        onclick={() => void probeAll(true)}
      >
        {busy ? t('检测中…') : t('重新检测')}
      </button>
    </div>

    {#if harnessErr}
      <p class="bf-st-err" role="alert" data-testid="harness-diag-error">{harnessErr}</p>
    {/if}

    {#if !loaded && busy}
      <p class="bf-pp-empty">{t('正在检测本地 AI 引擎…')}</p>
    {:else if loaded && rows.length === 0 && !harnessErr}
      <p class="bf-pp-empty" data-testid="harness-empty-state">
        {t('核心未返回可检测的本地 AI 引擎列表。')}
      </p>
    {:else if rows.length > 0}
      <div class="bf-pp-list" data-testid="harness-list">
        {#each rows as row (row.vendor)}
          {@const rowAction = resolveHarnessRowAction(row)}
          <details class="bf-st-fold bf-ht-row" data-testid="harness-row-{row.vendor}">
            <summary class="bf-st-fold-sum bf-ht-row-sum">
              <div class="bf-ht-row-main">
                <strong class="bf-ht-name">{getVendorDisplayName(row.vendor)}</strong>
                <span
                  class="bf-pp-badge {statusBadgeClass(row.status)}"
                  data-status={row.status}
                >
                  {statusLabel(row.status)}
                </span>
                {#if row.version && row.version !== '-'}
                  <span class="bf-st-mono bf-ht-ver">{row.version}</span>
                {/if}
              </div>
              <span class="bf-st-fold-right">
                {#if rowAction}
                  <button
                    type="button"
                    class="bf-st-sec bf-ht-sm-btn"
                    data-testid="harness-{rowAction.kind}-{row.vendor}"
                    disabled={termBusy}
                    onclick={(ev) => {
                      ev.preventDefault();
                      ev.stopPropagation();
                      void handleStartTermAction(row.vendor, rowAction);
                    }}
                  >
                    {rowAction.kind === 'login'
                      ? t('终端登录')
                      : row.status === 'outdated'
                        ? t('一键升级')
                        : t('一键安装')}
                  </button>
                {/if}
                <span class="bf-st-sub">{t('详情')}</span>
                <span class="bf-st-fold-caret" aria-hidden="true"></span>
              </span>
            </summary>

            <div class="bf-st-fold-body">
              <div class="bf-pp-meta">
                {#if row.exeName}<span class="bf-st-mono">{row.exeName}</span>{/if}
                <span>{t('版本：{version}', { version: row.version })}</span>
                {#if row.expectedMin}
                  <span>
                    {t('兼容范围：{range}', {
                      range: `${row.expectedMin}${row.maxMajor !== null ? ` ~ ${row.maxMajor}.x` : '+'}`,
                    })}
                  </span>
                {/if}
                {#if row.cliExeName}
                  <span>
                    {t('原厂引擎：{name}（{status}）', {
                      name: row.cliExeName,
                      status: row.cliStatus || 'unknown',
                    })}
                  </span>
                {/if}
              </div>
              {#if row.customPath || row.exePath || row.cliExePath}
                <div class="bf-pp-meta bf-st-mono">
                  {#if row.customPath}
                    <span data-testid="harness-custom-path-val-{row.vendor}">
                      {t('可执行路径：{path}', { path: row.customPath })}
                    </span>
                  {/if}
                  {#if row.exePath}<span>{t('桥接路径：{path}', { path: row.exePath })}</span>{/if}
                  {#if row.cliExePath}<span>{t('引擎路径：{path}', { path: row.cliExePath })}</span>{/if}
                </div>
              {/if}
              {#if row.hint}
                <span class="bf-st-sub">{row.hint}</span>
              {/if}
              <div class="bf-pp-acts">
                <button
                  type="button"
                  class="bf-st-sec bf-ht-sm-btn"
                  data-testid="harness-custom-path-toggle-{row.vendor}"
                  disabled={pathSavingVendor === row.vendor}
                  onclick={() => openCustomPathEditor(row)}
                >
                  {editingVendor === row.vendor ? t('收起路径') : t('可执行路径')}
                </button>
              </div>
              {#if editingVendor === row.vendor}
                <div class="bf-ht-path-row" data-testid="harness-custom-path-editor-{row.vendor}">
                  <input
                    type="text"
                    class="bf-st-in bf-ht-path-in"
                    data-testid="harness-custom-path-input-{row.vendor}"
                    placeholder={t('输入可执行文件绝对路径（留空则清除）')}
                    bind:value={customPathDraft}
                  />
                  <button
                    type="button"
                    class="bf-st-pri"
                    data-testid="harness-custom-path-save-{row.vendor}"
                    disabled={pathSavingVendor === row.vendor}
                    onclick={() => void handleSaveCustomPath(row.vendor, customPathDraft)}
                  >
                    {pathSavingVendor === row.vendor ? t('保存中…') : t('保存')}
                  </button>
                  {#if row.customPath || customPathDraft.trim()}
                    <button
                      type="button"
                      class="bf-st-sec"
                      data-testid="harness-custom-path-clear-{row.vendor}"
                      disabled={pathSavingVendor === row.vendor}
                      onclick={() => void handleSaveCustomPath(row.vendor, '')}
                    >
                      {t('清除')}
                    </button>
                  {/if}
                </div>
              {/if}
            </div>
          </details>
        {/each}
      </div>
    {/if}
  </div>

  <details
    class="bf-st-card bf-st-fold"
    data-testid="harness-env-section"
    open={conflicts.length > 0 || Boolean(envErr)}
  >
    <summary class="bf-st-fold-sum" data-testid="harness-env-summary">
      <strong class="bf-st-lbl">{t('环境变量冲突检查')}</strong>
      <span class="bf-st-fold-right">
        {#if envErr}
          <span class="bf-pp-badge is-err">{t('环境检测失败')}</span>
        {:else if conflicts.length > 0}
          <span class="bf-pp-badge is-warn">
            {t('环境检测发现 {count} 项变量冲突', { count: conflicts.length })}
          </span>
        {:else if loaded}
          <span class="bf-pp-badge is-ok">{t('正常')}</span>
        {/if}
        <span class="bf-st-fold-caret" aria-hidden="true"></span>
      </span>
    </summary>
    <div class="bf-st-fold-body">
      {#if envErr}
        <p class="bf-st-err" role="alert" data-testid="harness-env-error">{envErr}</p>
      {:else if conflicts.length > 0}
        <div class="bf-pp-list" role="alert" data-testid="harness-env-conflicts">
          {#each conflicts as c (c.name + c.source)}
            <div class="bf-pp-item">
              <strong>{c.name}</strong>
              <span class="bf-st-sub">
                {t('来源：{source}', { source: c.source || t('进程环境') })}
              </span>
              {#if c.suggestion}
                <span class="bf-st-sub">{t('建议：{suggestion}', { suggestion: c.suggestion })}</span>
              {/if}
            </div>
          {/each}
        </div>
      {:else if loaded}
        <p class="bf-st-sub" data-testid="harness-env-clean">{t('未检测到冲突环境变量。')}</p>
      {/if}
    </div>
  </details>

  {#if activeTermId || termErr}
    <div class="bf-st-card" data-testid="harness-term-panel">
      <div class="bf-st-row">
        <strong class="bf-st-lbl">
          {activeTermMode === 'login' ? t('内置登录终端') : t('内置安装终端')}{activeTermVendor
            ? ` · ${getVendorDisplayName(activeTermVendor)}`
            : ''}
        </strong>
        <div class="bf-pp-acts">
          {#if activeTermId}
            <button
              type="button"
              class="bf-st-sec"
              data-testid="harness-term-history-btn"
              disabled={termBusy}
              onclick={() => void handleRefreshHistory()}
            >
              {t('刷新输出')}
            </button>
            <button
              type="button"
              class="bf-st-sec"
              data-testid="harness-term-close-btn"
              onclick={() => void handleCloseTerm()}
            >
              {t('关闭终端')}
            </button>
          {/if}
        </div>
      </div>
      {#if termErr}
        <p class="bf-st-err" role="alert" data-testid="harness-term-error">{termErr}</p>
      {/if}
      {#if activeTermId}
        <pre class="bf-ht-out" data-testid="harness-term-output">{termOutput ||
            (activeTermMode === 'login'
              ? t('已发送登录命令，请按提示完成登录后点击上方「重新检测」…')
              : t('已发送安装命令，等待终端输出…（完成后请点击上方「重新检测」）'))}</pre>
      {/if}
    </div>
  {/if}
</div>

<style>
  .bf-ht-row {
    padding: 8px 12px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card);
  }
  .bf-ht-row-sum {
    min-height: 24px;
  }
  .bf-ht-row-main {
    display: flex;
    align-items: center;
    gap: 8px;
    min-width: 0;
    flex-wrap: wrap;
  }
  .bf-ht-name {
    font-size: 0.82rem;
    color: var(--color-text-primary);
  }
  .bf-ht-ver {
    font-size: 0.72rem;
    color: var(--color-text-muted);
  }
  .bf-ht-sm-btn {
    padding: 3px 9px;
    font-size: 0.74rem;
  }
  .bf-ht-path-row {
    display: flex;
    align-items: center;
    gap: var(--space-2);
    margin-top: var(--space-1);
  }
  .bf-ht-path-in {
    flex: 1;
    min-width: 0;
    font-family: var(--font-mono);
    font-size: 0.76rem;
  }
  .bf-ht-out {
    margin: 0;
    padding: var(--space-2);
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-code-bg);
    color: var(--color-text-primary);
    font-family: var(--font-mono);
    font-size: 0.74rem;
    max-height: 180px;
    overflow: auto;
    white-space: pre-wrap;
  }
</style>

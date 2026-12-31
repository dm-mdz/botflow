<script lang="ts">
  import './settings_shared.css';
  import './proxy_pool.css';
  import './harness_install_card.css';
  import { untrack } from 'svelte';
  import { t } from '../../../lib/i18n/index.svelte';
  import { getVendorDisplayName } from '../../../lib/vendor_connection';
  import { callSettingsRpc } from '../../../bindings/actions/settings_rpc_actions';
  import { pushRouter, TOPICS } from '../../../bindings/actions/workbench_rpc_actions';
  import { catalogStore } from '../../../bindings/catalog.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { BrandLogo } from '../../common';
  import { formatTerminalOpenError } from '../../workbench';
  import HarnessEnvConflictFold from './HarnessEnvConflictFold.svelte';
  import HarnessTermPanel from './HarnessTermPanel.svelte';
  import {
    fetchEnvConflicts,
    fetchHarnessVersions,
    resolveHarnessRowAction,
    saveHarnessCustomPath,
    type EnvConflictRow,
    type HarnessCliRow,
    type HarnessRowAction,
  } from './network_helpers';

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
    const [hRes, eRes] = await Promise.allSettled([fetchHarnessVersions(force), fetchEnvConflicts()]);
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
      rows = updated.length > 0 ? updated : await fetchHarnessVersions(true);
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
      const openRes = await callSettingsRpc<{ term_id?: number | string }>('tool.term.open', {
        proj_id: projId,
        cols: 100,
        rows: 24,
      });
      const termId = Number(openRes?.term_id ?? 0);
      if (!termId) {
        throw new Error(
          action.kind === 'login' ? t('打开登录终端失败，请稍后重试') : t('打开安装终端失败，请稍后重试'),
        );
      }
      activeTermId = termId;
      activeTermVendor = vendor;
      unsubTerm = pushRouter.onTopic(TOPICS.TOPIC_TERM_STREAM, (payload) => {
        if (Number(payload.term_id ?? 0) !== termId) return;
        const chunk = String(payload.data ?? payload.chunk ?? '');
        if (chunk) termOutput = `${termOutput}${chunk}`.slice(-8000);
      });
      await callSettingsRpc('tool.term.write', { term_id: termId, data: `${action.command}\n` });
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
      const res = await callSettingsRpc<{ raw_ring?: string }>('tool.term.history', { term_id: activeTermId });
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
      await callSettingsRpc('tool.term.close', { term_id: closingId });
    } catch (err) {
      termErr = err instanceof Error ? err.message : t('关闭终端失败');
    }
  }
</script>

<div class="bf-st-stack" data-testid="harness-install-card">
  <div class="bf-st-card">
    <div class="bf-st-row">
      <div>
        <span class="bf-st-card-title">{t('本地 AI 引擎与安装')}</span>
        <span class="bf-st-sub">
          {busy ? t('正在检测本地 AI 引擎…') : t('检测本机已安装的本地 AI 引擎与版本')}
        </span>
      </div>
      <button type="button" class="bf-st-pri" data-testid="harness-reprobe-btn" disabled={busy} onclick={() => void probeAll(true)}>
        {busy ? t('检测中…') : t('重新检测')}
      </button>
    </div>

    {#if harnessErr}
      <p class="bf-st-err" role="alert" data-testid="harness-diag-error">{harnessErr}</p>
    {/if}

    {#if !loaded && busy}
      <p class="bf-pp-empty">{t('正在检测本地 AI 引擎…')}</p>
    {:else if loaded && rows.length === 0 && !harnessErr}
      <p class="bf-pp-empty" data-testid="harness-empty-state">{t('未检测到可用的本地 AI 引擎。')}</p>
    {:else if rows.length > 0}
      <div class="bf-pp-list" data-testid="harness-list">
        {#each rows as row (row.vendor)}
          {@const rowAction = resolveHarnessRowAction(row)}
          <details class="bf-st-fold bf-ht-row" data-testid="harness-row-{row.vendor}">
            <summary class="bf-st-fold-sum bf-ht-row-sum">
              <div class="bf-ht-row-main">
                <BrandLogo brand={row.vendor} size={15} />
                <span class="bf-ht-name">{getVendorDisplayName(row.vendor)}</span>
                <span class="bf-pp-badge {statusBadgeClass(row.status)}" data-status={row.status}>{statusLabel(row.status)}</span>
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
                    onclick={(ev) => { ev.preventDefault(); ev.stopPropagation(); void handleStartTermAction(row.vendor, rowAction); }}
                  >
                    {rowAction.kind === 'login' ? t('终端登录') : row.status === 'outdated' ? t('一键升级') : t('一键安装')}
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
                  <span>{t('兼容范围：{range}', { range: `${row.expectedMin}${row.maxMajor !== null ? ` ~ ${row.maxMajor}.x` : '+'}` })}</span>
                {/if}
                {#if row.cliExeName}
                  <span>{t('原厂引擎：{name}（{status}）', { name: row.cliExeName, status: row.cliStatus || 'unknown' })}</span>
                {/if}
              </div>
              {#if row.customPath || row.exePath || row.cliExePath}
                <div class="bf-pp-meta bf-st-mono">
                  {#if row.customPath}<span data-testid="harness-custom-path-val-{row.vendor}">{t('可执行路径：{path}', { path: row.customPath })}</span>{/if}
                  {#if row.exePath}<span>{t('桥接路径：{path}', { path: row.exePath })}</span>{/if}
                  {#if row.cliExePath}<span>{t('引擎路径：{path}', { path: row.cliExePath })}</span>{/if}
                </div>
              {/if}
              {#if row.hint}<span class="bf-st-sub">{row.hint}</span>{/if}
              <div class="bf-pp-acts">
                <button type="button" class="bf-st-sec bf-ht-sm-btn" data-testid="harness-custom-path-toggle-{row.vendor}" disabled={pathSavingVendor === row.vendor} onclick={() => openCustomPathEditor(row)}>
                  {editingVendor === row.vendor ? t('收起路径') : t('可执行路径')}
                </button>
              </div>
              {#if editingVendor === row.vendor}
                <div class="bf-ht-path-row" data-testid="harness-custom-path-editor-{row.vendor}">
                  <input type="text" class="bf-st-in bf-ht-path-in" data-testid="harness-custom-path-input-{row.vendor}" placeholder={t('输入可执行文件绝对路径（留空则清除）')} bind:value={customPathDraft} />
                  <button type="button" class="bf-st-pri" data-testid="harness-custom-path-save-{row.vendor}" disabled={pathSavingVendor === row.vendor} onclick={() => void handleSaveCustomPath(row.vendor, customPathDraft)}>
                    {pathSavingVendor === row.vendor ? t('保存中…') : t('保存')}
                  </button>
                  {#if row.customPath || customPathDraft.trim()}
                    <button type="button" class="bf-st-sec" data-testid="harness-custom-path-clear-{row.vendor}" disabled={pathSavingVendor === row.vendor} onclick={() => void handleSaveCustomPath(row.vendor, '')}>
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

  <HarnessEnvConflictFold {conflicts} {envErr} {loaded} />
  <HarnessTermPanel
    {activeTermId}
    {activeTermVendor}
    {activeTermMode}
    {termOutput}
    {termErr}
    {termBusy}
    onRefreshHistory={() => void handleRefreshHistory()}
    onCloseTerm={() => void handleCloseTerm()}
  />
</div>

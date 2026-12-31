<script lang="ts">
  import './settings_shared.css';
  import { t } from '../../../lib/i18n/index.svelte';
import { callSettingsRpc } from '../../../bindings/actions/settings_rpc_actions';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import ClusterPrimaryDevicesCard from './ClusterPrimaryDevicesCard.svelte';
  import StorageLocalCards from './StorageLocalCards.svelte';
  import StorageSyncSubTab from './StorageSyncSubTab.svelte';
  import {
    extractImportBasename,
    formatImportExtraSummary,
    normalizeImportReport,
    parseLegacyImportPayload,
    type ImportReport,
  } from './storage_import_helpers';

  const CHAT_IMPORT_TIMEOUT_MS = 180_000;

  interface Props {
    onNavigateSection?: (sec: 'usage' | 'files') => void;
  }

  let { onNavigateSection: _onNavigateSection }: Props = $props();
  let importing = $state(false);
  let importErr = $state<string | null>(null);
  let importReport = $state<ImportReport | null>(null);
  const controlOnly = $derived(isControlOnlyHost());
  const importExtraSummary = $derived(formatImportExtraSummary(importReport?.imported));

  function formatReportSummary(report: ImportReport): string {
    const base = t(
      '导入完成：项目 {projects} · Bot {bots} · 会话 {convs} · 消息 {msgs} · 跳过重复 {skipped}',
      {
        projects: report.imported?.projects ?? 0,
        bots: report.imported?.bots ?? 0,
        convs: report.imported?.convs ?? 0,
        msgs: report.imported?.msgs ?? 0,
        skipped: report.skipped_duplicates ?? 0,
      },
    );
    const extra = formatImportExtraSummary(report.imported);
    return extra ? `${base} · ${extra}` : base;
  }

  async function runImportPayload(rawJson: string, pathLabel: string): Promise<string | null> {
    if (importing) return null;
    const parsed = parseLegacyImportPayload(rawJson, pathLabel);
    if (!parsed.ok) {
      importErr = parsed.error;
      return null;
    }
    const trimmedPath = pathLabel.trim();
    importing = true;
    importErr = null;
    importReport = null;
    try {
      const res = await callSettingsRpc<Record<string, unknown>>(
        'chat.import',
        {
          source_key: parsed.sourceKey,
          source_tag: parsed.sourceKey,
          project_memory_target: 'global',
          ...(trimmedPath ? { source_path: trimmedPath } : {}),
          data: parsed.data,
          payload_json: JSON.stringify(parsed.data),
        },
        { timeoutMs: CHAT_IMPORT_TIMEOUT_MS },
      );
      const normalized = normalizeImportReport(res);
      importReport = normalized;
      await workspaceStore.loadSnapshot().catch(() => undefined);
      return formatReportSummary(normalized);
    } catch (err) {
      importErr = err instanceof Error ? err.message : t('数据导入失败');
      return null;
    } finally {
      importing = false;
    }
  }

  async function runImportFilePath(srcPath: string): Promise<string | null> {
    if (importing) return null;
    const trimmedPath = srcPath.trim();
    if (!trimmedPath) return null;
    const sourceTag = extractImportBasename(trimmedPath);
    importing = true;
    importErr = null;
    importReport = null;
    try {
      const res = await callSettingsRpc<Record<string, unknown>>(
        'chat.import',
        {
          source_key: sourceTag,
          source_tag: sourceTag,
          src_path: trimmedPath,
        },
        { timeoutMs: CHAT_IMPORT_TIMEOUT_MS },
      );
      const normalized = normalizeImportReport(res);
      importReport = normalized;
      await workspaceStore.loadSnapshot().catch(() => undefined);
      return formatReportSummary(normalized);
    } catch (err) {
      importErr = err instanceof Error ? err.message : t('数据导入失败');
      return null;
    } finally {
      importing = false;
    }
  }

  function handleOneClickImport(text: string, filename: string): Promise<string | null> {
    return runImportPayload(text, filename);
  }
</script>

<div class="bf-st-stack" data-testid="storage-import-pane">
  <ClusterPrimaryDevicesCard />
  <StorageLocalCards
    onRestoreBackupJson={controlOnly ? undefined : handleOneClickImport}
    onRestoreBackupPath={controlOnly ? undefined : runImportFilePath}
  />
  <StorageSyncSubTab />

  {#if !controlOnly && importErr}
    <p class="bf-st-err" role="alert" data-testid="import-error">{importErr}</p>
  {/if}
  {#if !controlOnly && importReport}
    <div class="bf-rep" role="status" data-testid="import-report">
      <div>
        {t(
          '导入完成：项目 {projects} · Bot {bots} · 会话 {convs} · 消息 {msgs} · 跳过重复 {skipped}',
          {
            projects: importReport.imported?.projects ?? 0,
            bots: importReport.imported?.bots ?? 0,
            convs: importReport.imported?.convs ?? 0,
            msgs: importReport.imported?.msgs ?? 0,
            skipped: importReport.skipped_duplicates ?? 0,
          },
        )}
      </div>
      {#if importExtraSummary}
        <div data-testid="import-report-extra">{importExtraSummary}</div>
      {/if}
      {#if importReport.backup_path}
        <div class="bf-st-mono">
          {t('导入前自动备份：{path}', { path: importReport.backup_path })}
        </div>
      {/if}
      {#if importReport.needs_reenter_secrets?.length}
        <div>
          {t('需重新填写密钥：{items}', {
            items: importReport.needs_reenter_secrets.join(', '),
          })}
        </div>
      {/if}
    </div>
  {/if}
</div>

<style>
  .bf-rep {
    display: flex;
    flex-direction: column;
    gap: 4px;
    padding: var(--space-2) var(--space-3);
    border-radius: var(--radius-sm);
    background: var(--color-success-subtle);
    color: var(--color-success);
    font-size: var(--bf-st-fs-body, 0.8125rem);
  }
</style>

<script lang="ts">
  import './settings-shared.css';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { rpcClient } from '../../rpc/client';
  import { hostBridge, isControlOnlyHost } from '../../rpc/host_bridge';
  import { chatStore } from '../../stores/chat.svelte';
  import { draftsStore } from '../../stores/drafts.svelte';
  import { prefsStore } from '../../stores/prefs.svelte';
  import { workspaceStore, type ProjectItem } from '../../stores/workspace.svelte';
  import { triggerJsonDownload } from './bot-exec-helpers';
  import * as sth from './storage-import-helpers';

  interface Props {
    onRestoreBackupJson?: (jsonText: string, filename: string) => void | Promise<string | null | void>;
    onRestoreBackupPath?: (srcPath: string) => void | Promise<string | null | void>;
  }

  let { onRestoreBackupJson, onRestoreBackupPath }: Props = $props();
  let msgMgrOpen = $state(false);
  let draftMgrOpen = $state(false);
  let feedback = $state<string | null>(null);
  let backupFileEl: HTMLInputElement | undefined = $state();
  let storageInfo = $state<sth.ResolvedStorageDirState | null>(null);

  const controlOnly = $derived(isControlOnlyHost());
  const allMsgs = $derived(Object.values(chatStore.messagesByConv).flat());
  const msgCount = $derived(allMsgs.length);
  const draftEntries = $derived(draftsStore.entries());
  const archivedProjects = $derived(workspaceStore.projects.filter((p) => p.archived));
  const resolvedStorageDir = $derived(storageInfo?.activeDataDir || prefsStore.storageDir || './data');

  $effect(() => {
    if (controlOnly) return;
    let alive = true;
    void sth.fetchStorageDirInfo().then((info) => {
      if (alive && info) storageInfo = info;
    });
    return () => {
      alive = false;
    };
  });

  async function runStorageAction(
    action: () => Promise<{ info: sth.ResolvedStorageDirState | null; feedback: string | null }>,
    fallbackMsg: string,
  ): Promise<void> {
    feedback = null;
    try {
      const res = await action();
      storageInfo = res.info;
      if (res.feedback) feedback = res.feedback;
    } catch (err) {
      feedback = err instanceof Error ? err.message : fallbackMsg;
    }
  }

  const handleOpenStorageDir = (): Promise<void> =>
    runStorageAction(() => sth.openResolvedStorageDir(storageInfo), t('打开数据目录失败'));
  const handleChangeStorageDir = (): Promise<void> =>
    runStorageAction(() => sth.changeStorageDir(storageInfo), t('打开目录选择器失败'));
  const handleResetStorageDir = (): Promise<void> =>
    runStorageAction(() => sth.resetStorageDirPref(storageInfo), t('打开目录选择器失败'));

  function handleClearMessages(): void {
    const prev = allMsgs.length;
    chatStore.messagesByConv = {};
    feedback =
      prev > 0
        ? t('已清理本地视图缓存中的 {count} 条消息', { count: prev })
        : t('当前无可清理的消息缓存');
  }

  function handleClearDraft(convId: number): void {
    draftsStore.clear(convId);
    feedback = t('已清理会话 #{id} 的未发送草稿', { id: convId });
  }

  function handleClearAllDrafts(): void {
    const prev = draftsStore.clearAll();
    feedback =
      prev > 0 ? t('已清空全部 {count} 份未发送草稿', { count: prev }) : t('当前无未发送草稿');
  }

  async function handleRestoreProject(proj: ProjectItem): Promise<void> {
    try {
      await workspaceStore.archiveProject(proj.id, false);
      feedback = t('已恢复归档项目「{name}」', { name: proj.name });
    } catch {
      feedback = t('恢复项目「{name}」失败', { name: proj.name });
    }
  }

  async function handleExportBackup(): Promise<void> {
    try {
      const res = await rpcClient.call<sth.ChatExportReply>('chat.export', {
        redact_secrets: true,
        include_archived: true,
      });
      const fullFb = sth.exportFullDbBackupPayload(res, triggerJsonDownload);
      if (fullFb) {
        feedback = fullFb;
        return;
      }
    } catch {
      // fallback to client snapshot export when core is offline
    }
    feedback = sth.exportLocalBackupSnapshot(
      {
        projects: workspaceStore.projects,
        bots: workspaceStore.bots,
        convs: chatStore.conversations,
        msgs: allMsgs,
      },
      triggerJsonDownload,
    );
  }

  async function handlePickBackup(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const file = input.files?.[0];
    input.value = '';
    if (!file) return;
    try {
      const rawText = await sth.readFileAsText(file);
      feedback = t('已选择「{name}」，正在自动去重导入…', { name: file.name });
      if (onRestoreBackupJson) {
        const resultMsg = await onRestoreBackupJson(rawText, file.name);
        feedback = typeof resultMsg === 'string' && resultMsg.trim() ? resultMsg : null;
      }
    } catch (err) {
      feedback = err instanceof Error ? err.message : t('读取备份文件失败');
    }
  }

  async function handleClickImportBtn(): Promise<void> {
    if (
      onRestoreBackupPath &&
      typeof window !== 'undefined' &&
      typeof window.bfHost?.openFileDialog === 'function'
    ) {
      try {
        const paths = await hostBridge.openFileDialog({ multiple: false, accept: ['.json'] });
        const chosen = paths[0]?.trim();
        if (!chosen) return;
        feedback = t('已选择「{name}」，正在自动去重导入…', {
          name: sth.extractImportBasename(chosen),
        });
        const resultMsg = await onRestoreBackupPath(chosen);
        feedback = typeof resultMsg === 'string' && resultMsg.trim() ? resultMsg : null;
      } catch (err) {
        feedback = err instanceof Error ? err.message : t('读取备份文件失败');
      }
      return;
    }
    backupFileEl?.click();
  }
</script>

<section class="bf-st-card" data-testid="storage-local-card">
  <h4 class="bf-st-card-h">
    {controlOnly ? (isEn() ? 'View Cache & Drafts' : '视图缓存与草稿') : t('本地存储')}
  </h4>

  {#if controlOnly}
    <div class="bf-st-row" data-testid="storage-control-only-notice">
      <div class="bf-st-meta">
        <span class="bf-st-lbl">
          {isEn() ? 'Hosted on Primary SQLite' : '主电脑 SQLite 托管'}
        </span>
        <span class="bf-st-sub">
          {isEn()
            ? 'Source of truth lives in primary computer SQLite; control-only tablets keep only in-memory view cache and drafts.'
            : '数据真源托管在主电脑 SQLite，纯控制端仅保留内存视图缓存与草稿'}
        </span>
      </div>
    </div>
  {:else}
    <div class="bf-st-row">
      <div class="bf-st-meta">
        <span class="bf-st-lbl">{t('存储位置')}</span>
        <span class="bf-st-mono" data-testid="storage-dir-path">
          {storageInfo?.activeDataDir ? resolvedStorageDir : t(resolvedStorageDir)}
        </span>
        <span class="bf-st-sub">
          {#if storageInfo?.pendingRestart && storageInfo.configuredDataDir}
            {t('下次启动将切换至：{dir}（不会自动迁移已有文件）', {
              dir: storageInfo.configuredDataDir,
            })}
          {:else}
            {t('更改存储目录后将于下次重启 BotFlow 时生效（不会自动迁移已有文件）。')}
          {/if}
        </span>
      </div>
      <div class="bf-st-inline">
        <button
          type="button"
          class="bf-st-sec"
          data-testid="storage-open-dir-btn"
          onclick={() => void handleOpenStorageDir()}
        >
          {t('打开目录')}
        </button>
        <button
          type="button"
          class="bf-st-sec"
          data-testid="storage-change-dir-btn"
          onclick={() => void handleChangeStorageDir()}
        >
          {t('更换存储文件夹')}
        </button>
        {#if storageInfo?.configuredDataDir}
          <button
            type="button"
            class="bf-st-sec"
            data-testid="storage-reset-dir-btn"
            onclick={() => void handleResetStorageDir()}
          >
            {t('恢复默认')}
          </button>
        {/if}
      </div>
    </div>
  {/if}

  <div class="bf-st-row">
    <div class="bf-st-meta">
      <span class="bf-st-lbl">{t('已保存消息')}</span>
      <span class="bf-st-sub">{t('{count} 条', { count: msgCount })}</span>
    </div>
    <button type="button" class="bf-st-sec" onclick={() => (msgMgrOpen = !msgMgrOpen)}>
      {msgMgrOpen ? t('收起管理') : t('管理消息')}
    </button>
  </div>
  {#if msgMgrOpen}
    <div class="bf-st-item">
      <span class="bf-st-sub">
        {t('当前页面缓存共 {count} 条消息（不会删除本地已保存的历史记录）。', { count: msgCount })}
      </span>
      <button type="button" class="bf-st-danger" onclick={handleClearMessages}>
        {t('清理本地消息缓存')}
      </button>
    </div>
  {/if}

  <div class="bf-st-row">
    <div class="bf-st-meta">
      <span class="bf-st-lbl">{t('未发送草稿')}</span>
      <span class="bf-st-sub">{t('{count} 份', { count: draftEntries.length })}</span>
    </div>
    <button type="button" class="bf-st-sec" onclick={() => (draftMgrOpen = !draftMgrOpen)}>
      {draftMgrOpen ? t('收起管理') : t('管理草稿')}
    </button>
  </div>
  {#if draftMgrOpen}
    <div class="bf-st-col bf-panel">
      {#if draftEntries.length === 0}
        <span class="bf-st-sub">{t('当前没有未发送草稿。')}</span>
      {:else}
        {#each draftEntries as entry (entry.convId)}
          <div class="bf-st-row">
            <span class="bf-st-sub">
              {t('会话 #{id}：{text}', {
                id: entry.convId,
                text: entry.draft.text.slice(0, 32) || t('（附件草稿）'),
              })}
            </span>
            <button type="button" class="bf-st-sec" onclick={() => handleClearDraft(entry.convId)}>
              {t('删除')}
            </button>
          </div>
        {/each}
        <button type="button" class="bf-st-danger" onclick={handleClearAllDrafts}>
          {t('清空全部草稿')}
        </button>
      {/if}
    </div>
  {/if}
</section>

<section class="bf-st-card" data-testid="storage-backup-card">
  <h4 class="bf-st-card-h">{t('归档与备份')}</h4>

  <details class="bf-panel">
    <summary class="bf-st-sum">
      <span class="bf-st-lbl">{t('已归档项目')}</span>
      <span class="bf-st-sub">{t('{count} 个', { count: archivedProjects.length })}</span>
    </summary>
    {#if archivedProjects.length === 0}
      <p class="bf-st-sub bf-mt">{t('暂无已归档项目。')}</p>
    {:else}
      <ul class="bf-st-list bf-mt">
        {#each archivedProjects as proj (proj.id)}
          <li class="bf-st-row">
            <span class="bf-st-lbl">{proj.name}</span>
            <button type="button" class="bf-st-sec" onclick={() => void handleRestoreProject(proj)}>
              {t('恢复项目')}
            </button>
          </li>
        {/each}
      </ul>
    {/if}
  </details>

  {#if !controlOnly}
    <div class="bf-st-row">
      <div class="bf-st-meta">
        <span class="bf-st-lbl">{t('备份与一键导入')}</span>
        <span class="bf-st-sub">
          {t('导出完整 JSON 备份包，或直接选择备份 / 旧版数据文件自动去重恢复')}
        </span>
      </div>
      <div class="bf-st-inline">
        <button
          type="button"
          class="bf-st-sec"
          data-testid="storage-export-backup-btn"
          onclick={() => void handleExportBackup()}
        >
          {t('导出备份')}
        </button>
        <input
          bind:this={backupFileEl}
          type="file"
          accept=".json,application/json"
          class="bf-st-hidden"
          data-testid="import-file-input"
          onchange={(ev) => void handlePickBackup(ev)}
        />
        <button
          type="button"
          class="bf-st-pri"
          data-testid="storage-import-backup-btn"
          onclick={() => void handleClickImportBtn()}
        >
          {t('导入备份 / 旧版数据')}
        </button>
      </div>
    </div>
  {/if}

  {#if feedback}<p class="bf-st-fb" role="status">{feedback}</p>{/if}
</section>

<style>
  .bf-panel {
    padding: var(--space-2) var(--space-3);
    border-radius: var(--radius-sm);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
  }
  .bf-mt {
    margin-top: var(--space-2);
  }
</style>

<script lang="ts">
  import uiPkg from '../../../../package.json';
  import { onDestroy } from 'svelte';
  import { clientDiagRing, formatDiagEntry } from '../../../lib/client_diag_ring';
  import { copyTextToClipboard } from '../../../lib/clipboard';
  import { t } from '../../../lib/i18n/index.svelte';
  import { getHostPlatform, isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { connStore } from '../../../bindings/conn.svelte';
  import { UiIcon } from '../../common';

  let expanded = $state(false);
  let stats = $state(clientDiagRing.getStats());
  let previewLines = $state<string[]>([]);
  let copied = $state(false);
  let notice = $state('');
  let manualCopyText = $state('');
  let feedbackTimer: ReturnType<typeof setTimeout> | null = null;

  function refreshSnapshot(): void {
    stats = clientDiagRing.getStats();
    const entries = clientDiagRing.snapshot(false);
    previewLines = entries.slice(-8).map(formatDiagEntry);
  }

  function buildReport(): string {
    const client = getHostPlatform() || (isControlOnlyHost() ? 'mobile' : 'desktop');
    const report = clientDiagRing.formatTextReport({
      client,
      appVer: uiPkg.version || '3.1.0',
      proto: 2,
      conn: connStore.status,
      reconnects: connStore.reconnectCount,
    });
    refreshSnapshot();
    return report;
  }

  function setTransientNotice(msg: string, markCopied: boolean): void {
    if (feedbackTimer !== null) clearTimeout(feedbackTimer);
    copied = markCopied;
    notice = msg;
    feedbackTimer = setTimeout(() => {
      copied = false;
      notice = '';
      feedbackTimer = null;
    }, 2000);
  }

  function formatStamp(d: Date): string {
    const p = (n: number) => String(n).padStart(2, '0');
    return `${d.getFullYear()}${p(d.getMonth() + 1)}${p(d.getDate())}-${p(d.getHours())}${p(d.getMinutes())}${p(d.getSeconds())}`;
  }

  async function handleCopy(): Promise<void> {
    const report = buildReport();
    const ok = await copyTextToClipboard(report);
    if (ok) {
      manualCopyText = '';
      setTransientNotice(t('已复制诊断摘要'), true);
    } else {
      manualCopyText = report;
      setTransientNotice(t('请手动全选复制'), false);
    }
  }

  async function handleExport(): Promise<void> {
    const report = buildReport();
    if (isControlOnlyHost()) {
      const ok = await copyTextToClipboard(report);
      if (ok) {
        manualCopyText = '';
        setTransientNotice(t('已复制诊断摘要，可直接粘贴发送'), true);
      } else {
        manualCopyText = report;
        setTransientNotice(t('请手动全选复制'), false);
      }
      return;
    }
    const blob = new Blob([`\uFEFF${report}`], { type: 'text/plain;charset=utf-8' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = `botflow-client-diag-${formatStamp(new Date())}.log`;
    document.body.appendChild(a);
    try {
      a.click();
    } finally {
      document.body.removeChild(a);
      setTimeout(() => URL.revokeObjectURL(url), 1000);
    }
    setTransientNotice(t('已导出诊断文件'), false);
  }

  function handleClear(): void {
    clientDiagRing.clear();
    manualCopyText = '';
    refreshSnapshot();
    setTransientNotice(t('已清空诊断缓冲'), false);
  }

  onDestroy(() => {
    if (feedbackTimer !== null) clearTimeout(feedbackTimer);
  });
</script>

<section class="bf-st-card" data-testid="client-diag-card">
  <details
    class="bf-st-fold"
    bind:open={expanded}
    ontoggle={(ev) => {
      const isOpen = (ev.currentTarget as HTMLDetailsElement).open;
      expanded = isOpen;
      if (isOpen) refreshSnapshot();
    }}
  >
    <summary class="bf-st-fold-sum">
      <span class="bf-diag-sum-left">
        <UiIcon name="activity" size={14} />
        <span class="bf-st-card-h">{t('运行诊断摘要')}</span>
      </span>
      <span class="bf-st-fold-hint" data-testid="diag-count-hint">
        {t('当前缓冲')} {stats.count}/{stats.capacity}
      </span>
    </summary>

    <div class="bf-diag-body">
      <p class="bf-st-hint">
        {t('仅内存保留最近 200 条诊断（不写盘、无敏感正文）')}
      </p>

      <div class="bf-diag-actions">
        <button
          type="button"
          class="bf-st-sec bf-diag-btn"
          data-testid="diag-copy-btn"
          aria-label={t('一键复制摘要')}
          onclick={() => void handleCopy()}
        >
          <UiIcon name={copied ? 'check' : 'copy'} size={14} />
          <span>{copied ? t('已复制') : t('一键复制摘要')}</span>
        </button>

        <button
          type="button"
          class="bf-st-sec bf-diag-btn"
          data-testid="diag-export-btn"
          aria-label={t('导出诊断文件')}
          onclick={() => void handleExport()}
        >
          <UiIcon name="download" size={14} />
          <span>{t('导出诊断文件')}</span>
        </button>

        <button
          type="button"
          class="bf-st-sec bf-diag-btn"
          data-testid="diag-clear-btn"
          aria-label={t('清空缓冲')}
          onclick={handleClear}
        >
          <UiIcon name="trash" size={14} />
          <span>{t('清空缓冲')}</span>
        </button>
      </div>

      {#if notice}
        <p class="bf-diag-notice" role="status" data-testid="diag-notice">{notice}</p>
      {/if}

      {#if manualCopyText}
        <textarea
          class="bf-diag-manual"
          readonly
          rows="5"
          aria-label={t('手动复制诊断摘要')}
          data-testid="diag-manual-copy-box"
          value={manualCopyText}
          onclick={(e) => (e.currentTarget as HTMLTextAreaElement).select()}
        ></textarea>
      {/if}

      <pre class="bf-diag-pre" data-testid="diag-preview">{previewLines.length > 0 ? previewLines.join('\n') : t('暂无诊断记录')}</pre>
    </div>
  </details>
</section>

<style>
  .bf-diag-sum-left {
    display: inline-flex;
    align-items: center;
    gap: 6px;
  }
  .bf-diag-body {
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
    margin-top: var(--space-3);
    padding-top: var(--space-2);
    border-top: 1px solid var(--color-border-subtle);
  }
  .bf-diag-actions {
    display: flex;
    flex-wrap: wrap;
    gap: var(--space-2);
  }
  .bf-diag-btn {
    display: inline-flex;
    align-items: center;
    gap: 6px;
  }
  .bf-diag-notice {
    margin: 0;
    font-size: var(--bf-st-fs-caption, 0.75rem);
    color: var(--color-accent);
  }
  .bf-diag-manual {
    width: 100%;
    padding: 8px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-strong);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-family: var(--font-mono);
    font-size: var(--bf-st-fs-caption, 0.75rem);
    resize: vertical;
  }
  .bf-diag-pre {
    margin: 0;
    padding: 8px 10px;
    max-height: 140px;
    overflow: auto;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card);
    color: var(--color-text-secondary);
    font-family: var(--font-mono);
    font-size: var(--bf-st-fs-caption, 0.75rem);
    line-height: 1.45;
    white-space: pre;
  }
</style>

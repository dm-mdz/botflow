<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import UiIcon from '../common/UiIcon.svelte';

  interface Props {
    open: boolean;
    handoffSummary: boolean;
    botPaused: boolean;
    onToggleHandoff: (next: boolean) => void;
    onTriggerHandoff?: () => void;
    onLoadFullHistory: () => void;
    onAttachTerminal: () => void;
    onTogglePauseBot: () => void;
    onCopyTranscript: () => void;
    onExportMarkdown?: () => void;
    onExportHtml?: () => void;
    onClearDraft: () => void;
  }

  let {
    open,
    handoffSummary,
    botPaused,
    onToggleHandoff,
    onTriggerHandoff,
    onLoadFullHistory,
    onAttachTerminal,
    onTogglePauseBot,
    onCopyTranscript,
    onExportMarkdown,
    onExportHtml,
    onClearDraft,
  }: Props = $props();
</script>

{#if open}
  <div class="bf-more" role="menu" aria-label={t('对话更多操作')} data-testid="chat-more-menu">
    <label class="bf-item bf-toggle">
      <span class="bf-it-l"><UiIcon name="sparkles" size={14} /><span>{t('交接摘要')}</span></span>
      <input
        type="checkbox"
        checked={handoffSummary}
        onchange={(e) => onToggleHandoff((e.currentTarget as HTMLInputElement).checked)}
      />
    </label>

    <button
      type="button"
      role="menuitem"
      class="bf-item"
      data-testid="chat-handoff-trigger-btn"
      onclick={() => onTriggerHandoff?.()}
    >
      <span class="bf-it-l"><UiIcon name="refresh" size={14} /><span>{t('无感换新会话')}</span></span>
    </button>

    <button type="button" role="menuitem" class="bf-item" onclick={onLoadFullHistory}>
      <span class="bf-it-l"><UiIcon name="clock" size={14} /><span>{t('查看完整历史')}</span></span>
    </button>
    <button type="button" role="menuitem" class="bf-item" onclick={onAttachTerminal}>
      <span class="bf-it-l"
        ><UiIcon name="terminal" size={14} /><span>{t('接入终端会话')}</span></span
      >
    </button>
    <button type="button" role="menuitem" class="bf-item" onclick={onTogglePauseBot}>
      <span class="bf-it-l">
        <UiIcon name={botPaused ? 'play' : 'pause'} size={14} />
        <span>{botPaused ? t('恢复这个 Bot') : t('暂停这个 Bot…')}</span>
      </span>
    </button>

    <div class="bf-div" role="separator"></div>

    <button type="button" role="menuitem" class="bf-item" onclick={onCopyTranscript}>
      <span class="bf-it-l"><UiIcon name="copy" size={14} /><span>{t('复制对话内容')}</span></span>
    </button>
    <button
      type="button"
      role="menuitem"
      class="bf-item"
      data-testid="chat-export-md-btn"
      onclick={() => onExportMarkdown?.()}
    >
      <span class="bf-it-l"><UiIcon name="file-text" size={14} /><span>{t('导出 Markdown')}</span></span>
    </button>
    <button
      type="button"
      role="menuitem"
      class="bf-item"
      data-testid="chat-export-html-btn"
      onclick={() => onExportHtml?.()}
    >
      <span class="bf-it-l"><UiIcon name="file-code" size={14} /><span>{t('导出 HTML')}</span></span>
    </button>
    <button type="button" role="menuitem" class="bf-item is-warn" onclick={onClearDraft}>
      <span class="bf-it-l"><UiIcon name="trash" size={14} /><span>{t('清空草稿')}</span></span>
    </button>

    <div class="bf-foot-hint">{t('重命名、删除 Bot 请在左侧列表右键')}</div>
  </div>
{/if}

<style>
  .bf-more {
    position: absolute;
    right: 0;
    top: calc(100% + 6px);
    width: 224px;
    z-index: var(--z-popover);
    padding: 5px;
    border-radius: var(--radius-lg);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    box-shadow: var(--shadow-float);
    display: flex;
    flex-direction: column;
    gap: 2px;
  }
  .bf-item {
    width: 100%;
    padding: 7px 10px;
    border: none;
    border-radius: var(--radius-sm);
    background: transparent;
    color: var(--color-text-primary);
    font-size: 0.82rem;
    text-align: left;
    display: flex;
    align-items: center;
    justify-content: space-between;
    cursor: pointer;
  }
  .bf-it-l {
    display: inline-flex;
    align-items: center;
    gap: 9px;
  }
  .bf-item:hover {
    background: var(--color-surface-hover);
  }
  .bf-item.is-warn {
    color: var(--color-warning);
  }
  .bf-toggle input {
    accent-color: var(--color-accent);
    cursor: pointer;
  }
  .bf-div {
    height: 1px;
    background: var(--color-border-subtle);
    margin: 4px 6px;
  }
  .bf-foot-hint {
    padding: 6px 10px 4px;
    border-top: 1px solid var(--color-border-subtle);
    margin-top: 2px;
    font-size: 0.7rem;
    color: var(--color-text-muted);
    line-height: 1.4;
  }
</style>

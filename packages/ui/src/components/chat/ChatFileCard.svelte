<script lang="ts">
  import './chat_file_card.css';
  import { resolveFileCardMeta } from '../../lib/file_types';
  import { isEn } from '../../lib/i18n/index.svelte';
  import { UiIcon } from '../common';
  import { attachmentKindIcon, formatAttachmentSize, type MsgAttachmentView } from './composer_attachments';

  interface Props {
    att: MsgAttachmentView;
    downloading?: boolean;
    canPreview?: boolean;
    canDownload?: boolean;
    canOpenLocal?: boolean;
    onPreview: (att: MsgAttachmentView) => void;
    onDownload: (att: MsgAttachmentView, ev: MouseEvent) => void;
    onOpenLocal?: (att: MsgAttachmentView, ev: MouseEvent) => void;
  }

  let {
    att, downloading = false, canPreview = false,
    canDownload = false, canOpenLocal = false, onPreview, onDownload, onOpenLocal,
  }: Props = $props();

  const meta = $derived(resolveFileCardMeta(att.name, att.mime));
  const sizeText = $derived(formatAttachmentSize(att.size));
  const subLabel = $derived(sizeText || meta.extBadge);
  const iconName = $derived(attachmentKindIcon(att.kind, att.mime, att.name));
</script>

{#snippet cardContent()}
  <span class="bf-fc-doc" aria-hidden="true">
    <svg class="bf-fc-doc-svg" viewBox="0 0 36 40" fill="none" aria-hidden="true">
      <path d="M5 0h19l12 12v23a5 5 0 0 1-5 5H5a5 5 0 0 1-5-5V5a5 5 0 0 1 5-5Z" fill="currentColor" />
      <path d="M24 0l12 12h-8a4 4 0 0 1-4-4V0Z" fill="var(--color-text-inverse)" fill-opacity="0.34" />
    </svg>
    <span class="bf-fc-doc-glyph">
      {#if meta.glyph}
        {meta.glyph}
      {:else}
        <UiIcon name={iconName} size={16} />
      {/if}
    </span>
  </span>
  <span class="bf-fc-meta">
    <span class="bf-fc-name bf-msg-att-name">{att.name}</span>
    <span class="bf-fc-sub"><span>{subLabel}</span></span>
  </span>
{/snippet}

<div class="bf-fc" class:is-clickable={canPreview} data-file-tone={meta.tone} data-testid="chat-file-card-{att.id}">
  {#if canPreview}
    <button
      type="button"
      class="bf-fc-main"
      title={att.path ?? att.name}
      data-testid="msg-att-preview-{att.id}"
      onclick={() => onPreview(att)}
    >
      {@render cardContent()}
    </button>
  {:else}
    <div class="bf-fc-main" title={att.name}>{@render cardContent()}</div>
  {/if}

  {#if canDownload || canOpenLocal}
    <div class="bf-fc-acts">
      {#if canOpenLocal && onOpenLocal}
        <button
          type="button"
          class="bf-fc-act"
          aria-label={isEn() ? `Open ${att.name} in OS` : `用系统程序打开 ${att.name}`}
          title={isEn() ? 'Open in OS' : '用系统程序打开'}
          data-testid="msg-att-open-os-{att.id}"
          onclick={(ev) => onOpenLocal(att, ev)}
        >
          <UiIcon name="arrow-up-right" size={15} />
        </button>
      {/if}
      {#if canDownload}
        <button
          type="button"
          class="bf-fc-act"
          aria-label={isEn() ? `Download ${att.name}` : `下载保存 ${att.name}`}
          title={isEn() ? 'Download' : '下载保存'}
          data-testid="attachment-download-btn"
          data-att-id={att.id}
          disabled={downloading}
          onclick={(ev) => onDownload(att, ev)}
        >
          <span data-testid="msg-att-download-{att.id}"><UiIcon name="download" size={15} /></span>
        </button>
      {/if}
    </div>
  {/if}
</div>

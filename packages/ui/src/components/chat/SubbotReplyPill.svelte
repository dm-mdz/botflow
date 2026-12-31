<script module lang="ts">
  import { SvelteMap } from 'svelte/reactivity';
  import { registerAccountPurgeHook } from '../../bindings/account_switch_purge';

  const subbotReplyOverrides = new SvelteMap<string, boolean>();

  export function clearSubbotReplyOverrides(): void {
    subbotReplyOverrides.clear();
  }
  registerAccountPurgeHook('subbot-reply-overrides', clearSubbotReplyOverrides);
</script>

<script lang="ts">
  import { isEn } from '../../lib/i18n/index.svelte';
  import { workspaceStore } from '../../bindings/workspace.svelte';
  import { BotAvatar, SafeMarkdown, UiIcon } from '../common';
  import type { ChatTimelineMsg } from './chat_timeline_merge';
  import type { ParsedSubbotReply } from './subbot_reply_parser';

  interface Props {
    msg: ChatTimelineMsg;
    parsed: ParsedSubbotReply;
    timeLabel?: string;
    projId?: number;
    onOpenExternal?: (url: string) => void;
    onOpenPreviewUrl?: (url: string, title?: string) => void;
    onOpenImage?: (img: { src: string; name: string }) => void;
  }

  let {
    msg,
    parsed,
    timeLabel = '',
    projId,
    onOpenExternal,
    onOpenPreviewUrl,
    onOpenImage,
  }: Props = $props();

  let localExpanded = $state(false);

  const overrideKey = $derived(msg.id > 0 ? String(msg.id) : msg.key);
  const expanded = $derived(overrideKey ? (subbotReplyOverrides.get(overrideKey) ?? false) : localExpanded);
  const sourceBot = $derived(
    parsed.sourceBotId ? (workspaceStore.getBotOrRetired(parsed.sourceBotId) ?? null) : null,
  );
  const displayName = $derived(
    parsed.subbotName !== 'SubBot' ? parsed.subbotName : (sourceBot?.name || parsed.subbotName),
  );

  function toggleExpanded(ev: MouseEvent): void {
    ev.stopPropagation();
    const next = !expanded;
    if (!overrideKey) {
      localExpanded = next;
      return;
    }
    if (!subbotReplyOverrides.has(overrideKey) && subbotReplyOverrides.size >= 500) {
      const oldest = subbotReplyOverrides.keys().next().value;
      if (oldest !== undefined) subbotReplyOverrides.delete(oldest);
    }
    subbotReplyOverrides.set(overrideKey, next);
  }
</script>

<div class="bf-srp-wrap" class:is-expanded={expanded} data-testid="subbot-reply-pill-{msg.id}">
  <button
    type="button"
    class="bf-srp-pill"
    aria-expanded={expanded}
    data-testid="subbot-reply-toggle-{msg.id}"
    onclick={toggleExpanded}
  >
    <span class="bf-srp-avatar">
      <BotAvatar
        botId={sourceBot?.id ?? parsed.sourceBotId}
        avatarJson={sourceBot?.avatarJson}
        name={displayName}
        size={16}
        animated={false}
        showStatus={false}
      />
    </span>
    <span class="bf-srp-name">{displayName}</span>
    <span class="bf-srp-tag">{isEn() ? 'Progress receipt' : '进展回执'}</span>
    {#if timeLabel}
      <span class="bf-srp-sep" aria-hidden="true">·</span>
      <span class="bf-srp-time">{timeLabel}</span>
    {/if}
    <span class="bf-srp-chev" class:is-open={expanded} aria-hidden="true">
      <UiIcon name="chevron-right" size={13} />
    </span>
  </button>

  {#if expanded}
    <div class="bf-srp-drawer" data-testid="subbot-reply-body-{msg.id}">
      <SafeMarkdown
        source={parsed.body}
        cacheKey={msg.key ? `${msg.key}:subbot` : undefined}
        streaming={false}
        projId={projId || undefined}
        convId={msg.convId}
        botId={parsed.sourceBotId}
        deviceId={sourceBot?.execDeviceId}
        {onOpenExternal}
        {onOpenPreviewUrl}
        {onOpenImage}
      />
    </div>
  {/if}
</div>

<style>
  .bf-srp-wrap { display: flex; flex-direction: column; align-items: flex-start; width: 100%; max-width: min(680px, 100%); }
  .bf-srp-pill { display: inline-flex; align-items: center; gap: 6px; min-height: 32px; max-width: 100%; padding: 5px 10px; border-radius: var(--radius-pill); border: 1px solid var(--color-border-subtle); background: var(--color-surface-elevated); color: var(--color-text-secondary); font-size: 0.75rem; line-height: 1.25; cursor: pointer; text-align: left; touch-action: manipulation; -webkit-tap-highlight-color: transparent; transition: border-color 0.14s ease, background-color 0.14s ease; }
  .bf-srp-pill:hover { border-color: var(--color-border-strong); background: var(--color-surface-card); }
  .bf-srp-avatar { display: inline-flex; align-items: center; flex-shrink: 0; }
  .bf-srp-name { font-weight: 600; color: var(--color-text-primary); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .bf-srp-tag { flex-shrink: 0; padding: 1px 6px; border-radius: var(--radius-pill); background: var(--color-accent-subtle); color: var(--color-accent); font-size: 0.68rem; font-weight: 600; }
  .bf-srp-sep { color: var(--color-text-muted); flex-shrink: 0; }
  .bf-srp-time { font-size: 0.69rem; color: var(--color-text-muted); flex-shrink: 0; font-variant-numeric: tabular-nums; }
  .bf-srp-chev { display: inline-flex; align-items: center; color: var(--color-text-muted); flex-shrink: 0; transition: transform 0.14s ease; }
  .bf-srp-chev.is-open { transform: rotate(90deg); }
  .bf-srp-drawer { width: 100%; margin-top: 6px; padding: 10px 12px; border-radius: var(--radius-md); border: 1px solid var(--color-border-subtle); background: var(--color-surface-card); font-size: 0.82rem; color: var(--color-text-primary); }
</style>

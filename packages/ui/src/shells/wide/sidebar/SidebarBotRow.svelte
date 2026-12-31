<script lang="ts">
  import { resolveBotStatusDisplay } from '../../../lib/bot_status';
  import { t } from '../../../lib/i18n/index.svelte';
  import { tasksStore } from '../../../bindings/tasks.svelte';
  import type { BotItem } from '../../../bindings/workspace.svelte';
  import { BotAvatar } from '../../../components/common';
  import { resolveSidebarRowStatus } from './sidebar_tree_model';

  interface Props {
    projId: number;
    bot: BotItem;
    mode: 'lead' | 'sub';
    isDirector?: boolean;
    unread: boolean;
    busySubCount?: number;
    onSelectBot: (projId: number, bot: BotItem) => void;
    onToggleActions?: (botId: number) => void;
    onOpenBotMenu: (ev: MouseEvent, projId: number, bot: BotItem, isPrimaryManager: boolean) => void;
  }

  let {
    projId,
    bot,
    mode,
    isDirector = false,
    unread,
    busySubCount = 0,
    onSelectBot,
    onToggleActions,
    onOpenBotMenu,
  }: Props = $props();

  const st = $derived(resolveBotStatusDisplay(bot));
  const meta = $derived(resolveSidebarRowStatus(bot, st));
  const paused = $derived(tasksStore.isScopePaused('bot', bot.id));
  const isLead = $derived(mode === 'lead');

  let lpTimer: ReturnType<typeof setTimeout> | null = null;
  let lpOrigin: { x: number; y: number } | null = null;
  let suppressClick = false;

  function clearLongPress(): void {
    if (lpTimer) clearTimeout(lpTimer);
    lpTimer = null;
    lpOrigin = null;
  }

  $effect(() => () => clearLongPress());

  function onRowPointerDown(ev: PointerEvent): void {
    if (!onToggleActions || (ev.pointerType !== 'touch' && ev.pointerType !== 'pen')) return;
    clearLongPress();
    lpOrigin = { x: ev.clientX, y: ev.clientY };
    lpTimer = setTimeout(() => {
      lpTimer = null;
      suppressClick = true;
      onToggleActions(bot.id);
    }, 420);
  }

  function onRowPointerMove(ev: PointerEvent): void {
    if (!lpOrigin || !lpTimer) return;
    if (Math.hypot(ev.clientX - lpOrigin.x, ev.clientY - lpOrigin.y) > 8) clearLongPress();
  }

  function handleSelectClick(): void {
    if (suppressClick) {
      suppressClick = false;
      return;
    }
    onSelectBot(projId, bot);
  }
</script>

<button
  type="button"
  class="bf-bot-row {isLead ? 'bf-tree-lead-btn' : 'bf-tree-sub-btn'}"
  data-testid="sidebar-bot-{bot.id}"
  onpointerdown={onRowPointerDown}
  onpointermove={onRowPointerMove}
  onpointerup={clearLongPress}
  onpointercancel={clearLongPress}
  onclick={handleSelectClick}
>
  <span class="bf-tree-avatar-slot">
    <BotAvatar
      botId={bot.id}
      name={bot.name}
      vendor={bot.vendor}
      size={isLead ? 24 : 20}
      status={st.status}
      showStatus={true}
      isProjectDirector={isDirector}
      showDirectorStar={isDirector}
    />
  </span>
  <span class="bf-tree-bot-copy">
    <span class="bf-tree-bot-top">
      <span class="bf-bot-name" title={bot.name}>{bot.name}</span>
      {#if !isLead && bot.ephemeral}
        <span class="bf-ephemeral-tag" data-testid="sidebar-bot-ephemeral-tag-{bot.id}">{t('临时')}</span>
      {/if}
    </span>
    <span class="bf-tree-bot-meta">
      {#if isLead}
        <span
          class="bf-role-tag"
          class:is-director={isDirector}
          class:is-foreman={!isDirector}
          data-testid={isDirector ? `sidebar-director-tag-${bot.id}` : `sidebar-foreman-tag-${bot.id}`}
        >{isDirector ? t('一级管理') : t('二级管理')}</span>
      {/if}
      {#if paused && st.status !== 'paused'}
        <span class="bf-pause-tag">{t('暂停', 'Paused')}</span>
      {/if}
      <span class="bf-bot-status" title={meta.title}>{meta.text}</span>
    </span>
  </span>
  {#if unread || (isLead && !isDirector && busySubCount > 0)}
    <span class="bf-bot-indicators" data-testid="sidebar-bot-indicators-{bot.id}">
      {#if isLead && !isDirector && busySubCount > 0}
        <span
          class="bf-foreman-busy-count"
          data-testid="sidebar-foreman-busy-count-{bot.id}"
          aria-label={t('{count} 个下属工作中', { count: busySubCount })}
        >{busySubCount}</span>
      {/if}
      {#if unread}
        <span class="bf-unread-dot"></span>
      {/if}
    </span>
  {/if}
</button>
<button
  type="button"
  class="bf-edit-bot"
  data-testid="sidebar-bot-more-{bot.id}"
  title={t('更多操作 {name}', { name: bot.name })}
  aria-label={t('编辑 {name}', { name: bot.name })}
  onclick={(ev) => {
    ev.stopPropagation();
    onOpenBotMenu(ev, projId, bot, isDirector);
  }}
>
  ⋯
</button>

<style>
  .bf-ephemeral-tag {
    font-size: 0.62rem;
    padding: 0 4px;
    line-height: 1.3;
    border-radius: var(--radius-sm);
    background: var(--color-surface-elevated);
    color: var(--color-text-muted);
    border: 1px solid var(--color-border-subtle);
    flex-shrink: 0;
  }
  .bf-bot-indicators {
    display: inline-flex;
    align-items: center;
    gap: 4px;
    margin-left: auto;
    flex-shrink: 0;
  }
  .bf-bot-indicators :global(.bf-unread-dot) {
    margin-left: 0;
  }
  .bf-foreman-busy-count {
    font-size: 0.66rem;
    font-weight: 600;
    font-variant-numeric: tabular-nums;
    line-height: 1.25;
    min-width: 15px;
    padding: 0 4px;
    border-radius: var(--radius-pill);
    text-align: center;
    color: var(--color-accent);
    background: var(--color-accent-subtle);
    flex-shrink: 0;
  }
</style>

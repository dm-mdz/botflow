<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { prefsStore, type SystemNoticeDisplayMode } from '../../stores/prefs.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import BotAvatar from '../common/BotAvatar.svelte';
  import SafeMarkdown from '../common/SafeMarkdown.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { getSystemMascotAvatarJson } from '../common/system-mascot';
  import type { ChatTimelineMsg } from './chat-timeline-merge';
  import {
    buildNoticePlainSummary,
    buildSystemNoticeCollapsedLine,
    isCriticalSystemNotice,
    localizeNoticeTaskStatus,
    parseBatchReviewNotice,
    resolveSystemNoticeBotName,
  } from './system-notice-parser';

  interface Props {
    msg: ChatTimelineMsg;
    timeLabel?: string;
    mascotVersion?: string;
    displayMode?: SystemNoticeDisplayMode;
    onOpenExternal?: (url: string) => void;
  }

  let { msg, timeLabel = '', mascotVersion, displayMode, onOpenExternal }: Props = $props();
  let expandedIds = $state<Record<number, boolean>>({});
  let manualExpanded = $state(false);

  const isCritical = $derived(isCriticalSystemNotice(msg));
  const effectiveMode = $derived<SystemNoticeDisplayMode>(
    isCritical ? 'expand' : (displayMode ?? prefsStore.systemNoticeDisplayMode),
  );

  $effect(() => {
    if (effectiveMode !== 'collapse') {
      manualExpanded = false;
    }
  });

  const mascotAvatarJson = $derived(getSystemMascotAvatarJson(mascotVersion));
  const batchNotice = $derived(parseBatchReviewNotice(msg.content));
  const collapsedLine = $derived(buildSystemNoticeCollapsedLine(msg, batchNotice));
  const isCollapsedBar = $derived(effectiveMode === 'collapse' && !manualExpanded);
  const badgePill = $derived.by(() => {
    if (!batchNotice) return '';
    const suffix = batchNotice.statusNote.includes('验收') ? ` · ${t('待验收')}` : '';
    return `${t('批次提审汇总')} · ${t('进度')} ${batchNotice.doneCount}/${batchNotice.totalCount}${suffix}`;
  });

  function toggleTaskDetail(taskId: number): void {
    expandedIds = { ...expandedIds, [taskId]: !expandedIds[taskId] };
  }

  function botLabel(botId: number): string {
    return resolveSystemNoticeBotName(botId, (id) => workspaceStore.getBot(id)?.name);
  }
</script>

{#if isCollapsedBar}
  <button
    type="button"
    class="bf-sn-collapsed"
    aria-expanded="false"
    data-testid="system-notice-collapsed-{msg.id}"
    onclick={() => (manualExpanded = true)}
  >
    <span class="bf-sn-avatar" data-testid="system-mascot-avatar-{msg.id}">
      <BotAvatar avatarJson={mascotAvatarJson} name={t('BotFlow 系统')} size={18} animated={false} showStatus={false} />
    </span>
    <span class="bf-sn-tag" data-testid="system-notice-badge-{msg.id}">{t('系统通知')}</span>
    <span class="bf-sn-collapsed-txt">{collapsedLine}</span>
    {#if timeLabel}<span class="bf-sn-time">{timeLabel}</span>{/if}
    <span class="bf-sn-chev" aria-hidden="true"><UiIcon name="chevron-down" size={13} /></span>
  </button>
{:else}
<div class="bf-sn-card" data-testid="system-notice-card-{msg.id}">
  <header class="bf-sn-head">
    <span class="bf-sn-avatar" data-testid="system-mascot-avatar-{msg.id}">
      <BotAvatar avatarJson={mascotAvatarJson} name={t('BotFlow 系统')} size={22} animated={false} showStatus={false} />
    </span>
    <span class="bf-sn-title">{batchNotice ? t('BotFlow 系统') : (msg.senderName || t('BotFlow 系统'))}</span>
    <span class="bf-sn-tag" data-testid="system-notice-badge-{msg.id}">{t('系统通知')}</span>
    {#if badgePill}
      <span class="bf-sn-pill" data-testid="system-notice-batch-pill-{msg.id}">{badgePill}</span>
    {/if}
    {#if timeLabel}<span class="bf-sn-time">{timeLabel}</span>{/if}
    {#if effectiveMode === 'collapse' && manualExpanded}
      <button
        type="button"
        class="bf-sn-collapse-btn"
        aria-expanded="true"
        data-testid="system-notice-collapse-btn-{msg.id}"
        onclick={() => (manualExpanded = false)}
      >
        <span>{t('收起')}</span>
        <span class="bf-sn-chev is-open" aria-hidden="true"><UiIcon name="chevron-down" size={13} /></span>
      </button>
    {/if}
  </header>

  {#if batchNotice}
    <div class="bf-sn-tasks" data-testid="system-notice-batch-list-{msg.id}">
      {#each batchNotice.items as item (item.taskId)}
        {@const isExp = expandedIds[item.taskId] === true}
        {@const st = localizeNoticeTaskStatus(item.status)}
        <div class="bf-sn-task" data-testid="system-notice-task-{item.taskId}">
          <div class="bf-sn-task-top">
            <span class="bf-sn-bot" data-testid="system-notice-task-bot-{item.taskId}">{botLabel(item.botId)}</span>
            <span class="bf-sn-tname">{item.title}</span>
            <span class="bf-sn-tst is-{st.tone}" data-testid="system-notice-task-status-{item.taskId}">{t(st.label)}</span>
          </div>
          {#if item.detail}
            {#if isExp}
              <div class="bf-sn-detail-md is-expanded" data-testid="system-notice-task-detail-{item.taskId}">
                <SafeMarkdown source={item.detail} {onOpenExternal} />
              </div>
            {:else}
              <p class="bf-sn-summary" data-testid="system-notice-task-detail-{item.taskId}">
                {buildNoticePlainSummary(item.detail)}
              </p>
            {/if}
            <button
              type="button"
              class="bf-sn-toggle"
              aria-expanded={isExp}
              data-testid="system-notice-task-toggle-{item.taskId}"
              onclick={() => toggleTaskDetail(item.taskId)}
            >
              {isExp ? t('收起') : t('展开详情')}
            </button>
          {/if}
        </div>
      {/each}
      {#if batchNotice.truncated}
        <p class="bf-sn-trunc">{t('更多回执内容已省略')}</p>
      {/if}
    </div>
  {:else}
    <div class="bf-sn-body" data-testid="system-notice-body-{msg.id}">
      <SafeMarkdown source={msg.content} {onOpenExternal} />
    </div>
  {/if}
</div>
{/if}

<style>
  .bf-sn-collapsed { width: 100%; max-width: min(680px, 100%); padding: 6px 10px; border-radius: var(--radius-md); border: 1px solid color-mix(in srgb, #ff8a3d 24%, var(--color-border-subtle)); background: color-mix(in srgb, #ff8a3d 5%, var(--color-surface-elevated)); display: flex; align-items: center; gap: 6px; font-size: 0.75rem; color: var(--color-text-secondary); cursor: pointer; text-align: left; }
  .bf-sn-collapsed:hover { border-color: color-mix(in srgb, #ff8a3d 42%, var(--color-border-strong)); background: color-mix(in srgb, #ff8a3d 9%, var(--color-surface-elevated)); }
  .bf-sn-collapsed-txt { flex: 1; min-width: 0; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; color: var(--color-text-secondary); }
  .bf-sn-collapse-btn { display: inline-flex; align-items: center; gap: 3px; padding: 1px 6px; border: 1px solid var(--color-border-subtle); border-radius: var(--radius-sm); background: var(--color-surface-card); color: var(--color-text-secondary); font-size: 0.68rem; cursor: pointer; flex-shrink: 0; }
  .bf-sn-collapse-btn:hover { border-color: var(--color-accent); color: var(--color-accent); }
  .bf-sn-chev { display: inline-flex; align-items: center; color: var(--color-text-muted); flex-shrink: 0; transition: transform 0.14s ease; }
  .bf-sn-chev.is-open { transform: rotate(180deg); }
  .bf-sn-card { width: 100%; max-width: min(680px, 100%); padding: 10px 12px; border-radius: var(--radius-md); border: 1px solid color-mix(in srgb, #ff8a3d 28%, var(--color-border-subtle)); background: color-mix(in srgb, #ff8a3d 6%, var(--color-surface-elevated)); display: flex; flex-direction: column; gap: 8px; }
  .bf-sn-head { display: flex; align-items: center; flex-wrap: wrap; gap: 6px; font-size: 0.76rem; }
  .bf-sn-avatar { display: inline-flex; align-items: center; flex-shrink: 0; }
  .bf-sn-title { font-weight: 600; color: var(--color-text-primary); }
  .bf-sn-tag { padding: 1px 6px; border-radius: var(--radius-pill); background: color-mix(in srgb, #ff8a3d 14%, transparent); color: #c25912; font-size: 0.66rem; font-weight: 600; }
  .bf-sn-pill { padding: 1px 8px; border-radius: var(--radius-pill); background: var(--color-surface-card); border: 1px solid var(--color-border-subtle); color: var(--color-text-secondary); font-size: 0.7rem; font-weight: 500; }
  .bf-sn-time { margin-left: auto; font-size: 0.68rem; color: var(--color-text-muted); }
  .bf-sn-tasks { display: flex; flex-direction: column; gap: 6px; }
  .bf-sn-task { padding: 8px 10px; border-radius: var(--radius-sm); background: var(--color-surface-card); border: 1px solid var(--color-border-subtle); display: flex; flex-direction: column; gap: 5px; }
  .bf-sn-task-top { display: flex; align-items: center; flex-wrap: wrap; gap: 6px; font-size: 0.75rem; }
  .bf-sn-bot { padding: 1px 7px; border-radius: var(--radius-pill); background: var(--color-surface-elevated); color: var(--color-text-primary); font-size: 0.7rem; font-weight: 600; }
  .bf-sn-tname { font-weight: 500; color: var(--color-text-primary); }
  .bf-sn-tst { margin-left: auto; padding: 1px 7px; border-radius: var(--radius-pill); font-size: 0.67rem; font-weight: 600; background: var(--color-surface-elevated); color: var(--color-text-secondary); }
  .bf-sn-tst.is-info { background: var(--color-accent-subtle); color: var(--color-accent); }
  .bf-sn-tst.is-success { background: var(--color-success-subtle); color: var(--color-success); }
  .bf-sn-tst.is-warning { background: var(--color-warning-subtle); color: var(--color-warning); }
  .bf-sn-tst.is-danger { background: var(--color-danger-subtle); color: var(--color-danger); }
  .bf-sn-tst.is-muted { background: var(--color-surface-elevated); color: var(--color-text-muted); }
  .bf-sn-summary { margin: 0; font-size: 0.76rem; line-height: 1.5; color: var(--color-text-secondary); word-break: break-word; display: -webkit-box; -webkit-line-clamp: 2; line-clamp: 2; -webkit-box-orient: vertical; overflow: hidden; }
  .bf-sn-detail-md { font-size: 0.78rem; line-height: 1.55; color: var(--color-text-primary); padding-top: 2px; border-top: 1px dashed var(--color-border-subtle); }
  .bf-sn-toggle { align-self: flex-start; padding: 0; border: none; background: transparent; color: var(--color-accent); font-size: 0.71rem; cursor: pointer; }
  .bf-sn-toggle:hover { text-decoration: underline; }
  .bf-sn-trunc { margin: 0; font-size: 0.7rem; color: var(--color-text-muted); }
  .bf-sn-body { font-size: 0.82rem; color: var(--color-text-primary); }
</style>

<script lang="ts">
  import { resolveBotStatusDisplay } from '../../../lib/bot_status';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { tasksStore, type TaskItem } from '../../../bindings/tasks.svelte';
  import type { BotItem } from '../../../bindings/workspace.svelte';
  import { BotAvatar } from '../../../components/common';
  import { stripMarkdownToPlainText } from './home_task_board_helpers';

  interface Props {
    projId: number;
    visibleDone: readonly TaskItem[];
    loadedDoneCount: number;
    doneTotal: number;
    archivedCursorMs: number | null;
    hasMoreDone: boolean;
    loadingMoreDone: boolean;
    botOf: (botId?: number | null) => BotItem | null;
    onOpenEditTask: (task: TaskItem) => void;
  }

  let {
    projId,
    visibleDone,
    loadedDoneCount,
    doneTotal,
    archivedCursorMs,
    hasMoreDone,
    loadingMoreDone,
    botOf,
    onOpenEditTask,
  }: Props = $props();
</script>

<div class="bf-htb-lane" data-testid="htb-lane-done-{projId}">
  <div class="bf-htb-lane-h">
    <span>{t('已归档 / 已完成 ({count})', { count: doneTotal })}</span>
    {#if archivedCursorMs}
      <span class="bf-htb-cursor-tag" data-testid="home-task-board-archive-cursor">
        {isEn() ? 'Cursor paged' : '游标分页'}
      </span>
    {/if}
  </div>
  {#if visibleDone.length > 0}
    <div class="bf-htb-list">
      {#each visibleDone as task (task.id)}
        {@const bot = botOf(task.assigneeBotId)}
        <button
          type="button"
          class="bf-htb-row is-archived"
          data-testid="htb-done-{task.id}"
          onclick={() => onOpenEditTask(task)}
        >
          <span class="bf-htb-dot is-done" aria-hidden="true"></span>
          {#if bot}
            <BotAvatar
              botId={bot.id}
              name={bot.name}
              vendor={bot.vendor}
              status={resolveBotStatusDisplay(bot).status}
              showStatus={true}
              size={18}
            />
          {/if}
          <span class="bf-htb-name">{stripMarkdownToPlainText(task.title) || task.title}</span>
          <span class="bf-htb-badge is-done">{t('已归档')}</span>
        </button>
      {/each}
    </div>
  {/if}
  {#if loadingMoreDone}
    <div class="bf-htb-more" data-testid="home-task-board-loading-done">
      {isEn() ? 'Loading completed tasks...' : '正在加载已完成任务…'}
    </div>
  {:else if hasMoreDone}
    <button
      type="button"
      class="bf-htb-more"
      data-testid="home-task-board-load-more-done"
      onclick={() =>
        void tasksStore.loadMoreDone(projId, 50, { statusGroup: 'archived' }).catch(() => undefined)}
    >
      {isEn()
        ? `Load more completed (${loadedDoneCount}/${doneTotal})`
        : `加载更多已完成 (${loadedDoneCount}/${doneTotal})`}
    </button>
  {/if}
</div>

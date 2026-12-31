<script lang="ts">
  import { SvelteSet } from 'svelte/reactivity';
  import { resolveBotStatusDisplay } from '../../../lib/bot_status';
  import { t } from '../../../lib/i18n/index.svelte';
  import type { TaskItem } from '../../../bindings/tasks.svelte';
  import type { BotItem } from '../../../bindings/workspace.svelte';
  import { BotAvatar } from '../../../components/common';
  import { UiIcon } from '../../../components/common';
  import {
    stripMarkdownToPlainText,
    type buildHomeTaskBoardData,
    type HomeTaskActionKind,
  } from './home_task_board_helpers';

  type HomePendingRollupGroup = ReturnType<typeof buildHomeTaskBoardData>['pendingRollups'][number];

  interface Props {
    projId: number;
    pendingTotal: number;
    pendingRollups: readonly HomePendingRollupGroup[];
    visiblePending: readonly TaskItem[];
    standalonePendingTotal: number;
    showAllExpanded: boolean;
    showAllCompact: boolean;
    busyIds: SvelteSet<string>;
    expandedRollups: SvelteSet<string>;
    botOf: (botId?: number | null) => BotItem | null;
    onToggleRollup: (groupKey: string) => void;
    onToggleCompact: () => void;
    onOpenEditTask: (task: TaskItem) => void;
    onTaskAction: (ev: MouseEvent, kind: HomeTaskActionKind, task: TaskItem) => void;
    onCardKey: (ev: KeyboardEvent, fn: () => void) => void;
  }

  let {
    projId,
    pendingTotal,
    pendingRollups,
    visiblePending,
    standalonePendingTotal,
    showAllExpanded,
    showAllCompact,
    busyIds,
    expandedRollups,
    botOf,
    onToggleRollup,
    onToggleCompact,
    onOpenEditTask,
    onTaskAction,
    onCardKey,
  }: Props = $props();
</script>

<div class="bf-htb-lane" data-testid="htb-lane-pending-{projId}">
  <div class="bf-htb-lane-h">{t('待开始 ({count})', { count: pendingTotal })}</div>
  <div class="bf-htb-list">
    {#each pendingRollups as group (group.groupKey)}
      {@const isOpen = expandedRollups.has(group.groupKey)}
      {@const parentTitle = group.parentTask
        ? stripMarkdownToPlainText(group.parentTask.title) || group.parentTask.title
        : group.groupKey}
      <div class="bf-htb-rollup" data-testid="htb-rollup-{group.groupKey}">
        <div class="bf-htb-rollup-head">
          <button
            type="button"
            class="bf-htb-rollup-toggle"
            aria-expanded={isOpen}
            data-testid="htb-rollup-toggle-{group.groupKey}"
            onclick={() => onToggleRollup(group.groupKey)}
          >
            <span class="bf-htb-chev" class:is-open={isOpen} aria-hidden="true">
              <UiIcon name="chevron-down" size={12} />
            </span>
            <span class="bf-htb-dot is-neutral" aria-hidden="true"></span>
            <span class="bf-htb-name">{parentTitle}</span>
            <span class="bf-htb-badge" data-testid="htb-rollup-count-{group.groupKey}">
              {t('{done}/{total} 子项', { done: group.doneCount, total: group.totalCount })}
            </span>
          </button>
          {#if group.parentTask}
            {@const pTask = group.parentTask}
            <button
              type="button"
              class="bf-htb-mini is-pri"
              disabled={busyIds.has(`task:${pTask.id}`)}
              data-testid="task-start-{pTask.id}"
              onclick={(ev) => onTaskAction(ev, 'start', pTask)}>{t('开始')}</button
            >
          {/if}
        </div>
        {#if isOpen}
          <div class="bf-htb-rollup-children">
            {#each group.children as child (child.id)}
              {@const cBot = botOf(child.assigneeBotId)}
              <div
                role="button"
                tabindex="0"
                class="bf-htb-row is-child"
                data-testid="htb-pending-{child.id}"
                onclick={() => onOpenEditTask(child)}
                onkeydown={(ev) => onCardKey(ev, () => onOpenEditTask(child))}
              >
                {#if cBot}
                  <BotAvatar
                    botId={cBot.id}
                    name={cBot.name}
                    vendor={cBot.vendor}
                    status={resolveBotStatusDisplay(cBot).status}
                    showStatus={true}
                    size={16}
                  />
                {/if}
                <span class="bf-htb-name">{stripMarkdownToPlainText(child.title) || child.title}</span>
                <span class="bf-htb-badge">{t('待开始')}</span>
              </div>
            {/each}
          </div>
        {/if}
      </div>
    {/each}
    {#each visiblePending as task (task.id)}
      {@const bot = botOf(task.assigneeBotId)}
      <div
        role="button"
        tabindex="0"
        class="bf-htb-row"
        data-testid="htb-pending-{task.id}"
        onclick={() => onOpenEditTask(task)}
        onkeydown={(ev) => onCardKey(ev, () => onOpenEditTask(task))}
      >
        <span class="bf-htb-dot is-neutral" aria-hidden="true"></span>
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
        <div class="bf-htb-ops bf-htb-ops-end">
          <button
            type="button"
            class="bf-htb-mini is-pri"
            disabled={busyIds.has(`task:${task.id}`)}
            data-testid="task-start-{task.id}"
            onclick={(ev) => onTaskAction(ev, 'start', task)}>{t('开始')}</button
          >
          <span class="bf-htb-badge">{t('待开始')}</span>
        </div>
      </div>
    {/each}
  </div>
  {#if !showAllExpanded && standalonePendingTotal > 6}
    <button type="button" class="bf-htb-more" onclick={onToggleCompact}>
      {showAllCompact ? t('收起') : t('查看全部 ({count})', { count: standalonePendingTotal })}
    </button>
  {/if}
</div>

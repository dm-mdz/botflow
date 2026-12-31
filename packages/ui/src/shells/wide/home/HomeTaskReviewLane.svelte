<script lang="ts">
  import { SvelteSet } from 'svelte/reactivity';
  import { resolveBotStatusDisplay } from '../../../lib/bot_status';
  import { t } from '../../../lib/i18n/index.svelte';
  import type { TaskDecision, TaskItem } from '../../../bindings/tasks.svelte';
  import { BotAvatar } from '../../../components/common';
  import type { buildHomeTaskBoardData, HomeTaskActionKind } from './home_task_board_helpers';

  type ReviewBoardEntry = ReturnType<typeof buildHomeTaskBoardData>['review'][number];

  interface Props {
    projId: number;
    items: readonly ReviewBoardEntry[];
    busyIds: SvelteSet<string>;
    onOpenEditTask: (task: TaskItem) => void;
    onTaskAction: (ev: MouseEvent, kind: HomeTaskActionKind, task: TaskItem) => void;
    onAnswerDecision: (ev: MouseEvent, dec: TaskDecision, opt: string) => void;
    onCardKey: (ev: KeyboardEvent, fn: () => void) => void;
  }

  let {
    projId,
    items,
    busyIds,
    onOpenEditTask,
    onTaskAction,
    onAnswerDecision,
    onCardKey,
  }: Props = $props();
</script>

<div class="bf-htb-lane" data-testid="htb-lane-review-{projId}">
  <div class="bf-htb-lane-h">{t('待验收 / 待决策 ({count})', { count: items.length })}</div>
  <div class="bf-htb-grid">
    {#each items as item (item.key)}
      {@const task = item.task}
      {@const dec = item.decision}
      <div
        role="button"
        tabindex="0"
        class="bf-htb-card is-review"
        data-testid="htb-rev-{item.key}"
        onclick={() => task && onOpenEditTask(task)}
        onkeydown={(ev) => task && onCardKey(ev, () => onOpenEditTask(task))}
      >
        <span class="bf-htb-dot is-warning" aria-hidden="true"></span>
        {#if item.bot}
          <BotAvatar
            botId={item.bot.id}
            name={item.bot.name}
            vendor={item.bot.vendor}
            status={resolveBotStatusDisplay(item.bot).status}
            showStatus={true}
            size={22}
          />
        {/if}
        <div class="bf-htb-body">
          <span class="bf-htb-name">{item.title}</span>
          <span class="bf-htb-meta">{item.bot?.name ?? t('项目决策')}</span>
          {#if dec && dec.options.length > 0}
            <div class="bf-htb-ops">
              {#each dec.options as opt, idx (opt)}
                <button
                  type="button"
                  class="bf-htb-mini is-pri"
                  disabled={busyIds.has(`dec:${dec.id}`)}
                  data-testid="htb-dec-opt-{dec.id}-{idx}"
                  onclick={(ev) => onAnswerDecision(ev, dec, opt)}>{opt}</button
                >
              {/each}
            </div>
          {/if}
        </div>
        {#if task}
          <div class="bf-htb-ops">
            {#if task.status === 'REVIEW'}
              <button type="button" class="bf-htb-mini is-pri" disabled={busyIds.has(`task:${task.id}`)} data-testid="task-accept-{task.id}" onclick={(ev) => onTaskAction(ev, 'accept', task)}>{t('通过')}</button>
              <button type="button" class="bf-htb-mini" disabled={busyIds.has(`task:${task.id}`)} data-testid="task-reject-{task.id}" onclick={(ev) => onTaskAction(ev, 'reject', task)}>{t('驳回')}</button>
            {:else}
              <button type="button" class="bf-htb-mini" disabled={busyIds.has(`task:${task.id}`)} data-testid="task-pause-{task.id}" onclick={(ev) => onTaskAction(ev, 'toggle-pause', task)}>{t('恢复')}</button>
            {/if}
          </div>
        {:else}
          <span class="bf-htb-badge is-amber">{item.meta}</span>
        {/if}
      </div>
    {/each}
  </div>
</div>

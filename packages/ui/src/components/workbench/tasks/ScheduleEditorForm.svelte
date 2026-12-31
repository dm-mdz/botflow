<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import type { BotItem } from '../../../bindings/workspace.svelte';
  import { SCHEDULE_TIMEZONES } from './schedules_helpers';

  interface Props {
    editId: number;
    cronExpr: string;
    timezone: string;
    botId: string;
    promptText: string;
    enabled: boolean;
    projectBots: readonly BotItem[];
    promptInputEl?: HTMLInputElement;
    onSubmit: (ev: SubmitEvent) => void;
    onCancel: () => void;
  }

  let {
    editId,
    cronExpr = $bindable(),
    timezone = $bindable(),
    botId = $bindable(),
    promptText = $bindable(),
    enabled = $bindable(),
    projectBots,
    promptInputEl = $bindable(),
    onSubmit,
    onCancel,
  }: Props = $props();
</script>

<form class="bf-sched-form" onsubmit={onSubmit} data-testid="schedule-form">
  <input
    type="text"
    class="bf-sc-in bf-sc-cron"
    placeholder="0 9 * * * / every:300s"
    bind:value={cronExpr}
    data-testid="schedule-cron-input"
  />
  <select
    class="bf-sc-in"
    aria-label={t('时区')}
    bind:value={timezone}
    data-testid="schedule-timezone-select"
  >
    {#each SCHEDULE_TIMEZONES as tz (tz)}
      <option value={tz}>{tz || t('跟随本机时区')}</option>
    {/each}
  </select>
  <select class="bf-sc-in" bind:value={botId} data-testid="schedule-bot-select">
    {#each projectBots as bot (bot.id)}
      <option value={String(bot.id)}>{bot.name}</option>
    {/each}
  </select>
  <input
    bind:this={promptInputEl}
    type="text"
    class="bf-sc-in bf-sc-prompt"
    placeholder={t('提示词')}
    bind:value={promptText}
    data-testid="schedule-prompt-input"
  />
  <label class="bf-sc-chk">
    <input type="checkbox" bind:checked={enabled} /><span>{t('启用')}</span>
  </label>
  <button type="submit" class="bf-sc-btn bf-sc-primary" data-testid="schedule-save-btn">
    {editId > 0 ? t('保存修改') : t('创建任务')}
  </button>
  <button type="button" class="bf-sc-btn" onclick={onCancel} data-testid="schedule-cancel-btn">
    {t('取消')}
  </button>
</form>

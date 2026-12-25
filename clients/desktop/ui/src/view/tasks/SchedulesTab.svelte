<script lang="ts">
  import './schedules-tab.css';
  import { formatCronSummary } from '../../lib/cron-format';
  import { t } from '../../lib/i18n/index.svelte';
  import { rpcClient } from '../../rpc/client';
  import { tasksStore } from '../../stores/tasks.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import { toIntId } from '../../lib/format';
  import { formatMsTime, scheduleItemToWire, type RawScheduleItem } from './task-wire';

  interface Props {
    projId?: number | null;
    paneVisible?: boolean;
    refreshSeq?: number;
    focusFormSeq?: number;
    formOpen?: boolean;
    onFormOpenChange?: (open: boolean) => void;
  }

  let {
    projId = null,
    paneVisible = true,
    refreshSeq = 0,
    focusFormSeq = 0,
    formOpen,
    onFormOpenChange,
  }: Props = $props();
  const projectBots = $derived(
    projId && projId > 0 ? workspaceStore.botsByProject(projId) : workspaceStore.bots,
  );

  const SCHEDULE_TIMEZONES = [
    '',
    'UTC',
    'Asia/Shanghai',
    'Asia/Tokyo',
    'Asia/Singapore',
    'America/Los_Angeles',
    'America/New_York',
    'Europe/London',
    'Europe/Berlin',
    'Australia/Sydney',
  ] as const;

  let schedules = $state<RawScheduleItem[]>([]);
  let loading = $state(false);
  let loadError = $state<string | null>(null);
  let localFormOpen = $state(false);
  let pendingFocus = $state(false);
  let editId = $state(0);
  let cronExpr = $state('0 9 * * *');
  let timezone = $state('');
  let botId = $state('');
  let promptText = $state('');
  let enabled = $state(true);
  let feedback = $state<{ text: string; isError: boolean } | null>(null);
  let feedbackTimer: ReturnType<typeof setTimeout> | null = null;
  let runningId = $state<number | null>(null);
  let promptInputEl: HTMLInputElement | undefined = $state();

  function formatLastStatusBadge(status?: string): { text: string; tone: string } | null {
    const s = String(status ?? '').trim().toLowerCase();
    if (s === 'ok') return { text: t('已触发'), tone: 'ok' };
    if (s === 'skipped_busy') return { text: t('遇忙跳过'), tone: 'warn' };
    if (s === 'skipped_paused') return { text: t('已暂停跳过'), tone: 'warn' };
    if (s === 'error') return { text: t('失败'), tone: 'err' };
    return null;
  }

  function toRawSchedule(r: Record<string, unknown>, idx: number, pid: number): RawScheduleItem {
    return {
      id: Number(r.id ?? idx + 1),
      proj_id: Number(r.proj_id ?? r.projId ?? pid),
      bot_id: Number(r.bot_id ?? r.targetBotId ?? r.target_bot_id ?? 0),
      conv_id: Number(r.conv_id ?? r.convId ?? 0),
      cron_or_sec: String(r.cron_or_sec ?? r.cron_expr ?? r.cronExpr ?? r.expr ?? ''),
      prompt_text: String(r.prompt_text ?? r.prompt ?? r.name ?? ''),
      enabled: r.enabled !== false,
      next_run_ms: Number(r.next_run_ms ?? r.nextRunMs ?? 0),
      timezone: typeof r.timezone === 'string' ? r.timezone : '',
      last_run_ms: Number(r.last_run_ms ?? r.lastRunMs ?? 0),
      last_status: typeof (r.last_status ?? r.lastStatus) === 'string' ? String(r.last_status ?? r.lastStatus) : '',
      last_error: typeof (r.last_error ?? r.lastError) === 'string' ? String(r.last_error ?? r.lastError) : '',
      run_count: Number(r.run_count ?? r.runCount ?? 0),
      skip_count: Number(r.skip_count ?? r.skipCount ?? 0),
    };
  }

  const isFormVisible = $derived(formOpen !== undefined ? formOpen : localFormOpen);

  function setFormVisible(open: boolean): void {
    localFormOpen = open;
    onFormOpenChange?.(open);
    if (!open) {
      pendingFocus = false;
      resetForm();
    }
  }

  function clearFeedback(): void {
    if (feedbackTimer) {
      clearTimeout(feedbackTimer);
      feedbackTimer = null;
    }
    feedback = null;
  }

  function showFeedback(text: string, isError = false): void {
    clearFeedback();
    feedback = { text, isError };
    if (!isError) {
      feedbackTimer = setTimeout(() => {
        feedback = null;
        feedbackTimer = null;
      }, 3000);
    }
  }

  $effect(() => {
    return () => {
      if (feedbackTimer) clearTimeout(feedbackTimer);
    };
  });

  async function loadSchedules(): Promise<void> {
    loading = true;
    loadError = null;
    try {
      const pid = toIntId(projId);
      const res = await rpcClient.call<{
        schedules?: RawScheduleItem[];
        items?: Record<string, unknown>[];
      }>('task.schedule.list', pid > 0 ? { proj_id: pid } : {});
      if (Array.isArray(res?.schedules)) {
        schedules = (res.schedules as unknown as Record<string, unknown>[]).map((r, idx) =>
          toRawSchedule(r, idx, pid),
        );
      } else if (Array.isArray(res?.items)) {
        schedules = res.items.map((r, idx) => toRawSchedule(r, idx, pid));
      } else {
        schedules = tasksStore.schedules
          .filter((s) => !pid || s.projId === pid)
          .map(scheduleItemToWire);
      }
    } catch (err) {
      schedules = [];
      loadError = err instanceof Error ? err.message : t('刷新失败');
    } finally {
      loading = false;
    }
  }

  let lastLoadedKey = '';
  let lastLoadedAt = 0;

  $effect(() => {
    const pid = toIntId(projId);
    const seq = refreshSeq;
    if (!paneVisible) return;
    const key = `${pid}:${seq}`;
    const now = Date.now();
    if (key === lastLoadedKey && lastLoadedAt > 0 && now - lastLoadedAt < 5000) return;
    lastLoadedKey = key;
    lastLoadedAt = now;
    void loadSchedules();
  });

  $effect(() => {
    if (focusFormSeq > 0) {
      resetForm();
      clearFeedback();
      pendingFocus = true;
      setFormVisible(true);
    }
  });

  $effect(() => {
    if (isFormVisible && pendingFocus && promptInputEl) {
      pendingFocus = false;
      promptInputEl.focus();
    }
  });

  $effect(() => {
    if (!botId && projectBots[0]) botId = String(projectBots[0].id);
  });

  function startEdit(item: RawScheduleItem): void {
    editId = item.id;
    cronExpr = item.cron_or_sec;
    timezone = item.timezone ?? '';
    botId = String(item.bot_id);
    promptText = item.prompt_text;
    enabled = item.enabled;
    clearFeedback();
    pendingFocus = true;
    setFormVisible(true);
  }

  function resetForm(): void {
    editId = 0;
    cronExpr = '0 9 * * *';
    timezone = '';
    promptText = '';
    enabled = true;
  }

  async function handleUpsert(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    const pid = toIntId(projId);
    const bid = toIntId(botId || projectBots[0]?.id);
    if (pid <= 0 || bid <= 0 || !cronExpr.trim() || !promptText.trim()) {
      showFeedback(t('操作失败'), true);
      return;
    }
    const wasEdit = editId > 0;
    clearFeedback();
    try {
      await tasksStore.upsertSchedule({
        ...(wasEdit ? { id: editId } : {}),
        projId: pid,
        name: promptText.trim().slice(0, 48),
        cronExpr: cronExpr.trim(),
        timezone: timezone.trim(),
        targetBotId: bid,
        prompt: promptText.trim(),
        enabled,
      });
      await loadSchedules();
      setFormVisible(false);
      showFeedback(wasEdit ? t('已保存') : t('已创建'));
    } catch (err) {
      showFeedback(err instanceof Error ? err.message : t('操作失败'), true);
    }
  }

  async function handleToggle(item: RawScheduleItem): Promise<void> {
    try {
      await tasksStore.upsertSchedule({
        id: item.id,
        projId: item.proj_id,
        name: item.prompt_text.slice(0, 48),
        cronExpr: item.cron_or_sec,
        timezone: item.timezone ?? '',
        targetBotId: item.bot_id,
        prompt: item.prompt_text,
        enabled: !item.enabled,
      });
      schedules = schedules.map((s) => (s.id === item.id ? { ...s, enabled: !item.enabled } : s));
    } catch (err) {
      showFeedback(err instanceof Error ? err.message : t('操作失败'), true);
    }
  }

  async function handleRunNow(item: RawScheduleItem): Promise<void> {
    if (runningId !== null) return;
    runningId = item.id;
    clearFeedback();
    try {
      await rpcClient.call('task.schedule.upsert', {
        id: item.id,
        schedule_id: item.id,
        proj_id: item.proj_id,
        bot_id: item.bot_id,
        expr: item.cron_or_sec,
        cron_or_sec: item.cron_or_sec,
        timezone: item.timezone ?? '',
        prompt: item.prompt_text,
        prompt_text: item.prompt_text,
        enabled: item.enabled,
        run_now: true,
      });
      showFeedback(`${t('立即运行')} #${item.id}`);
    } catch (err) {
      showFeedback(err instanceof Error ? err.message : t('操作失败'), true);
    } finally {
      runningId = null;
    }
  }

  async function handleDelete(scheduleId: number): Promise<void> {
    try {
      await tasksStore.deleteSchedule(scheduleId);
      schedules = schedules.filter((s) => s.id !== scheduleId);
      if (editId === scheduleId) setFormVisible(false);
      showFeedback(`${t('删除')} #${scheduleId}`);
    } catch (err) {
      showFeedback(err instanceof Error ? err.message : t('操作失败'), true);
    }
  }
</script>

<section class="bf-sched" data-testid="schedules-tab">
  {#if isFormVisible}
    <form class="bf-sched-form" onsubmit={handleUpsert} data-testid="schedule-form">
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
      <label class="bf-sc-chk"
        ><input type="checkbox" bind:checked={enabled} /><span>{t('启用')}</span></label
      >
      <button type="submit" class="bf-sc-btn bf-sc-primary" data-testid="schedule-save-btn">
        {editId > 0 ? t('保存修改') : t('创建任务')}
      </button>
      <button
        type="button"
        class="bf-sc-btn"
        onclick={() => setFormVisible(false)}
        data-testid="schedule-cancel-btn"
      >
        {t('取消')}
      </button>
    </form>
  {/if}

  {#if feedback}
    <p
      class="bf-sc-fb"
      class:is-err={feedback.isError}
      role={feedback.isError ? 'alert' : 'status'}
      data-testid="schedule-feedback"
    >
      {feedback.text}
    </p>
  {/if}

  {#if loadError}
    <p class="bf-sc-fb is-err" role="alert" data-testid="schedules-error">{loadError}</p>
  {:else if loading}
    <div class="bf-sc-empty">{t('加载中…')}</div>
  {:else if schedules.length === 0}
    <div class="bf-sc-empty">{t('暂无定时任务')}</div>
  {:else}
    <ul class="bf-sc-list">
      {#each schedules as item (item.id)}
        {@const bot = workspaceStore.getBot(item.bot_id)}
        {@const statusBadge = formatLastStatusBadge(item.last_status)}
        <li class="bf-sc-row" data-testid="schedule-row-{item.id}">
          <div class="bf-sc-main">
            <div class="bf-sc-meta">
              <span class="bf-sc-badge" title={item.cron_or_sec}>
                {formatCronSummary(item.cron_or_sec)}
              </span>
              <span class="bf-sc-tz" data-testid="schedule-tz-{item.id}">
                {item.timezone || t('本机时区')}
              </span>
              <span class="bf-sc-bot">{bot?.name ?? `Bot #${item.bot_id}`}</span>
              {#if statusBadge}
                <span
                  class="bf-sc-status is-{statusBadge.tone}"
                  data-testid="schedule-last-status-{item.id}"
                >
                  {statusBadge.text}
                </span>
              {/if}
              <span data-testid="schedule-next-run-{item.id}">
                {t('下次运行')}: {formatMsTime(item.next_run_ms)}
              </span>
              {#if (item.last_run_ms ?? 0) > 0}
                <span data-testid="schedule-last-run-{item.id}">
                  {t('上次运行')}: {formatMsTime(item.last_run_ms ?? 0)}
                </span>
              {/if}
              {#if (item.run_count ?? 0) > 0 || (item.skip_count ?? 0) > 0}
                <span data-testid="schedule-counts-{item.id}">
                  {t('累计运行')} {item.run_count ?? 0} · {t('累计跳过')} {item.skip_count ?? 0}
                </span>
              {/if}
            </div>
            <div class="bf-sc-text">{item.prompt_text}</div>
            {#if item.last_status === 'error' && item.last_error}
              <div class="bf-sc-err-line" data-testid="schedule-last-error-{item.id}">
                {item.last_error}
              </div>
            {/if}
          </div>
          <div class="bf-sc-actions">
            <button
              type="button"
              class="bf-sc-btn"
              disabled={runningId === item.id}
              onclick={() => void handleRunNow(item)}
              data-testid="schedule-run-now-{item.id}"
            >
              {runningId === item.id ? t('加载中…') : t('立即运行')}
            </button>
            <button
              type="button"
              class="bf-sc-btn"
              onclick={() => void handleToggle(item)}
              data-testid="schedule-toggle-{item.id}"
            >
              {item.enabled ? t('暂停') : t('启用')}
            </button>
            <button type="button" class="bf-sc-btn" onclick={() => startEdit(item)}>{t('编辑')}</button>
            <button
              type="button"
              class="bf-sc-btn bf-sc-danger"
              onclick={() => void handleDelete(item.id)}
              data-testid="schedule-delete-{item.id}"
            >
              {t('删除')}
            </button>
          </div>
        </li>
      {/each}
    </ul>
  {/if}
</section>

<script lang="ts">
  import { untrack } from 'svelte';
  import './schedules_tab.css';
  import { hostBridge } from '../../../app/host_platform_adapter';
  import { isBotBusy } from '../../../lib/bot_status';
  import { formatCronSummary } from '../../../lib/cron_format';
  import { toIntId } from '../../../lib/format';
  import { t } from '../../../lib/i18n/index.svelte';
  import { callTasksRpc } from '../../../bindings/actions/tasks_rpc_actions';
  import { presenceStore } from '../../../bindings/presence.svelte';
  import { streamStore } from '../../../bindings/stream.svelte';
  import { normalizeSchedule, tasksStore } from '../../../bindings/tasks.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import ScheduleEditorForm from './ScheduleEditorForm.svelte';
  import { formatScheduleStatusBadge, normalizeRawSchedule } from './schedules_helpers';
  import { formatMsTime, scheduleItemToWire, type RawScheduleItem } from './task_wire';

  interface Props {
    projId?: number | null;
    paneVisible?: boolean;
    refreshSeq?: number;
    focusFormSeq?: number;
    formOpen?: boolean;
    onFormOpenChange?: (open: boolean) => void;
    onCountChange?: (count: number) => void;
  }

  let {
    projId = null,
    paneVisible = true,
    refreshSeq = 0,
    focusFormSeq = 0,
    formOpen,
    onFormOpenChange,
    onCountChange,
  }: Props = $props();

  const projectBots = $derived(
    projId && projId > 0 ? workspaceStore.botsByProject(projId) : workspaceStore.bots,
  );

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
  let feedback = $state<{ text: string; isError: boolean; prominent?: boolean } | null>(null);
  let feedbackTimer: ReturnType<typeof setTimeout> | null = null;
  let runStateById = $state<Record<number, 'triggering' | 'triggered'>>({});
  const cooldownTimers = new Map<number, ReturnType<typeof setTimeout>>();
  let promptInputEl: HTMLInputElement | undefined = $state();
  const RUN_NOW_COOLDOWN_MS = 3000;

  function isTargetBotRunning(targetBotId: number): boolean {
    if (targetBotId <= 0) return false;
    if (presenceStore.isBusy(targetBotId) || Boolean(streamStore.activeBotPhase[targetBotId])) return true;
    const target = workspaceStore.getBot(targetBotId);
    if (!target) return false;
    if (isBotBusy(target)) return true;
    const raw = String(target.effectiveStatus ?? (target as { status?: string }).status ?? '').toLowerCase();
    return raw === 'busy' || raw === 'running' || raw === 'thinking' || raw === 'streaming' || raw === 'tool_calling';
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

  function showFeedback(text: string, isError = false, prominent = false): void {
    clearFeedback();
    feedback = { text, isError, prominent };
    if (!isError) {
      feedbackTimer = setTimeout(() => {
        feedback = null;
        feedbackTimer = null;
      }, prominent ? 4500 : 3000);
    }
  }

  $effect(() => () => {
    if (feedbackTimer) clearTimeout(feedbackTimer);
    for (const tm of cooldownTimers.values()) clearTimeout(tm);
    cooldownTimers.clear();
  });

  function syncSchedulesToStore(list: readonly RawScheduleItem[], pid: number): void {
    const mapped = list.map((s) => normalizeSchedule(s as unknown as Record<string, unknown>, pid));
    const kept = pid > 0 ? tasksStore.schedules.filter((s) => s.projId !== pid) : [];
    tasksStore.schedules = [...kept, ...mapped];
    onCountChange?.(list.length);
  }

  async function loadSchedules(silent = false): Promise<void> {
    if (!silent) loading = true;
    loadError = null;
    try {
      const pid = toIntId(projId);
      const res = await callTasksRpc<{
        schedules?: RawScheduleItem[];
        items?: Record<string, unknown>[];
      }>('task.schedule.list', pid > 0 ? { proj_id: pid } : {});
      if (Array.isArray(res?.schedules)) {
        schedules = (res.schedules as unknown as Record<string, unknown>[]).map((r, idx) =>
          normalizeRawSchedule(r, idx, pid),
        );
        syncSchedulesToStore(schedules, pid);
      } else if (Array.isArray(res?.items)) {
        schedules = res.items.map((r, idx) => normalizeRawSchedule(r, idx, pid));
        syncSchedulesToStore(schedules, pid);
      } else {
        schedules = tasksStore.schedules
          .filter((s) => !pid || s.projId === pid)
          .map(scheduleItemToWire);
        onCountChange?.(schedules.length);
      }
    } catch (err) {
      if (!silent) {
        schedules = [];
        loadError = err instanceof Error ? err.message : t('刷新失败');
      }
    } finally {
      if (!silent) loading = false;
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
      untrack(() => { pendingFocus = true; });
      setFormVisible(true);
    }
  });

  $effect(() => {
    if (isFormVisible && pendingFocus && promptInputEl) {
      untrack(() => { pendingFocus = false; });
      promptInputEl.focus();
    }
  });

  $effect(() => {
    if (!botId && projectBots[0]) untrack(() => { botId = String(projectBots[0].id); });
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
    if (runStateById[item.id]) return;
    void hostBridge.triggerHaptic?.('medium')?.catch(() => undefined);
    runStateById = { ...runStateById, [item.id]: 'triggering' };
    clearFeedback();
    try {
      await callTasksRpc('task.schedule.upsert', {
        id: item.id, schedule_id: item.id, proj_id: item.proj_id, bot_id: item.bot_id,
        expr: item.cron_or_sec, cron_or_sec: item.cron_or_sec, timezone: item.timezone ?? '',
        prompt: item.prompt_text, prompt_text: item.prompt_text, enabled: item.enabled, run_now: true,
      });
      const nowMs = Date.now();
      schedules = schedules.map((s) =>
        s.id === item.id ? { ...s, last_run_ms: nowMs, run_count: (s.run_count ?? 0) + 1, last_status: 'ok' } : s,
      );
      syncSchedulesToStore(schedules, toIntId(projId));
      runStateById = { ...runStateById, [item.id]: 'triggered' };
      const prevTimer = cooldownTimers.get(item.id);
      if (prevTimer) clearTimeout(prevTimer);
      cooldownTimers.set(item.id, setTimeout(() => {
        cooldownTimers.delete(item.id);
        const { [item.id]: _drop, ...rest } = runStateById;
        runStateById = rest;
      }, RUN_NOW_COOLDOWN_MS));
      const botName = workspaceStore.getBot(item.bot_id)?.name ?? `Bot #${item.bot_id}`;
      showFeedback(t('已触发「{name}」立即运行，定时规则仍保留按计划巡航', { name: botName }), false, true);
      void loadSchedules(true);
    } catch (err) {
      const { [item.id]: _drop, ...rest } = runStateById;
      runStateById = rest;
      showFeedback(err instanceof Error ? err.message : t('操作失败'), true);
    }
  }

  async function handleDelete(scheduleId: number): Promise<void> {
    try {
      await tasksStore.deleteSchedule(scheduleId);
      schedules = schedules.filter((s) => s.id !== scheduleId);
      onCountChange?.(schedules.length);
      if (editId === scheduleId) setFormVisible(false);
      showFeedback(`${t('删除')} #${scheduleId}`);
    } catch (err) {
      showFeedback(err instanceof Error ? err.message : t('操作失败'), true);
    }
  }
</script>

<section class="bf-sched" data-testid="schedules-tab">
  {#if isFormVisible}
    <ScheduleEditorForm
      {editId}
      bind:cronExpr
      bind:timezone
      bind:botId
      bind:promptText
      bind:enabled
      {projectBots}
      bind:promptInputEl
      onSubmit={handleUpsert}
      onCancel={() => setFormVisible(false)}
    />
  {/if}

  {#if feedback}
    <p class="bf-sc-fb" class:is-err={feedback.isError} class:is-toast={feedback.prominent && !feedback.isError} role={feedback.isError ? 'alert' : 'status'} data-testid="schedule-feedback">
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
        {@const botRunning = isTargetBotRunning(item.bot_id)}
        {@const runState = runStateById[item.id]}
        {@const statusBadge = formatScheduleStatusBadge(item.last_status)}
        <li class="bf-sc-row" data-testid="schedule-row-{item.id}">
          <div class="bf-sc-main">
            <div class="bf-sc-meta">
              <span class="bf-sc-badge" title={item.cron_or_sec}>{formatCronSummary(item.cron_or_sec)}</span>
              <span class="bf-sc-tz" data-testid="schedule-tz-{item.id}">{item.timezone || t('本机时区')}</span>
              <span class="bf-sc-bot">{bot?.name ?? `Bot #${item.bot_id}`}</span>
              {#if botRunning}
                <span class="bf-sc-running-badge" data-testid="schedule-bot-running-{item.id}">
                  <span class="bf-sc-running-dot" aria-hidden="true"></span>
                  {t('执行中')}
                </span>
              {/if}
              {#if statusBadge}
                <span class="bf-sc-status is-{statusBadge.tone}" data-testid="schedule-last-status-{item.id}">
                  {statusBadge.text}
                </span>
              {/if}
              <span data-testid="schedule-next-run-{item.id}">{t('下次运行')}: {formatMsTime(item.next_run_ms)}</span>
              {#if (item.last_run_ms ?? 0) > 0}
                <span data-testid="schedule-last-run-{item.id}">{t('上次运行')}: {formatMsTime(item.last_run_ms ?? 0)}</span>
              {/if}
              {#if (item.run_count ?? 0) > 0 || (item.skip_count ?? 0) > 0}
                <span data-testid="schedule-counts-{item.id}">
                  {t('累计运行')} {item.run_count ?? 0} · {t('累计跳过')} {item.skip_count ?? 0}
                </span>
              {/if}
            </div>
            <div class="bf-sc-text">{item.prompt_text}</div>
            {#if item.last_status === 'error' && item.last_error}
              <div class="bf-sc-err-line" data-testid="schedule-last-error-{item.id}">{item.last_error}</div>
            {/if}
          </div>
          <div class="bf-sc-actions">
            <button type="button" class="bf-sc-btn" class:is-triggering={runState === 'triggering'} class:is-triggered={runState === 'triggered'} disabled={Boolean(runState)} onclick={() => void handleRunNow(item)} data-testid="schedule-run-now-{item.id}">
              {runState === 'triggering' ? t('触发中…') : runState === 'triggered' ? t('已触发') : t('立即运行')}
            </button>
            <button type="button" class="bf-sc-btn" onclick={() => void handleToggle(item)} data-testid="schedule-toggle-{item.id}">
              {item.enabled ? t('暂停') : t('启用')}
            </button>
            <button type="button" class="bf-sc-btn" onclick={() => startEdit(item)}>{t('编辑')}</button>
            <button type="button" class="bf-sc-btn bf-sc-danger" onclick={() => void handleDelete(item.id)} data-testid="schedule-delete-{item.id}">
              {t('删除')}
            </button>
          </div>
        </li>
      {/each}
    </ul>
  {/if}
</section>

<style>
  .bf-sc-fb.is-toast { align-self: stretch; padding: 8px 12px; border-color: color-mix(in srgb, var(--color-success) 42%, transparent); background: color-mix(in srgb, var(--color-success) 12%, var(--color-surface-card)); color: var(--color-text-primary); font-weight: 500; }
  .bf-sc-btn.is-triggered { border-color: var(--color-success); background: color-mix(in srgb, var(--color-success) 16%, transparent); color: var(--color-success); font-weight: 600; }
  .bf-sc-btn:disabled { opacity: 0.72; cursor: default; }
  .bf-sc-running-badge { display: inline-flex; align-items: center; gap: 4px; padding: 1px 7px; border-radius: var(--radius-pill); background: var(--color-accent-subtle); color: var(--color-accent); font-size: 0.7rem; font-weight: 600; white-space: nowrap; }
  .bf-sc-running-dot { width: 6px; height: 6px; border-radius: var(--radius-pill); background: var(--color-accent); }
</style>

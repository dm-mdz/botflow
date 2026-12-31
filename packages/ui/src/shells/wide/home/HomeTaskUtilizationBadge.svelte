<script lang="ts">
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { formatLeadDuration, formatThroughputRate, tasksStore, type TaskThroughputWindow } from '../../../bindings/tasks.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { attachPopoverDismiss } from '../../../components/common';

  interface Props {
    projId: number;
    testIdPrefix?: string;
  }

  let { projId, testIdPrefix = 'htb' }: Props = $props();

  let open = $state(false);
  let saving = $state(false);
  let feedback = $state<string | null>(null);
  let draftBotIds = $state<number[]>([]);
  let btnEl = $state<HTMLButtonElement | undefined>(undefined);
  let popEl = $state<HTMLDivElement | undefined>(undefined);

  const util = $derived(projId > 0 ? tasksStore.utilizationByProj[projId] : undefined);
  const tp = $derived(util?.throughput);
  const tpCells = $derived<Array<{ key: string; label: string; count: number; win?: TaskThroughputWindow }>>(
    tp
      ? [
          { key: 'w1h', label: t('近 1h'), count: tp.completed_1h, win: tp.windows?.w1h },
          { key: 'today', label: t('今日'), count: tp.completed_today, win: tp.windows?.today },
          { key: 'w24h', label: t('近 24h'), count: tp.completed_24h, win: tp.windows?.w24h },
          { key: 'w7d', label: t('近 7d'), count: tp.completed_7d, win: tp.windows?.w7d },
        ]
      : [],
  );
  const rateLabel = $derived(tp ? formatThroughputRate(tp.rate_per_hour) : '');
  const pillLabel = $derived(
    !util
      ? ''
      : tp
        ? t('负载 {busy}/{total} · 任务 {rate}', { busy: util.effective_busy, total: util.effective_total, rate: rateLabel })
        : t('负载 {busy}/{total}', { busy: util.effective_busy, total: util.effective_total }),
  );
  const utilDetail = $derived.by(() => {
    if (!util) return '';
    const base = t('有效 {eb}/{et} ({ep}%) · 总 {tb}/{tt} ({tp}%)', {
      eb: util.effective_busy, et: util.effective_total, ep: util.effective_pct,
      tb: util.total_busy, tt: util.total_bots, tp: util.total_pct,
    });
    if (!tp) return base;
    const fp = tp.first_pass_pct !== undefined ? ` · ${t('一次通过率')} ${tp.first_pass_pct}%` : '';
    return `${base} · ${t('近 1h')} ${tp.completed_1h} · ${t('今日')} ${tp.completed_today} · ${t('近 24h')} ${tp.completed_24h} · ${t('近 7d')} ${tp.completed_7d}${fp}`;
  });
  const projBots = $derived(projId > 0 ? workspaceStore.botsByProject(projId, false) : []);

  function syncDraftFromUtil(): void {
    draftBotIds = [...(util?.excluded_bot_ids ?? [])];
  }

  function togglePopover(): void {
    if (!open) {
      syncDraftFromUtil();
      feedback = null;
    }
    open = !open;
  }

  function toggleBot(botId: number): void {
    draftBotIds = draftBotIds.includes(botId)
      ? draftBotIds.filter((id) => id !== botId)
      : [...draftBotIds, botId];
  }

  async function persistWhitelist(botIds: readonly number[]): Promise<void> {
    if (saving || projId <= 0) return;
    saving = true;
    feedback = null;
    try {
      const res = await tasksStore.saveUtilizationWhitelist(projId, [], botIds);
      if (res.conflict) {
        syncDraftFromUtil();
        feedback = t('白名单已被其他端更新，已自动刷新最新状态');
        return;
      }
      open = false;
    } catch (err) {
      syncDraftFromUtil();
      feedback = err instanceof Error ? err.message : t('保存失败');
    } finally {
      saving = false;
    }
  }

  $effect(() => {
    if (!open) return;
    return attachPopoverDismiss({
      id: `${testIdPrefix}-util-pop-${projId}`,
      getInsideElements: () => [btnEl, popEl],
      onClose: () => { open = false; },
    });
  });
</script>

{#if util}
  <div class="bf-htb-util-wrap">
    <button
      bind:this={btnEl}
      type="button"
      class="bf-htb-util-pill"
      aria-expanded={open}
      aria-haspopup="dialog"
      aria-label={utilDetail}
      title={utilDetail}
      data-testid="{testIdPrefix}-utilization-pill-{projId}"
      onclick={togglePopover}
    >
      {pillLabel}
    </button>

    {#if open}
      <div bind:this={popEl} class="bf-htb-util-pop" role="dialog" aria-label={t('有效利用率白名单')} data-testid="{testIdPrefix}-utilization-popover-{projId}">
        {#if tp}
          <div class="bf-tp-box" data-testid="{testIdPrefix}-util-throughput-{projId}">
            <div class="bf-tp-head">
              <span class="bf-htb-util-lbl">{t('任务吞吐量')}</span>
              <span class="bf-tp-rate">{rateLabel}</span>
            </div>
            <div class="bf-tp-grid">
              {#each tpCells as cell (cell.key)}
                <div class="bf-tp-cell" title={cell.win ? `${cell.label}: ${t('主 {top} / 子 {sub}', { top: cell.win.top_level, sub: cell.win.subtask })} · ${formatThroughputRate(cell.win.rate_per_hour)} · ${t('一次通过率')} ${cell.win.first_pass_pct}% · ${t('平均耗时')} ${formatLeadDuration(cell.win.avg_lead_ms)}` : `${cell.label}: ${cell.count}`}>
                  <span>{cell.label}</span>
                  <strong>{cell.count}</strong>
                  {#if cell.win}
                    <span class="bf-tp-sub">{formatThroughputRate(cell.win.rate_per_hour)}</span>
                  {/if}
                </div>
              {/each}
            </div>
            {#if tp.windows?.today}
              <div class="bf-tp-fp">
                <span>{t('主 {top} / 子 {sub}', { top: tp.windows.today.top_level, sub: tp.windows.today.subtask })}</span>
                <span>{t('平均耗时')} {formatLeadDuration(tp.windows.today.avg_lead_ms)}</span>
              </div>
            {/if}
            {#if tp.first_pass_pct !== undefined}
              <div class="bf-tp-fp">
                <span>{t('一次通过率')}</span>
                <strong>{tp.first_pass_pct}%</strong>
              </div>
            {/if}
          </div>
        {/if}

        <div class="bf-htb-util-head">
          <span class="bf-htb-util-title">{t('排除不计入有效利用率')}</span>
          <button type="button" class="bf-htb-util-reset" disabled={saving} data-testid="{testIdPrefix}-util-reset-{projId}" onclick={() => void persistWhitelist([])}>{t('重置')}</button>
        </div>
        {#if projBots.length > 0}
          <div class="bf-htb-util-sec">
            <span class="bf-htb-util-lbl">{t('按 Bot 排除')}</span>
            {#each projBots as bot (bot.id)}
              <label class="bf-htb-util-item">
                <input type="checkbox" checked={draftBotIds.includes(bot.id)} disabled={saving} data-testid="{testIdPrefix}-util-bot-{bot.id}" onchange={() => toggleBot(bot.id)} />
                <span>{bot.name}</span>
              </label>
            {/each}
          </div>
        {:else}
          <p class="bf-htb-util-fb">{isEn() ? 'No bots in this project' : '当前项目暂无可排除的 Bot'}</p>
        {/if}
        {#if feedback}<p class="bf-htb-util-fb" role="status" data-testid="{testIdPrefix}-util-feedback-{projId}">{feedback}</p>{/if}
        <div class="bf-htb-util-foot">
          <button type="button" class="bf-htb-mini" disabled={saving} onclick={() => { open = false; }}>{t('取消')}</button>
          <button type="button" class="bf-htb-mini is-pri" disabled={saving} data-testid="{testIdPrefix}-util-save-{projId}" onclick={() => void persistWhitelist(draftBotIds)}>{t('保存')}</button>
        </div>
      </div>
    {/if}
  </div>
{/if}

<style>
  .bf-tp-box {
    display: flex;
    flex-direction: column;
    gap: 6px;
    padding: 8px;
    border-radius: 10px;
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
  }
  .bf-tp-head, .bf-tp-fp {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 6px;
    font-size: 0.72rem;
    color: var(--color-text-secondary);
  }
  .bf-tp-rate {
    font-family: var(--font-mono);
    font-weight: 600;
    color: var(--color-accent);
  }
  .bf-tp-grid {
    display: grid;
    grid-template-columns: repeat(4, minmax(0, 1fr));
    gap: 4px;
  }
  .bf-tp-cell {
    display: flex;
    flex-direction: column;
    align-items: center;
    gap: 2px;
    padding: 4px 2px;
    border-radius: 8px;
    background: var(--color-surface-card);
    font-size: 0.66rem;
    color: var(--color-text-muted);
  }
  .bf-tp-cell strong, .bf-tp-fp strong {
    font-family: var(--font-mono);
    font-size: 0.74rem;
    color: var(--color-text-primary);
  }
  .bf-tp-sub {
    font-family: var(--font-mono);
    font-size: 0.62rem;
    color: var(--color-text-muted);
  }
</style>

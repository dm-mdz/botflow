<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import UiIcon from './UiIcon.svelte';
  import {
    PULL_REFRESHING_PX,
    PULL_THRESHOLD_PX,
    type PullRefreshPhase,
  } from './touch-pull-refresh';

  interface Props {
    phase: PullRefreshPhase;
    pullPx: number;
    testId?: string;
  }

  let { phase, pullPx, testId = 'pull-refresh-indicator' }: Props = $props();

  const active = $derived(phase !== 'idle' || pullPx > 0);
  const heightPx = $derived(
    phase === 'refreshing' ? Math.max(pullPx, PULL_REFRESHING_PX) : Math.max(0, pullPx),
  );
  const rotationDeg = $derived(
    Math.min(180, Math.round((Math.max(0, pullPx) / PULL_THRESHOLD_PX) * 180)),
  );
  const label = $derived(
    phase === 'refreshing'
      ? t('正在刷新…')
      : phase === 'armed'
        ? t('释放立即刷新')
        : t('下拉刷新'),
  );
</script>

<div
  class="bf-ptr-wrap"
  class:is-active={active}
  class:is-armed={phase === 'armed'}
  class:is-refreshing={phase === 'refreshing'}
  style:height="{heightPx}px"
  data-testid={testId}
  data-phase={phase}
  aria-hidden={!active}
>
  {#if active}
    <div class="bf-ptr-inner" role="status" aria-live="polite">
      <span
        class="bf-ptr-ico"
        class:is-spin={phase === 'refreshing'}
        style:transform={phase === 'refreshing' ? undefined : `rotate(${rotationDeg}deg)`}
      >
        <UiIcon name="refresh" size={14} />
      </span>
      <span class="bf-ptr-lbl">{label}</span>
    </div>
  {/if}
</div>

<style>
  .bf-ptr-wrap { flex-shrink: 0; width: 100%; overflow: hidden; display: flex; align-items: center; justify-content: center; pointer-events: none; transition: height 0.16s ease; }
  .bf-ptr-wrap.is-active:not(.is-refreshing) { transition: none; }
  .bf-ptr-inner { display: inline-flex; align-items: center; gap: 6px; font-size: 0.74rem; color: var(--color-text-muted); user-select: none; white-space: nowrap; }
  .bf-ptr-wrap.is-armed .bf-ptr-inner,
  .bf-ptr-wrap.is-refreshing .bf-ptr-inner { color: var(--color-accent); }
  .bf-ptr-ico { display: inline-flex; align-items: center; justify-content: center; }
  .bf-ptr-ico.is-spin { animation: bf-ptr-spin 0.8s linear infinite; }
  @keyframes bf-ptr-spin { from { transform: rotate(0deg); } to { transform: rotate(360deg); } }
</style>

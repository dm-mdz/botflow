<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import {
    PULL_REFRESHING_PX,
    PULL_THRESHOLD_PX,
    type PullRefreshPhase,
  } from './touch_pull_refresh';

  interface Props {
    phase: PullRefreshPhase;
    pullPx: number;
    testId?: string;
  }

  let { phase, pullPx, testId = 'pull-refresh-indicator' }: Props = $props();

  const RING_RADIUS = 7.2;
  const RING_CIRCUMFERENCE = 2 * Math.PI * RING_RADIUS;
  const active = $derived(phase !== 'idle' || pullPx > 0);
  const heightPx = $derived(
    phase === 'refreshing' ? Math.max(pullPx, PULL_REFRESHING_PX + 8) : Math.max(0, pullPx),
  );
  const progress = $derived(
    phase === 'refreshing' ? 0.72 : Math.max(0, Math.min(1, pullPx / PULL_THRESHOLD_PX)),
  );
  const arcOffset = $derived(
    Number((RING_CIRCUMFERENCE * (1 - Math.max(0.08, progress * 0.84))).toFixed(2)),
  );
  const pillScale = $derived(
    phase === 'armed' ? 1.04 : phase === 'refreshing' ? 1 : Number((0.88 + progress * 0.12).toFixed(3)),
  );
  const pillTranslateY = $derived(
    phase === 'armed' || phase === 'refreshing' ? 0 : Number(((1 - progress) * -3).toFixed(2)),
  );
  const pillOpacity = $derived(
    !active ? 0 : phase === 'armed' || phase === 'refreshing' ? 1 : Number(Math.max(0.18, Math.min(1, progress * 1.25)).toFixed(3)),
  );
  const labelOpacity = $derived(
    phase === 'armed' || phase === 'refreshing'
      ? 1
      : pullPx < 18
        ? 0
        : Number(Math.min(1, (pullPx - 18) / 18).toFixed(3)),
  );
  const ringRotateDeg = $derived(
    phase === 'refreshing' ? 0 : Math.round(progress * 180),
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
  data-progress={Math.round(progress * 100)}
  aria-hidden={!active}
>
  {#if active}
    <div
      class="bf-ptr-pill"
      role="status"
      aria-live="polite"
      style:transform="translate3d(0, {pillTranslateY}px, 0) scale({pillScale})"
      style:opacity={pillOpacity}
    >
      <span
        class="bf-ptr-ico"
        class:is-spin={phase === 'refreshing'}
        style:transform={phase === 'refreshing' ? undefined : `rotate(${ringRotateDeg}deg)`}
        aria-hidden="true"
      >
        <svg class="bf-ptr-svg" viewBox="0 0 20 20" width="18" height="18" data-icon="refresh" data-testid="{testId}-ring">
          <path
            class="bf-ptr-track"
            d="M 10 2.8 A 7.2 7.2 0 1 1 9.99 2.8"
            fill="none"
            stroke-width="1.9"
          />
          <path
            class="bf-ptr-arc"
            d="M 10 2.8 A 7.2 7.2 0 1 1 9.99 2.8"
            fill="none"
            stroke-width="2"
            stroke-linecap="round"
            stroke-dasharray={RING_CIRCUMFERENCE.toFixed(2)}
            stroke-dashoffset={arcOffset}
          />
        </svg>
      </span>
      <span class="bf-ptr-lbl" style:opacity={labelOpacity}>{label}</span>
    </div>
  {/if}
</div>

<style>
  .bf-ptr-wrap {
    flex-shrink: 0;
    width: 100%;
    overflow: hidden;
    box-sizing: border-box;
    display: flex;
    align-items: flex-end;
    justify-content: center;
    padding-bottom: 0;
    pointer-events: none;
    transition: height 0.24s cubic-bezier(0.22, 1, 0.36, 1), padding-bottom 0.24s cubic-bezier(0.22, 1, 0.36, 1);
  }
  .bf-ptr-wrap.is-active {
    padding-bottom: 6px;
  }
  .bf-ptr-wrap.is-refreshing {
    transition: height 0.28s cubic-bezier(0.34, 1.32, 0.64, 1);
  }
  .bf-ptr-wrap.is-active:not(.is-refreshing) {
    transition: none;
  }
  .bf-ptr-pill {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    padding: 4px 10px 4px 8px;
    border-radius: 999px;
    background: color-mix(in srgb, var(--color-surface-elevated) 76%, transparent);
    border: none;
    box-shadow: none;
    font-size: 0.72rem;
    font-weight: 500;
    letter-spacing: 0.01em;
    line-height: 1.2;
    color: var(--color-text-secondary);
    user-select: none;
    white-space: nowrap;
    will-change: transform, opacity;
    transition: transform 0.26s cubic-bezier(0.34, 1.32, 0.64, 1), opacity 0.18s ease, background-color 0.16s ease, color 0.16s ease;
  }
  .bf-ptr-wrap.is-active:not(.is-armed):not(.is-refreshing) .bf-ptr-pill {
    transition: background-color 0.16s ease, color 0.16s ease;
  }
  .bf-ptr-wrap.is-armed .bf-ptr-pill,
  .bf-ptr-wrap.is-refreshing .bf-ptr-pill {
    background: color-mix(in srgb, var(--color-accent) 12%, var(--color-surface-elevated));
    color: var(--color-accent);
  }
  .bf-ptr-ico {
    display: inline-flex;
    align-items: center;
    justify-content: center;
    width: 18px;
    height: 18px;
    flex-shrink: 0;
    will-change: transform;
  }
  .bf-ptr-svg {
    display: block;
    overflow: visible;
  }
  .bf-ptr-track {
    stroke: color-mix(in srgb, var(--color-border-strong) 48%, transparent);
  }
  .bf-ptr-arc {
    stroke: var(--color-text-secondary);
    transition: stroke 140ms ease;
  }
  .bf-ptr-wrap.is-armed .bf-ptr-arc,
  .bf-ptr-wrap.is-refreshing .bf-ptr-arc {
    stroke: var(--color-accent);
  }
  .bf-ptr-lbl {
    transition: opacity 0.14s ease;
  }
  .bf-ptr-ico.is-spin {
    animation: bf-ptr-spin 0.72s linear infinite;
  }
  @keyframes bf-ptr-spin {
    from { transform: rotate(0deg); }
    to { transform: rotate(360deg); }
  }
  @media (prefers-reduced-motion: reduce) {
    .bf-ptr-wrap, .bf-ptr-pill, .bf-ptr-lbl { transition: none; }
    .bf-ptr-ico.is-spin { animation-duration: 1.6s; }
  }
</style>

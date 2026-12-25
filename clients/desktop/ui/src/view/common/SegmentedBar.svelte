<script lang="ts">
  export type SegmentTone = 'accent' | 'ok' | 'warn' | 'danger' | 'muted';

  export interface StageSegmentItem {
    id: string;
    label: string;
    detail?: string;
    fillPct: number;
    tone: SegmentTone;
    active?: boolean;
  }

  interface Props {
    /** 0-100 percentage for fixed N-segment discrete bar mode (e.g. 5-segment quota / context bar). */
    percent?: number;
    /** Number of equal discrete cells in percentage mode (default 5). */
    segments?: number;
    /** Tone in percentage mode. */
    tone?: SegmentTone;
    /** Height in px for the bar cells (default 6). */
    height?: number;
    /** Gap in px between discrete cells (default 4). */
    gap?: number;
    /** Multi-stage mode (e.g. project phases / task progress). */
    stages?: readonly StageSegmentItem[];
    /** Optional aria-label. */
    ariaLabel?: string;
  }

  let {
    percent = 0,
    segments = 4,
    tone = 'accent',
    height = 6,
    gap = 4,
    stages,
    ariaLabel = '进度条',
  }: Props = $props();

  const discreteCells = $derived.by(() => {
    const count = Math.max(1, Math.round(segments));
    const clamped = Math.max(0, Math.min(100, Number.isFinite(percent) ? percent : 0));
    const step = 100 / count;
    const out: number[] = [];
    for (let i = 0; i < count; i += 1) {
      const start = i * step;
      const cellFill = Math.max(0, Math.min(100, ((clamped - start) / step) * 100));
      out.push(Math.round(cellFill));
    }
    return out;
  });
</script>

{#if stages && stages.length > 0}
  <div
    class="bf-seg-stages"
    style:grid-template-columns="repeat({stages.length}, minmax(0, 1fr))"
    role="group"
    aria-label={ariaLabel}
    data-testid="segmented-stage-bar"
  >
    {#each stages as stage (stage.id)}
      <div class="bf-seg-stage" class:is-active={stage.active}>
        <div class="bf-seg-cell" style:height="{height}px">
          {#if stage.fillPct > 0}
            <div
              class="bf-seg-fill is-{stage.tone}"
              style:width="{Math.max(0, Math.min(100, stage.fillPct))}%"
            ></div>
          {/if}
        </div>
        <div class="bf-seg-lbl" class:is-active={stage.active} class:is-danger={stage.tone === 'danger'}>
          <span class="bf-seg-name" title={stage.label}>{stage.label}</span>
          {#if stage.detail}
            <span class="bf-seg-detail">{stage.detail}</span>
          {/if}
        </div>
      </div>
    {/each}
  </div>
{:else}
  <div
    class="bf-seg-bar"
    style:grid-template-columns="repeat({discreteCells.length}, minmax(0, 1fr))"
    style:gap="{gap}px"
    role="progressbar"
    aria-label={ariaLabel}
    aria-valuemin={0}
    aria-valuemax={100}
    aria-valuenow={Math.round(Math.max(0, Math.min(100, percent)))}
    data-testid="segmented-bar"
  >
    {#each discreteCells as fill, idx (idx)}
      <div class="bf-seg-cell" style:height="{height}px" data-testid="segmented-bar-cell">
        {#if fill > 0}
          <div class="bf-seg-fill is-{tone}" style:width="{fill}%"></div>
        {/if}
      </div>
    {/each}
  </div>
{/if}

<style>
  .bf-seg-bar {
    display: grid;
    gap: 4px;
    width: 100%;
  }

  .bf-seg-stages {
    display: grid;
    gap: 6px;
    width: 100%;
  }

  .bf-seg-stage {
    display: flex;
    flex-direction: column;
    gap: 5px;
    min-width: 0;
  }

  .bf-seg-cell {
    width: 100%;
    border-radius: 3px;
    background: var(--color-border-strong, rgba(127, 136, 154, 0.22));
    overflow: hidden;
  }

  .bf-seg-fill {
    height: 100%;
    border-radius: 3px;
    transition: width 0.2s ease;
    background: var(--color-accent, #2563eb);
  }

  .bf-seg-fill.is-ok {
    background: var(--color-success, #16a34a);
  }

  .bf-seg-fill.is-warn {
    background: var(--color-warning, #d97706);
  }

  .bf-seg-fill.is-danger {
    background: var(--color-danger, #dc2626);
  }

  .bf-seg-fill.is-muted {
    background: var(--color-text-muted, #94a3b8);
  }

  .bf-seg-lbl {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 4px;
    font-size: 11px;
    color: var(--color-text-muted, #7b8494);
    min-width: 0;
  }

  .bf-seg-lbl.is-active {
    color: var(--color-text-primary, #181c24);
    font-weight: 600;
  }

  .bf-seg-lbl.is-danger {
    color: var(--color-danger, #dc2626);
  }

  .bf-seg-name {
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }

  .bf-seg-detail {
    flex-shrink: 0;
    font-variant-numeric: tabular-nums;
  }
</style>

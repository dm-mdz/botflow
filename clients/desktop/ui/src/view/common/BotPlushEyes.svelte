<script lang="ts">
  import {
    PLUSH_VIEWBOX_SIZE,
    type EyeExpressionMode,
    type PlushEyeCoord,
  } from './plush-motion.js';

  interface Props {
    eyeCoords: readonly PlushEyeCoord[];
    eyeExpr: EyeExpressionMode;
    layerPx: number;
  }

  let { eyeCoords, eyeExpr, layerPx }: Props = $props();
</script>

<svg
  class="bf-plush-eyes"
  viewBox="0 0 {PLUSH_VIEWBOX_SIZE} {PLUSH_VIEWBOX_SIZE}"
  style:width="{layerPx}px"
  style:height="{layerPx}px"
  aria-hidden="true"
>
  <g class="bf-eye-track">
    <g class="bf-eye-glance">
      {#each eyeCoords as [cx, cy, rx, ry], idx (`eye-${idx}`)}
        {@const useRy = eyeExpr === 'round' ? rx * 1.15 : eyeExpr === 'focus' ? ry * 0.86 : ry}
        <g class="bf-eye-socket" style:transform-origin="{cx}px {cy}px">
          {#if eyeExpr === 'smile'}
            <path
              class="bf-plush-eye-arc"
              d="M {cx - rx * 1.15} {cy + ry * 0.25} Q {cx} {cy - ry * 0.85} {cx + rx * 1.15} {cy +
                ry * 0.25}"
              stroke-width={Math.max(5.5, rx * 0.72)}
            />
          {:else if eyeExpr === 'bewildered'}
            <ellipse
              class="bf-plush-eye-ink"
              {cx}
              {cy}
              rx={rx * 1.05}
              ry={ry * 0.62}
              transform="rotate({idx === 0 ? -12 : 12} {cx} {cy})"
            />
          {:else}
            <ellipse
              class="bf-plush-eye-ink"
              {cx}
              cy={eyeExpr === 'thinking' ? cy - 5 : cy}
              {rx}
              ry={useRy}
            />
            {#if eyeExpr === 'sparkle' || eyeExpr === 'thinking' || eyeExpr === 'focus' || eyeExpr === 'open'}
              <circle
                class="bf-plush-eye-shine"
                cx={cx - rx * 0.28}
                cy={(eyeExpr === 'thinking' ? cy - 5 : cy) - useRy * 0.3}
                r={Math.max(2.5, rx * 0.36)}
              />
            {/if}
          {/if}
        </g>
      {/each}
    </g>
  </g>
</svg>

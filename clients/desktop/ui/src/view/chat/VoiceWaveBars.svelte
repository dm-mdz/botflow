<script lang="ts">
  import { IDLE_BARS, type VoiceWaveBars5 } from './voice-wave-meter';

  interface Props {
    mode: 'wave' | 'ring';
    bars?: VoiceWaveBars5;
  }

  const BAR_X = [2.2, 5.6, 9.0, 12.4, 15.8] as const;
  const BAR_OPACITY = [0.72, 0.88, 1.0, 0.88, 0.72] as const;

  let { mode, bars = IDLE_BARS }: Props = $props();
</script>

{#if mode === 'wave'}
  <svg
    class="bf-voice-wave-svg"
    viewBox="0 0 18 18"
    width="18"
    height="18"
    aria-hidden="true"
    data-testid="composer-voice-wave"
  >
    {#each BAR_X as x, idx (x)}
      {@const val = bars[idx] ?? IDLE_BARS[idx]}
      {@const half = Math.max(0.55, val * 6.0)}
      <line
        class="bf-voice-wave-bar"
        x1={x}
        y1={(9 - half).toFixed(2)}
        x2={x}
        y2={(9 + half).toFixed(2)}
        stroke="currentColor"
        stroke-width="1.85"
        stroke-linecap="round"
        opacity={BAR_OPACITY[idx]}
      />
    {/each}
  </svg>
{:else}
  <span class="bf-voice-ring" data-testid="composer-voice-transcribing" aria-hidden="true">
    <svg class="bf-voice-ring-svg" viewBox="0 0 18 18" width="16" height="16">
      <circle class="bf-voice-ring-track" cx="9" cy="9" r="6" />
      <circle class="bf-voice-ring-arc" cx="9" cy="9" r="6" />
    </svg>
  </span>
{/if}

<script lang="ts">
  import type { BotAvatarStatus } from './bot_poke_lines';

  interface Props {
    isCombo: boolean;
    propsVisible: boolean;
    propState: string;
    hasDirectorStar: boolean;
    effectiveStatus: BotAvatarStatus | null;
    statusTitle: string;
  }

  let {
    isCombo,
    propsVisible,
    propState,
    hasDirectorStar,
    effectiveStatus,
    statusTitle,
  }: Props = $props();
</script>

{#if isCombo}
  <span class="bf-prop bf-prop-sparkle" data-testid="bot-combo-sparkle">✦</span>
{:else if propsVisible}
  {#if propState === 'busy'}
    <span class="bf-prop bf-prop-laptop" data-testid="bot-prop-laptop">
      <span class="bf-prop-laptop-line"></span>
      <span class="bf-prop-laptop-line is-short"></span>
    </span>
  {:else if propState === 'thinking'}
    <span class="bf-prop bf-prop-think" data-testid="bot-prop-think">
      <span class="bf-prop-dot"></span><span class="bf-prop-dot"></span><span class="bf-prop-dot"></span>
    </span>
  {:else if propState === 'waiting'}
    <span class="bf-prop bf-prop-wait" data-testid="bot-prop-wait">!</span>
  {:else if propState === 'error'}
    <span class="bf-prop bf-prop-error" data-testid="bot-prop-error">!</span>
  {:else if propState === 'done'}
    <span class="bf-prop bf-prop-sparkle" data-testid="bot-prop-sparkle">✦</span>
  {/if}
{/if}

{#if hasDirectorStar}
  <span class="bf-avatar-director-star" data-testid="bot-director-star" aria-hidden="true">
    <svg viewBox="0 0 24 24" class="bf-director-star-svg" aria-hidden="true">
      <path
        d="M12 17.27l4.15 2.51c.76.46 1.69-.22 1.49-1.08l-1.1-4.72 3.67-3.18c.67-.58.31-1.68-.57-1.75l-4.83-.41-1.89-4.46c-.34-.81-1.5-.81-1.84 0L9.19 8.63l-4.83.41c-.88.07-1.24 1.17-.57 1.75l3.67 3.18-1.1 4.72c-.2.86.73 1.54 1.49 1.08l4.15-2.51z"
      />
    </svg>
  </span>
{/if}

{#if effectiveStatus}
  <span
    class="bf-avatar-badge bf-badge-{effectiveStatus}"
    data-status={effectiveStatus}
    data-testid="bot-status-dot"
    title={statusTitle}
  ></span>
{/if}

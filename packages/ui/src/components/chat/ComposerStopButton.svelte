<script lang="ts">
  import { presenceStore } from '../../bindings/presence.svelte';
  import { streamStore } from '../../bindings/stream.svelte';
  import { UiIcon } from '../common';
  import { isComposerConvStreaming } from './composer_selection';
  import { cancelActiveTurn } from './chat_timeline_merge';

  interface Props {
    convId: number;
    botId?: number;
    onStopTurn?: () => void | Promise<void>;
  }

  let { convId, botId = 0, onStopTurn }: Props = $props();
  let isStopping = $state(false);

  const activeTurn = $derived(streamStore.get(convId));
  const presenceEntry = $derived(botId > 0 ? presenceStore.get(botId) : null);
  const canStop = $derived(
    Boolean(activeTurn?.active) ||
      Boolean(
        presenceEntry?.canStop &&
          (!presenceEntry.activeConvId || presenceEntry.activeConvId === convId),
      ) ||
      isComposerConvStreaming({ convId, streamState: activeTurn, presenceEntry }),
  );

  async function handleStop(): Promise<void> {
    if (!canStop || isStopping) return;
    isStopping = true;
    try {
      if (onStopTurn) await onStopTurn();
      else await cancelActiveTurn(convId, botId || activeTurn?.botId || 0);
    } catch (err) {
      // Allow retry on failure
      void err;
    } finally {
      isStopping = false;
    }
  }
</script>

{#if canStop}
  <button
    type="button"
    class="bf-cp-stop"
    class:is-stopping={isStopping}
    aria-label={isStopping ? '正在停止生成' : '停止生成'}
    data-testid="composer-stop-btn"
    disabled={isStopping}
    onclick={() => void handleStop()}
  >
    <UiIcon name="stop" size={14} filled={true} />
  </button>
{/if}

<script lang="ts">
  import { ErrorFallback } from '../components/common';
  import BoundaryCrashChild from './BoundaryCrashChild.svelte';

  let crashFlag = $state(true);
  let siblingClicks = $state(0);

  function handleRetry(reset: () => void): void {
    crashFlag = false;
    reset();
  }
</script>

<div class="bf-boundary-harness">
  <section data-testid="isolated-region">
    <svelte:boundary>
      <BoundaryCrashChild shouldCrash={crashFlag} />
      {#snippet failed(err, reset)}
        <ErrorFallback panelName="主工作区" error={err} onReset={() => handleRetry(reset)} />
      {/snippet}
    </svelte:boundary>
  </section>

  <aside data-testid="sibling-region">
    <button
      type="button"
      data-testid="sibling-counter-btn"
      onclick={() => {
        siblingClicks += 1;
      }}
    >
      sibling:{siblingClicks}
    </button>
  </aside>
</div>

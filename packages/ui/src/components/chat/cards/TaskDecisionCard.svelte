<script lang="ts">
  import type {
    InteractionHostContext,
    InteractionReceipt,
    InteractionRequest,
  } from '../../../lib/interaction_registry';
  import type { TaskDecision } from '../../../bindings/tasks.svelte';
  import StructuredQuestionCard from './StructuredQuestionCard.svelte';

  interface Props {
    decision?: TaskDecision;
    request?: InteractionRequest;
    context?: InteractionHostContext;
    onReceipt?: (receipt: InteractionReceipt) => Promise<void>;
  }

  let { decision, request, context, onReceipt }: Props = $props();
</script>

{#if decision || request?.decision || request?.todo}
  <StructuredQuestionCard {decision} {request} {context} {onReceipt} />
{/if}

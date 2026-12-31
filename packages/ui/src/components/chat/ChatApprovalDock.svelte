<script lang="ts">
  import type { WorkbenchTab } from '../../bindings/router.svelte';
  import InteractionHost from './InteractionHost.svelte';

  interface Props {
    projId: number;
    convId: number;
    botId?: number;
    onOpenWorkbenchTab: (tab: WorkbenchTab) => void;
  }

  let { projId, convId, botId, onOpenWorkbenchTab }: Props = $props();
</script>

<InteractionHost {projId} {convId} {botId} {onOpenWorkbenchTab} />

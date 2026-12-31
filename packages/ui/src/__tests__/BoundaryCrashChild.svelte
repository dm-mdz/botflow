<script lang="ts">
  interface Props {
    shouldCrash: boolean;
    crashMessage?: string;
  }

  let { shouldCrash, crashMessage = 'panel render boom' }: Props = $props();

  const statusText = $derived.by(() => {
    if (shouldCrash) {
      throw new Error(crashMessage);
    }
    return '主面板正常内容';
  });
</script>

<div data-testid="healthy-child">{statusText}</div>

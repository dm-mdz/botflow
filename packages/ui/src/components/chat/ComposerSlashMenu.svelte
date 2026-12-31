<script lang="ts">
  interface SlashItem {
    name: string;
    layer: string;
    description: string;
  }

  interface Props {
    items: readonly SlashItem[];
    onPick: (name: string) => void;
  }

  let { items, onPick }: Props = $props();
</script>

{#if items.length > 0}
  <div class="slash-menu" role="listbox" aria-label="斜杠命令补全">
    {#each items as cmd (`${cmd.layer}:${cmd.name}`)}
      <button type="button" class="slash-item" onclick={() => onPick(cmd.name)}>
        <span class="slash-name">/{cmd.name}</span>
        <span class="slash-layer">{cmd.layer}</span>
        <span class="slash-desc">{cmd.description}</span>
      </button>
    {/each}
  </div>
{/if}

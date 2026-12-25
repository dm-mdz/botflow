<script lang="ts">
  import { ICON_NODES, SOLID_FILL_ICONS, type IconName, type IconNode } from './icon-paths';

  interface Props {
    name: IconName;
    size?: number;
    strokeWidth?: number;
    filled?: boolean;
  }

  let { name, size = 16, strokeWidth = 1.75, filled = false }: Props = $props();

  const node = $derived<IconNode>(ICON_NODES[name] ?? []);
  const isSolid = $derived(filled && SOLID_FILL_ICONS.has(name));
  const effectiveStrokeWidth = $derived(filled && !isSolid ? strokeWidth + 0.35 : strokeWidth);
</script>

<svg
  class="bf-ui-icon"
  class:is-filled={filled}
  data-icon={name}
  viewBox="0 0 24 24"
  width={size}
  height={size}
  fill={isSolid ? 'currentColor' : 'none'}
  stroke="currentColor"
  stroke-width={effectiveStrokeWidth}
  stroke-linecap="round"
  stroke-linejoin="round"
  aria-hidden="true"
>
  {#each node as [tag, attrs], idx (idx)}
    {#if tag === 'path'}
      <path {...attrs} />
    {:else if tag === 'circle'}
      <circle {...attrs} />
    {:else if tag === 'rect'}
      <rect {...attrs} />
    {:else if tag === 'line'}
      <line {...attrs} />
    {:else if tag === 'polyline'}
      <polyline {...attrs} />
    {:else if tag === 'polygon'}
      <polygon {...attrs} />
    {:else if tag === 'ellipse'}
      <ellipse {...attrs} />
    {/if}
  {/each}
</svg>

<style>
  .bf-ui-icon {
    display: inline-block;
    flex-shrink: 0;
    vertical-align: middle;
  }
</style>

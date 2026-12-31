<script lang="ts">
  import { workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
  import BotAvatar from './BotAvatar.svelte';

  interface Props {
    botIds?: readonly (number | string)[];
    memberBotIds?: readonly (number | string)[];
    size?: number;
  }

  let { botIds, memberBotIds, size = 28 }: Props = $props();

  const effectiveBotIds = $derived(botIds ?? memberBotIds ?? []);

  const members = $derived.by<BotItem[]>(() => {
    const out: BotItem[] = [];
    for (const rawId of effectiveBotIds) {
      const id = typeof rawId === 'number' ? rawId : Number(rawId);
      const b = Number.isFinite(id) && id > 0 ? workspaceStore.getBot(id) : undefined;
      if (b) out.push(b);
      if (out.length >= 4) break;
    }
    return out;
  });

  const cellSize = $derived(Math.max(12, Math.round(size * 0.56)));
</script>

<span
  class="bf-grp-ava"
  class:is-single={members.length <= 1}
  style:width="{size}px"
  style:height="{size}px"
  aria-hidden="true"
>
  {#if members.length === 0}
    <BotAvatar name="Group" size={Math.round(size * 0.85)} animated={false} showProps={false} showStatus={false} />
  {:else if members.length === 1 && members[0]}
    <BotAvatar
      botId={members[0].id}
      name={members[0].name}
      vendor={members[0].vendor}
      size={Math.round(size * 0.9)}
      animated={false}
      showProps={false}
      showStatus={false}
    />
  {:else}
    {#each members as bot, idx (bot.id)}
      <span class="bf-grp-cell bf-pos-{idx}">
        <BotAvatar
          botId={bot.id}
          name={bot.name}
          vendor={bot.vendor}
          size={cellSize}
          animated={false}
          showProps={false}
          showStatus={false}
        />
      </span>
    {/each}
  {/if}
</span>

<style>
  .bf-grp-ava {
    position: relative;
    isolation: isolate;
    display: inline-flex;
    align-items: center;
    justify-content: center;
    flex-shrink: 0;
    border-radius: var(--radius-md);
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    overflow: hidden;
  }
  .bf-grp-cell {
    position: absolute;
    display: inline-flex;
    align-items: center;
    justify-content: center;
    transition: transform 0.2s ease;
  }
  .bf-pos-0 {
    top: -1px;
    left: -1px;
    transform: rotate(-7deg);
    z-index: 2;
  }
  .bf-pos-1 {
    top: -1px;
    right: -1px;
    transform: rotate(7deg);
    z-index: 3;
  }
  .bf-pos-2 {
    bottom: -2px;
    left: -1px;
    transform: rotate(6deg);
    z-index: 4;
  }
  .bf-pos-3 {
    bottom: -2px;
    right: -1px;
    transform: rotate(-6deg);
    z-index: 5;
  }
  .bf-grp-ava:hover .bf-pos-0 {
    transform: translate(-1px, -1px) rotate(-10deg) scale(1.06);
  }
  .bf-grp-ava:hover .bf-pos-1 {
    transform: translate(1px, -1px) rotate(10deg) scale(1.06);
  }
  .bf-grp-ava:hover .bf-pos-2 {
    transform: translate(-1px, 1px) rotate(9deg) scale(1.06);
  }
  .bf-grp-ava:hover .bf-pos-3 {
    transform: translate(1px, 1px) rotate(-9deg) scale(1.06);
  }
</style>

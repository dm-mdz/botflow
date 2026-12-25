<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { overlayGate } from '../../stores/overlay_gate.svelte';
  import type { BotItem } from '../../stores/workspace.svelte';
  import BotAvatar from '../common/BotAvatar.svelte';

  interface Props {
    open: boolean;
    items: readonly BotItem[];
    selectedIndex: number;
    onPick: (bot: BotItem) => void;
    onHover?: (idx: number) => void;
  }

  let { open, items, selectedIndex, onPick, onHover }: Props = $props();

  $effect(() => {
    if (open && items.length > 0) {
      return overlayGate.acquire('composer-mention-menu');
    }
  });
</script>

{#if open && items.length > 0}
  <div
    class="bf-mention-menu"
    role="listbox"
    aria-label={t('选择要提及的机器人')}
    data-testid="composer-mention-menu"
  >
    {#each items as bot, idx (bot.id)}
      <button
        type="button"
        role="option"
        aria-selected={idx === selectedIndex}
        class="bf-mention-item"
        class:is-active={idx === selectedIndex}
        data-testid={`mention-item-${bot.id}`}
        onmouseenter={() => onHover?.(idx)}
        onmousedown={(ev) => {
          ev.preventDefault();
          onPick(bot);
        }}
      >
        <BotAvatar botId={bot.id} name={bot.name} vendor={bot.vendor} size={22} showStatus={false} />
        <span class="bf-mention-name">{bot.name}</span>
        {#if bot.role}
          <span class="bf-mention-role">{bot.role}</span>
        {/if}
      </button>
    {/each}
  </div>
{/if}

<style>
  .bf-mention-menu {
    position: absolute;
    left: 0;
    right: 0;
    bottom: calc(100% + 8px);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    border-radius: var(--radius-md);
    box-shadow: var(--shadow-float);
    padding: 4px;
    z-index: var(--z-popover);
    max-height: 220px;
    overflow-y: auto;
  }
  .bf-mention-item {
    width: 100%;
    border: none;
    background: transparent;
    display: flex;
    align-items: center;
    gap: 8px;
    padding: 6px 8px;
    border-radius: var(--radius-sm);
    text-align: left;
    color: var(--color-text-primary);
    cursor: pointer;
    font-size: 0.8rem;
  }
  .bf-mention-item:hover,
  .bf-mention-item.is-active {
    background: var(--color-surface-hover);
  }
  .bf-mention-name {
    font-weight: 600;
  }
  .bf-mention-role {
    color: var(--color-text-muted);
    font-size: 0.74rem;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
</style>

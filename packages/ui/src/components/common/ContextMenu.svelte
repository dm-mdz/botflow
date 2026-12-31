<script module lang="ts">
  let nextMenuSeq = 0;
</script>

<script lang="ts">
  import './context_menu.css';
  import { untrack } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { overlayGate } from '../../bindings/overlay_gate.svelte';
  import type { ContextMenuItem as MenuItem } from './context_menu_types';
  import { dismissAllPopovers } from './popover_dismiss';
  import type { QuickReactionDef } from './quick_reactions';
  import UiIcon from './UiIcon.svelte';

  export type ContextMenuItem = MenuItem;

  interface Props {
    open: boolean;
    x: number;
    y: number;
    header?: string;
    items: readonly ContextMenuItem[];
    quickReactions?: readonly QuickReactionDef[];
    overlayId?: string;
    onSelect?: (id: string) => void;
    onSelectReaction?: (reactionId: string) => void;
    onClose: () => void;
  }

  let {
    open,
    x,
    y,
    header,
    items,
    quickReactions,
    overlayId = 'context-menu',
    onSelect,
    onSelectReaction,
    onClose,
  }: Props = $props();

  let menuEl: HTMLDivElement | undefined = $state();
  let previousFocus: HTMLElement | null = null;
  let openSubId = $state<string | null>(null);
  let activeIdx = $state(-1);
  let clampedX = $state(0);
  let clampedY = $state(0);
  let flipSubLeft = $state(false);

  const actionableItems = $derived(items.filter((it) => !it.divider && !it.disabled));

  function portalToBody(node: HTMLElement): { destroy: () => void } {
    if (typeof document !== 'undefined' && document.body && node.parentElement !== document.body) {
      document.body.appendChild(node);
    }
    return {
      destroy() {
        node.remove();
      },
    };
  }

  function clampCoords(rawX: number, rawY: number, el?: HTMLDivElement): void {
    const pad = 8;
    const vw = typeof window !== 'undefined' && window.innerWidth > 0 ? window.innerWidth : 1280;
    const vh = typeof window !== 'undefined' && window.innerHeight > 0 ? window.innerHeight : 800;
    const rect = el?.getBoundingClientRect();
    const w = rect && rect.width > 0 ? rect.width : 220;
    const h = rect && rect.height > 0 ? rect.height : Math.min(420, items.length * 34 + 24);
    clampedX = Math.max(pad, Math.min(rawX, vw - w - pad));
    clampedY = Math.max(pad, Math.min(rawY, vh - h - pad));
    flipSubLeft = clampedX + w + 180 > vw;
  }

  $effect(() => {
    if (!open) {
      untrack(() => { openSubId = null; });
      return;
    }
    const token = `${overlayId}:${++nextMenuSeq}`;
    const curX = x;
    const curY = y;

    untrack(() => {
      dismissAllPopovers(token);
      openSubId = null;
      activeIdx = -1;
      clampCoords(curX, curY, menuEl);
      previousFocus =
        typeof document !== 'undefined' && document.activeElement instanceof HTMLElement
          ? document.activeElement
          : null;
      void overlayGate.acquire(token);
      queueMicrotask(() => {
        clampCoords(curX, curY, menuEl);
        menuEl?.focus();
      });
    });

    const handleKeyDown = (ev: KeyboardEvent): void => {
      if (ev.key === 'Escape') {
        ev.preventDefault();
        onClose();
        return;
      }
      if (actionableItems.length === 0) return;
      if (ev.key === 'ArrowDown') {
        ev.preventDefault();
        activeIdx = (activeIdx + 1) % actionableItems.length;
      } else if (ev.key === 'ArrowUp') {
        ev.preventDefault();
        activeIdx = activeIdx <= 0 ? actionableItems.length - 1 : activeIdx - 1;
      } else if (ev.key === 'Enter' && activeIdx >= 0 && activeIdx < actionableItems.length) {
        ev.preventDefault();
        handleItemClick(actionableItems[activeIdx]!);
      }
    };

    const handlePointerDown = (ev: Event): void => {
      if (menuEl && ev.target instanceof Node && !menuEl.contains(ev.target)) {
        onClose();
      }
    };

    if (typeof window !== 'undefined' && typeof document !== 'undefined') {
      window.addEventListener('keydown', handleKeyDown);
      document.addEventListener('pointerdown', handlePointerDown, true);
      document.addEventListener('mousedown', handlePointerDown, true);
    }

    return () => {
      if (typeof window !== 'undefined' && typeof document !== 'undefined') {
        window.removeEventListener('keydown', handleKeyDown);
        document.removeEventListener('pointerdown', handlePointerDown, true);
        document.removeEventListener('mousedown', handlePointerDown, true);
      }
      untrack(() => {
        void overlayGate.release(token);
        previousFocus?.focus();
        previousFocus = null;
      });
    };
  });

  function handleItemClick(item: ContextMenuItem): void {
    if (item.disabled) return;
    if (item.children && item.children.length > 0) {
      openSubId = openSubId === item.id ? null : item.id;
      return;
    }
    item.onClick?.();
    onSelect?.(item.id);
    onClose();
  }

  function handleReactionClick(emoji: string): void {
    onSelectReaction?.(emoji);
    onClose();
  }
</script>

{#if open}
  <div
    use:portalToBody
    bind:this={menuEl}
    class="bf-context-menu"
    role="menu"
    aria-label={header ?? t('操作菜单')}
    tabindex="-1"
    data-testid="context-menu"
    style:left="{clampedX}px"
    style:top="{clampedY}px"
  >
    {#if header}
      <div class="bf-menu-header" title={header}>{header}</div>
    {/if}

    {#if quickReactions && quickReactions.length > 0}
      <div class="bf-menu-reactions" role="group" aria-label={t('快捷回应')}>
        {#each quickReactions as reaction (reaction.id)}
          <button
            type="button"
            class="bf-menu-react-btn"
            data-testid="ctx-react-{reaction.id}"
            aria-label={t(reaction.label)}
            title={t(reaction.label)}
            onclick={() => handleReactionClick(reaction.id)}
          >
            <UiIcon name={reaction.icon} size={15} />
          </button>
        {/each}
      </div>
    {/if}

    {#each items as item (item.id)}
      {#if item.divider}
        <div class="bf-menu-divider" role="separator"></div>
      {:else}
        <div
          class="bf-menu-row"
          role="none"
          onmouseenter={() => {
            openSubId = item.children && item.children.length > 0 ? item.id : null;
          }}
        >
          <button
            type="button"
            class="bf-menu-item"
            class:bf-menu-item-danger={item.danger === true}
            class:is-sub-open={openSubId === item.id}
            role="menuitem"
            data-testid="ctx-item-{item.id}"
            disabled={item.disabled}
            title={item.hint ?? item.label}
            onclick={() => handleItemClick(item)}
          >
            <span class="bf-menu-label">
              {#if item.icon}<UiIcon name={item.icon} size={14} />{/if}
              <span>{item.label ?? ''}</span>
            </span>
            <span class="bf-menu-trail">
              {#if item.hint}<span>{item.hint}</span>{/if}
              {#if item.checked}<span class="bf-menu-check"><UiIcon name="check" size={12} /></span>{/if}
              {#if item.children && item.children.length > 0}<span>▸</span>{/if}
            </span>
          </button>

          {#if item.children && item.children.length > 0 && openSubId === item.id}
            <div class="bf-submenu" class:is-left={flipSubLeft} role="menu" aria-label={item.label ?? ''}>
              {#each item.children as child (child.id)}
                {#if child.divider}
                  <div class="bf-menu-divider" role="separator"></div>
                {:else}
                  <button
                    type="button"
                    class="bf-menu-item"
                    class:bf-menu-item-danger={child.danger === true}
                    role="menuitem"
                    data-testid="ctx-item-{child.id}"
                    disabled={child.disabled}
                    title={child.hint ?? child.label}
                    onclick={() => handleItemClick(child)}
                  >
                    <span class="bf-menu-label">{child.label ?? ''}</span>
                    <span class="bf-menu-trail">
                      {#if child.checked}<span class="bf-menu-check"><UiIcon name="check" size={12} /></span>{/if}
                    </span>
                  </button>
                {/if}
              {/each}
            </div>
          {/if}
        </div>
      {/if}
    {/each}
  </div>
{/if}

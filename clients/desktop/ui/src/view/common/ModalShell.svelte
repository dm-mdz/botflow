<script module lang="ts">
  let nextModalSeq = 0;
</script>

<script lang="ts">
  import { untrack, type Snippet } from 'svelte';
  import { overlayGate } from '../../stores/overlay_gate.svelte';
  import { routerStore } from '../../stores/router.svelte';

  interface Props {
    open: boolean;
    title: string;
    overlayId?: string;
    size?: 'md' | 'lg';
    onClose: () => void;
    children: Snippet;
  }

  let { open, title, overlayId = 'modal-shell', size = 'md', onClose, children }: Props = $props();

  let dialogEl: HTMLDivElement | undefined = $state();
  let previousFocus: HTMLElement | null = null;

  $effect(() => {
    if (!open) return;
    const token = `${overlayId}:${++nextModalSeq}`;

    untrack(() => {
      previousFocus =
        typeof document !== 'undefined' && document.activeElement instanceof HTMLElement
          ? document.activeElement
          : null;
      void overlayGate.acquire(token);
      queueMicrotask(() => {
        dialogEl?.focus();
      });
    });

    const handleKeyDown = (ev: KeyboardEvent): void => {
      if (ev.key === 'Escape' && routerStore.secureStoreTodoId === null) {
        ev.preventDefault();
        onClose();
      }
    };

    if (typeof window !== 'undefined') {
      window.addEventListener('keydown', handleKeyDown);
    }

    return () => {
      if (typeof window !== 'undefined') {
        window.removeEventListener('keydown', handleKeyDown);
      }
      untrack(() => {
        void overlayGate.release(token);
        previousFocus?.focus();
        previousFocus = null;
      });
    };
  });

  function handleBackdropClick(ev: MouseEvent): void {
    if (ev.target === ev.currentTarget) {
      onClose();
    }
  }
</script>

{#if open}
  <div class="bf-shell-backdrop" role="presentation" onclick={handleBackdropClick}>
    <div
      bind:this={dialogEl}
      class="bf-shell-dialog"
      class:bf-shell-dialog-lg={size === 'lg'}
      role="dialog"
      aria-modal="true"
      aria-label={title}
      tabindex="-1"
    >
      {@render children()}
    </div>
  </div>
{/if}

<style>
  .bf-shell-backdrop {
    position: fixed;
    inset: 0;
    z-index: var(--z-modal);
    display: flex;
    align-items: center;
    justify-content: center;
    background: var(--color-backdrop);
    backdrop-filter: blur(6px);
  }

  .bf-shell-dialog {
    width: min(560px, calc(100vw - 32px));
    max-height: calc(100vh - 48px);
    display: flex;
    flex-direction: column;
    overflow: hidden;
    border-radius: var(--radius-lg);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
    box-shadow: var(--shadow-modal);
    color: var(--color-text-primary);
    outline: none;
  }

  .bf-shell-dialog-lg {
    width: min(900px, calc(100vw - 32px));
    height: min(640px, calc(100vh - 48px));
  }
</style>

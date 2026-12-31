<script module lang="ts">
  let nextModalSeq = 0;
  let activeOccludingModals = 0;
  function setOccludedPause(delta: 1 | -1): void {
    activeOccludingModals = Math.max(0, activeOccludingModals + delta);
    if (typeof document !== 'undefined' && document.documentElement) {
      document.documentElement.classList.toggle('bf-occluded-pause', activeOccludingModals > 0);
    }
  }
</script>

<script lang="ts">
  import { untrack, type Snippet } from 'svelte';
  import { overlayGate } from '../../bindings/overlay_gate.svelte';
  import { routerStore } from '../../bindings/router.svelte';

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

    let openFocusRaf = 0;

    untrack(() => {
      previousFocus = typeof document !== 'undefined' && document.activeElement instanceof HTMLElement ? document.activeElement : null;
      setOccludedPause(1);
      void overlayGate.acquire(token);
      if (typeof requestAnimationFrame === 'function') {
        openFocusRaf = requestAnimationFrame(() => {
          openFocusRaf = 0;
          dialogEl?.focus({ preventScroll: true });
        });
      } else {
        dialogEl?.focus({ preventScroll: true });
      }
    });

    const handleKeyDown = (ev: KeyboardEvent): void => {
      if (ev.key !== 'Escape' || ev.defaultPrevented || ev.isComposing) return;
      if (overlayId !== 'secure-store-modal' && routerStore.secureStoreTodoId !== null) return;
      ev.preventDefault();
      ev.stopPropagation();
      onClose();
    };
    let scrollRaf = 0;
    const isEditableField = (el: EventTarget | null): el is HTMLElement =>
      el instanceof HTMLElement &&
      (el.tagName === 'INPUT' || el.tagName === 'TEXTAREA' || el.tagName === 'SELECT' || el.isContentEditable);
    const scheduleScrollIntoView = (target: EventTarget | null): void => {
      if (!isEditableField(target)) return;
      if (scrollRaf && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(scrollRaf);
      const run = (): void => {
        scrollRaf = 0;
        target.scrollIntoView?.({ block: 'nearest', behavior: 'instant' as ScrollBehavior });
      };
      if (typeof requestAnimationFrame === 'function') scrollRaf = requestAnimationFrame(run);
      else run();
    };
    const handleFocusIn = (ev: FocusEvent): void => { scheduleScrollIntoView(ev.target); };
    const handleKbInset = (): void => {
      const active = typeof document !== 'undefined' ? document.activeElement : null;
      if (active && dialogEl?.contains(active)) scheduleScrollIntoView(active);
    };
    const el = dialogEl;
    el?.addEventListener('focusin', handleFocusIn);
    if (typeof window !== 'undefined') {
      window.addEventListener('keydown', handleKeyDown, true);
      window.addEventListener('bf-keyboard-inset', handleKbInset);
    }
    return () => {
      if (openFocusRaf && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(openFocusRaf);
      openFocusRaf = 0;
      el?.removeEventListener('focusin', handleFocusIn);
      if (scrollRaf && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(scrollRaf);
      scrollRaf = 0;
      if (typeof window !== 'undefined') {
        window.removeEventListener('keydown', handleKeyDown, true);
        window.removeEventListener('bf-keyboard-inset', handleKbInset);
      }
      untrack(() => {
        setOccludedPause(-1);
        void overlayGate.release(token);
        const restoreEl = previousFocus;
        previousFocus = null;
        if (restoreEl) {
          if (typeof requestAnimationFrame === 'function') {
            requestAnimationFrame(() => { restoreEl.focus({ preventScroll: true }); });
          } else {
            restoreEl.focus({ preventScroll: true });
          }
        }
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
    padding: var(--space-4);
    padding-bottom: calc(var(--space-4) + var(--bf-kb-inset, 0px));
    box-sizing: border-box;
    background: var(--color-backdrop);
    backdrop-filter: blur(6px);
    -webkit-backdrop-filter: blur(6px);
  }

  .bf-shell-dialog {
    width: min(560px, calc(100vw - 32px));
    max-height: calc(100vh - 48px);
    max-height: calc(100dvh - var(--bf-kb-inset, 0px) - 48px);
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
    height: min(640px, calc(100dvh - var(--bf-kb-inset, 0px) - 48px));
  }

  :global(html[data-host-platform='android']) .bf-shell-backdrop,
  :global(html[data-host-platform='ios']) .bf-shell-backdrop,
  :global(html[data-host-platform='harmonyos']) .bf-shell-backdrop,
  :global(html[data-host-platform='ipad']) .bf-shell-backdrop,
  :global(html[data-host-platform='android_tablet']) .bf-shell-backdrop {
    backdrop-filter: none; -webkit-backdrop-filter: none;
  }

  /* BF-814 / BF-931: Full-viewport 100dvh mobile/tablet portrait modal layout (0 bottom bleed-through, 0 blur) */
  :global(html[data-shell-mode='phone_portrait']) .bf-shell-backdrop {
    align-items: stretch; justify-content: stretch; padding: 0;
    padding-bottom: var(--bf-kb-inset, 0px);
    box-sizing: border-box;
    backdrop-filter: none; -webkit-backdrop-filter: none;
  }

  :global(html[data-shell-mode='phone_portrait']) .bf-shell-dialog,
  :global(html[data-shell-mode='phone_portrait']) .bf-shell-dialog-lg {
    width: 100vw;
    max-width: 100vw;
    height: calc(100dvh - var(--bf-kb-inset, 0px));
    max-height: calc(100dvh - var(--bf-kb-inset, 0px));
    display: flex;
    flex-direction: column;
    overflow: hidden;
    border-radius: 0;
    border: none;
    box-shadow: none;
    padding-top: max(env(safe-area-inset-top, 0px), var(--bf-safe-top, 0px));
    padding-bottom: max(0px, calc(max(env(safe-area-inset-bottom, 0px), var(--bf-safe-bottom, 0px)) - var(--bf-kb-inset, 0px)));
    box-sizing: border-box;
  }

  @media (max-width: 640px) {
    .bf-shell-backdrop {
      align-items: stretch; justify-content: stretch; padding: 0;
      padding-bottom: var(--bf-kb-inset, 0px);
      box-sizing: border-box;
      backdrop-filter: none; -webkit-backdrop-filter: none;
    }

    .bf-shell-dialog,
    .bf-shell-dialog-lg {
      width: 100vw;
      max-width: 100vw;
      height: calc(100dvh - var(--bf-kb-inset, 0px));
      max-height: calc(100dvh - var(--bf-kb-inset, 0px));
      display: flex;
      flex-direction: column;
      overflow: hidden;
      border-radius: 0;
      border: none;
      box-shadow: none;
      padding-top: max(env(safe-area-inset-top, 0px), var(--bf-safe-top, 0px));
      padding-bottom: max(0px, calc(max(env(safe-area-inset-bottom, 0px), var(--bf-safe-bottom, 0px)) - var(--bf-kb-inset, 0px)));
      box-sizing: border-box;
    }
  }
</style>

<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { hostBridge } from '../../app/host_platform_adapter';
  import { routerStore } from '../../bindings/router.svelte';
  import { workspaceStore } from '../../bindings/workspace.svelte';
  import { WorkbenchPane } from '../../components/workbench';
  import { BACK_PRIORITY, registerCompactBackHandler } from './compact_back_stack';

  let { open, botId, projId, onClose, onOpenPreviewUrl, onOpenRemoteDesk }: { open: boolean; botId: number; projId: number; onClose: () => void; onOpenPreviewUrl?: (url: string, title?: string) => void; onOpenRemoteDesk?: (deviceId: string) => void; } = $props();
  const DRAG_IGNORE_SELECTOR = '[data-testid="workbench-media-preview"], [data-testid="local-media-gallery"], .bf-lb, input, textarea, select';

  let keepMounted = $state(false);
  let latched = $state({ botId: 0, projId: 0, previewFull: false });
  let retractTimer: ReturnType<typeof setTimeout> | null = null;
  let overlayEl = $state<HTMLDivElement | null>(null);
  let detent = $state<'sheet' | 'full'>('sheet');
  let drag = $state({ y: 0, active: false });
  let dragOrigin: { x: number; y: number; fromGrabber: boolean } | null = null;

  const effectiveBotId = $derived(open ? botId : (botId || latched.botId));
  const effectiveProjId = $derived(open ? projId : (projId || latched.projId));
  const bot = $derived(effectiveBotId > 0 ? (workspaceStore.getBot(effectiveBotId) ?? null) : null);
  const retracting = $derived(!open && keepMounted);
  const isPreviewFull = $derived(open ? routerStore.workbenchTab === 'preview' : latched.previewFull);
  const isFullDetent = $derived(!isPreviewFull && detent === 'full');

  function resetDrag(): void {
    drag = { y: 0, active: false };
    dragOrigin = null;
  }
  const pulseLight = () => void hostBridge.triggerHaptic?.('light')?.catch(() => undefined);
  function hasRemainingScroll(target: EventTarget | null, dir: 'up' | 'down'): boolean {
    for (let cur = target instanceof HTMLElement ? target : null; cur && cur !== overlayEl; cur = cur.parentElement) {
      if (cur.scrollHeight - cur.clientHeight <= 2) continue;
      if (dir === 'up' ? cur.scrollTop > 2 : cur.scrollTop + cur.clientHeight < cur.scrollHeight - 2) return true;
    }
    return false;
  }
  function handleTouchStart(ev: TouchEvent, fromGrabber = false): void {
    if (fromGrabber) ev.stopPropagation();
    if (!open || isPreviewFull || ev.touches.length !== 1) return;
    if (!fromGrabber && ev.target instanceof Element && ev.target.closest(DRAG_IGNORE_SELECTOR)) return;
    dragOrigin = { x: ev.touches[0].clientX, y: ev.touches[0].clientY, fromGrabber };
    drag = { y: 0, active: false };
  }
  function handleTouchMove(ev: TouchEvent): void {
    if (!dragOrigin || !open || isPreviewFull || ev.touches.length !== 1) return;
    const dx = ev.touches[0].clientX - dragOrigin.x;
    const dy = ev.touches[0].clientY - dragOrigin.y;
    if (!drag.active) {
      if (Math.abs(dx) > 10 && Math.abs(dx) > Math.abs(dy)) return resetDrag();
      if (Math.abs(dy) < 8 || Math.abs(dy) <= Math.abs(dx) * 1.2) return;
      if (dy > 0 ? (detent !== 'sheet' || (!dragOrigin.fromGrabber && hasRemainingScroll(ev.target, 'up'))) : (!dragOrigin.fromGrabber && hasRemainingScroll(ev.target, 'down'))) return resetDrag();
    }
    const nextY = detent === 'full' ? (dy >= 0 ? 0 : Math.max(-240, dy)) : (dy >= 0 ? Math.min(180, dy) : Math.max(-280, dy));
    drag = { y: nextY, active: true };
    if (nextY !== 0 && ev.cancelable) ev.preventDefault();
  }
  function handleTouchEnd(): void {
    if (!dragOrigin) return;
    const { active, y: finalY } = drag;
    const curDetent = detent;
    resetDrag();
    if (!active) return;
    const nextDetent = curDetent === 'sheet' && finalY >= 56 ? 'full' : curDetent === 'full' && finalY <= -56 ? 'sheet' : null;
    if (nextDetent) {
      detent = nextDetent;
      pulseLight();
    } else if (curDetent === 'sheet' && finalY < -72) {
      pulseLight();
      onClose();
    }
  }
  function clearRetractTimer(): void {
    if (retractTimer === null) return;
    clearTimeout(retractTimer);
    retractTimer = null;
  }
  function handleOpenRemoteDesk(deviceId: string): void {
    onClose();
    onOpenRemoteDesk?.(deviceId);
  }
  function handleAnimationEnd(ev: AnimationEvent): void {
    if (!retracting || ev.target !== ev.currentTarget) return;
    clearRetractTimer();
    if (!open) keepMounted = false;
  }
  function handleKeyDown(ev: KeyboardEvent): void {
    if (!open || ev.key !== 'Escape' || ev.isComposing || ev.keyCode === 229 || ev.defaultPrevented) return;
    ev.preventDefault();
    ev.stopPropagation();
    onClose();
  }
  $effect(() => {
    clearRetractTimer();
    if (open) {
      const next = { botId, projId: projId > 0 ? projId : latched.projId, previewFull: routerStore.workbenchTab === 'preview' };
      let cancelled = false;
      queueMicrotask(() => { if (!cancelled) { detent = 'sheet'; keepMounted = true; latched = next; } });
      return () => { cancelled = true; };
    }
    if (!keepMounted) return void queueMicrotask(() => { if (!open) detent = 'sheet'; });
    retractTimer = setTimeout(() => { retractTimer = null; keepMounted = false; detent = 'sheet'; }, 260);
    return clearRetractTimer;
  });
  $effect(() => { if (!open || isPreviewFull) resetDrag(); });
  $effect(() => (open ? registerCompactBackHandler(BACK_PRIORITY.TAB_SHEET, 'compact_workbench_overlay', () => (onClose(), true)) : undefined));
</script>

{#if open || keepMounted}
  <!-- svelte-ignore a11y_click_events_have_key_events, a11y_no_static_element_interactions -->
  <div class="ph-wb-backdrop" class:is-closing={retracting} aria-hidden={retracting ? 'true' : undefined} data-testid={open ? 'phone-bot-space-backdrop' : undefined} onclick={(ev) => { if (open && !isPreviewFull && detent === 'sheet' && ev.target === ev.currentTarget) onClose(); }}>
    <div bind:this={overlayEl} class="ph-wb-overlay" class:is-preview-full={isPreviewFull} class:is-fullscreen={isFullDetent} class:is-closing={retracting} class:is-dragging={drag.active} style:transform={drag.y < 0 ? `translateY(${Math.round(drag.y)}px)` : undefined} style:height={!isPreviewFull && !isFullDetent && drag.y > 0 ? `min(100%, calc(82dvh + ${Math.round(drag.y)}px))` : undefined} style:max-height={!isPreviewFull && !isFullDetent && drag.y > 0 ? '100%' : undefined} role="dialog" aria-modal={open ? 'true' : undefined} aria-label={t('Bot 工作空间')} aria-hidden={retracting ? 'true' : undefined} data-mode={isPreviewFull ? 'preview_full' : isFullDetent ? 'fullscreen' : 'drop_sheet'} data-detent={isPreviewFull ? undefined : detent} data-drag-y={drag.y !== 0 ? Math.round(drag.y) : undefined} data-testid={open ? 'phone-bot-space-overlay' : undefined} ontouchstart={(ev) => handleTouchStart(ev, false)} ontouchmove={handleTouchMove} ontouchend={handleTouchEnd} ontouchcancel={resetDrag} onanimationend={handleAnimationEnd} onkeydown={handleKeyDown} tabindex="-1">
      <div class="ph-bs-body"><WorkbenchPane portraitMode={true} hideHeader={isPreviewFull} activeBot={bot} projId={effectiveProjId} {onClose} {onOpenPreviewUrl} onOpenRemoteDesk={onOpenRemoteDesk ? handleOpenRemoteDesk : undefined} /></div>
      {#if !isPreviewFull}
        <div class="ph-wb-grabber" aria-hidden="true" data-testid="phone-bot-space-drag-handle" ontouchstart={(ev) => handleTouchStart(ev, true)} ontouchmove={handleTouchMove} ontouchend={handleTouchEnd} ontouchcancel={resetDrag}><span class="ph-wb-grabber-pill"></span></div>
      {/if}
    </div>
  </div>
{/if}

<style>
  .ph-wb-backdrop { position: fixed; inset: 0; z-index: var(--z-modal); background: var(--ph-sheet-scrim-bg, var(--color-backdrop)); display: flex; flex-direction: column; justify-content: flex-start; overflow: hidden; animation: ph-wb-fade-in 260ms ease both; }
  .ph-wb-backdrop.is-closing { pointer-events: none; animation: ph-wb-fade-out 240ms cubic-bezier(0.4, 0, 0.2, 1) both; }
  .ph-wb-overlay { width: 100%; max-height: 82dvh; background: var(--ph-surface, var(--color-surface-card)); border-bottom-left-radius: 22px; border-bottom-right-radius: 22px; border-bottom: 1px solid var(--ph-border-strong); display: flex; flex-direction: column; overflow: hidden; animation: ph-wb-drop-in 300ms cubic-bezier(0.22, 1, 0.36, 1) backwards; transition: transform 200ms cubic-bezier(0.22, 1, 0.36, 1), height 220ms cubic-bezier(0.22, 1, 0.36, 1), max-height 220ms cubic-bezier(0.22, 1, 0.36, 1), border-radius 220ms cubic-bezier(0.22, 1, 0.36, 1); }
  .ph-wb-overlay.is-dragging { transition: none; }
  .ph-wb-overlay.is-fullscreen { height: 100%; max-height: 100%; border-radius: 0; border-bottom: none; box-sizing: border-box; }
  .ph-wb-overlay.is-preview-full { height: 100%; max-height: 100%; border-radius: 0; border-bottom: none; padding-top: max(env(safe-area-inset-top, 0px), var(--bf-safe-top, 0px)); box-sizing: border-box; }
  .ph-wb-overlay.is-closing { pointer-events: none; animation: ph-wb-retract-up 260ms cubic-bezier(0.4, 0, 0.2, 1) both; }
  .ph-bs-body { flex: 1 1 auto; min-height: 0; display: flex; flex-direction: column; overflow: hidden; border-radius: inherit; }
  .ph-wb-grabber { flex: 0 0 auto; height: 18px; display: flex; align-items: center; justify-content: center; touch-action: none; }
  .ph-wb-overlay.is-fullscreen .ph-wb-grabber { padding-bottom: max(env(safe-area-inset-bottom, 0px), var(--bf-safe-bottom, 0px)); }
  .ph-wb-grabber-pill { width: 38px; height: 4px; border-radius: 999px; background: var(--ph-border-strong); opacity: 0.75; }
  @keyframes ph-wb-drop-in { from { transform: translateY(-100%); opacity: 0.72; } to { transform: translateY(0); opacity: 1; } }
  @keyframes ph-wb-retract-up { from { transform: translateY(0); opacity: 1; } to { transform: translateY(-100%); opacity: 0.4; } }
  @keyframes ph-wb-fade-in { from { opacity: 0; } to { opacity: 1; } }
  @keyframes ph-wb-fade-out { from { opacity: 1; } to { opacity: 0; } }
  @media (prefers-reduced-motion: reduce) { .ph-wb-backdrop, .ph-wb-backdrop.is-closing, .ph-wb-overlay, .ph-wb-overlay.is-closing { animation: none; } }
</style>
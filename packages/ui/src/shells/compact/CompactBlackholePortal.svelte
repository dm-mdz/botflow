<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { hostBridge } from '../../app/host_platform_adapter';
  import { BotAvatar } from '../../components/common';
  import {
    PORTAL_BOX_SIZE_REGULAR, PORTAL_LONG_PRESS_MS, computeDragProgress, computePortalVisualFrame,
    formatLayerTransform, shouldCommitPortalSwipe, stepPortalTimelines, type PortalTimelineState,
  } from './compact_portal_physics';
  import type { PhoneTabId } from './compact_types';

  interface MascotSnap { botId: number; name: string; avatarJson: string | null; busy: boolean }
  interface Props {
    activeTab: PhoneTabId; activeProjectIndex: number; projectCount: number;
    mascotBotId: number; mascotName: string; mascotAvatarJson: string | null; busyBots: number;
    boxSize?: number; onTap: () => void; onSwipeProject: (dir: -1 | 1) => void;
    onLongPressStart: () => void; onLongPressEnd: () => void;
  }

  let {
    activeTab, activeProjectIndex, projectCount, mascotBotId, mascotName, mascotAvatarJson, busyBots,
    boxSize = PORTAL_BOX_SIZE_REGULAR, onTap, onSwipeProject, onLongPressStart, onLongPressEnd,
  }: Props = $props();

  let pressT = $state(0);
  let dragProgress = $state(0);
  let portalT = $state<number | null>(null);
  let portalDir = $state<-1 | 1>(-1);
  let tapT = $state<number | null>(null);
  let outgoingBot = $state<MascotSnap | null>(null);

  const tl: PortalTimelineState = {
    pressT: 0, pressFrom: 0, pressTo: 0, pressStartMs: null,
    dragProgress: 0, snapStartVal: 0, snapStartMs: null, portalT: null, portalStartMs: null, tapT: null, tapStartMs: null,
  };
  let rafId: number | null = null;
  let pressTimer: ReturnType<typeof setTimeout> | null = null;
  let pointerActive = false;
  let activePointerId: number | null = null;
  let longPressTriggered = false;
  let isDragging = false;
  let startX = 0; let startY = 0; let lastX = 0; let lastMoveMs = 0; let vxPxPerSec = 0;
  let prevProjIdx: number | null = null;
  let internalSwipeSync = false;
  let prevSnap: MascotSnap | null = null;

  const reducedMotion = (): boolean =>
    typeof window !== 'undefined' && Boolean(window.matchMedia?.('(prefers-reduced-motion: reduce)').matches);
  const frame = $derived(computePortalVisualFrame({ portalT, portalDir, dragProgress, tapT, pressT, boxSize }));
  const pressStyle = $derived(formatLayerTransform({ tx: 0, ty: frame.pressDy, sx: frame.pressSx, sy: frame.pressSy, rotRad: 0 }));
  const outStyle = $derived(formatLayerTransform(frame.outgoing));
  const inStyle = $derived(formatLayerTransform(frame.incoming));

  function syncState(): void { pressT = tl.pressT; dragProgress = tl.dragProgress; portalT = tl.portalT; tapT = tl.tapT; }
  function clearPressTimer(): void { if (pressTimer !== null) { clearTimeout(pressTimer); pressTimer = null; } }
  function stopRaf(): void { if (rafId !== null) { cancelAnimationFrame(rafId); rafId = null; } }
  function settleAll(): void {
    stopRaf();
    tl.pressStartMs = null; tl.pressT = tl.pressTo; tl.snapStartMs = null;
    if (!isDragging) tl.dragProgress = 0;
    tl.portalStartMs = null; tl.portalT = null; outgoingBot = null; internalSwipeSync = false; tl.tapStartMs = null; tl.tapT = null;
    syncState();
  }
  function stepFrame(now: number): void {
    rafId = null;
    const { active, portalDone } = stepPortalTimelines(tl, now);
    if (portalDone) { outgoingBot = null; internalSwipeSync = false; }
    syncState();
    if (active && (typeof document === 'undefined' || !document.hidden)) rafId = requestAnimationFrame(stepFrame);
  }
  function ensureRaf(): void {
    if (reducedMotion() || (typeof document !== 'undefined' && document.hidden)) { settleAll(); return; }
    if (rafId === null) rafId = requestAnimationFrame(stepFrame);
  }
  function animatePress(target: 0 | 1): void {
    tl.pressFrom = tl.pressT; tl.pressTo = target;
    if (reducedMotion()) { tl.pressT = target; tl.pressStartMs = null; syncState(); return; }
    tl.pressStartMs = performance.now(); ensureRaf();
  }
  function startPortalSwap(dir: -1 | 1, snap: MascotSnap): void {
    tl.snapStartMs = null; tl.dragProgress = 0; portalDir = dir;
    if (reducedMotion()) { tl.portalStartMs = null; tl.portalT = null; outgoingBot = null; syncState(); return; }
    outgoingBot = snap; tl.portalStartMs = performance.now(); tl.portalT = 0; syncState(); ensureRaf();
  }
  function startTapBounce(): void {
    if (reducedMotion()) { tl.tapStartMs = null; tl.tapT = null; syncState(); return; }
    tl.tapStartMs = performance.now(); tl.tapT = 0; syncState(); ensureRaf();
  }
  function startSnapBack(): void {
    if (Math.abs(tl.dragProgress) <= 0.004 || reducedMotion()) { tl.snapStartMs = null; tl.dragProgress = 0; syncState(); return; }
    tl.snapStartVal = tl.dragProgress; tl.snapStartMs = performance.now(); ensureRaf();
  }
  function releaseCap(el: HTMLElement): void {
    if (activePointerId !== null) { try { el.releasePointerCapture?.(activePointerId); } catch { activePointerId = null; } activePointerId = null; }
  }

  function handlePointerDown(ev: PointerEvent): void {
    pointerActive = true; activePointerId = ev.pointerId;
    try { (ev.currentTarget as HTMLElement).setPointerCapture?.(ev.pointerId); } catch { activePointerId = null; }
    startX = ev.clientX; startY = ev.clientY; lastX = ev.clientX; lastMoveMs = performance.now(); vxPxPerSec = 0;
    longPressTriggered = false; isDragging = false; tl.snapStartMs = null;
    animatePress(1); clearPressTimer();
    pressTimer = setTimeout(() => {
      pressTimer = null;
      if (!pointerActive || isDragging) return;
      longPressTriggered = true; animatePress(0); startTapBounce();
      void hostBridge.triggerHaptic?.('medium')?.catch(() => undefined);
      onLongPressStart();
    }, PORTAL_LONG_PRESS_MS);
  }
  function handlePointerMove(ev: PointerEvent): void {
    if (!pointerActive || longPressTriggered) return;
    const dx = ev.clientX - startX; const dy = ev.clientY - startY;
    if (!isDragging && Math.abs(dx) > 6 && Math.abs(dx) > Math.abs(dy)) { isDragging = true; clearPressTimer(); animatePress(0); }
    if (!isDragging) return;
    const now = performance.now();
    vxPxPerSec = ((ev.clientX - lastX) / Math.max(1, now - lastMoveMs)) * 1000;
    lastX = ev.clientX; lastMoveMs = now;
    tl.dragProgress = computeDragProgress(dx, projectCount); dragProgress = tl.dragProgress;
  }
  function handlePointerUp(ev: PointerEvent): void {
    if (!pointerActive) return;
    pointerActive = false; clearPressTimer(); releaseCap(ev.currentTarget as HTMLElement); animatePress(0);
    if (longPressTriggered) { longPressTriggered = false; onLongPressEnd(); return; }
    if (isDragging) {
      const dx = ev.clientX - startX; isDragging = false;
      if (shouldCommitPortalSwipe(dx, vxPxPerSec, projectCount)) {
        internalSwipeSync = true;
        startPortalSwap(dx < 0 ? -1 : 1, { botId: mascotBotId, name: mascotName, avatarJson: mascotAvatarJson, busy: busyBots > 0 });
        void hostBridge.triggerHaptic?.('medium')?.catch(() => undefined);
        onSwipeProject(dx < 0 ? 1 : -1);
      } else startSnapBack();
      return;
    }
    void hostBridge.triggerHaptic?.('light')?.catch(() => undefined);
    startTapBounce(); onTap();
  }
  function handlePointerCancel(ev: PointerEvent): void {
    if (!pointerActive) return;
    pointerActive = false; clearPressTimer(); releaseCap(ev.currentTarget as HTMLElement); animatePress(0);
    if (longPressTriggered) { longPressTriggered = false; onLongPressEnd(); }
    if (isDragging) { isDragging = false; startSnapBack(); }
  }

  $effect(() => {
    const curIdx = activeProjectIndex;
    const snap: MascotSnap = { botId: mascotBotId, name: mascotName, avatarJson: mascotAvatarJson, busy: busyBots > 0 };
    if (prevProjIdx !== null && curIdx !== prevProjIdx) {
      const dir: -1 | 1 = curIdx >= prevProjIdx ? -1 : 1;
      if (internalSwipeSync) internalSwipeSync = false;
      else if (prevSnap) startPortalSwap(dir, prevSnap);
    }
    prevProjIdx = curIdx;
    prevSnap = snap;
  });
  $effect(() => {
    const onVis = () => { if (document.hidden) settleAll(); };
    document.addEventListener('visibilitychange', onVis);
    return () => { document.removeEventListener('visibilitychange', onVis); clearPressTimer(); stopRaf(); };
  });
</script>

<button type="button" class="ph-dock-center-btn" aria-label={t('总控首页，左右滑动切换项目，长按语音指令')} aria-current={activeTab === 'master' ? 'page' : undefined} data-testid="phone-nav-master" data-portal-active={portalT !== null ? '1' : '0'} data-drag-progress={dragProgress.toFixed(3)} onpointerdown={handlePointerDown} onpointermove={handlePointerMove} onpointerup={handlePointerUp} onpointercancel={handlePointerCancel} onkeydown={(ev) => { if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault(); void hostBridge.triggerHaptic?.('light')?.catch(() => undefined); startTapBounce(); onTap(); } }}>
  <span class="ph-portal-press" style:transform={pressStyle || undefined}>
    <span class="ph-portal-stage" data-testid="phone-portal-stage" data-clip-horizontal={frame.clipHorizontal ? '1' : '0'} style:width={`${boxSize}px`} style:height={`${boxSize}px`} style:clip-path={frame.clipHorizontal ? 'inset(-28px 0px -28px 0px)' : 'none'}>
      {#if frame.leftSlit.visible || frame.rightSlit.visible || frame.ring.visible}
        <svg class="ph-portal-svg" viewBox={`0 0 ${boxSize} ${boxSize}`} aria-hidden="true" data-testid="phone-portal-overlay">
          <defs><radialGradient id="bf-portal-obsidian" cx="50%" cy="50%" r="50%"><stop offset="0%" stop-color="var(--ph-portal-hole)" /><stop offset="72%" stop-color="var(--ph-portal-hole)" /><stop offset="100%" stop-color="var(--ph-portal-inner-depth)" /></radialGradient></defs>
          {#if frame.ring.visible}<circle cx={boxSize * 0.5} cy={boxSize * 0.5} r={frame.ring.radius} fill="none" stroke="var(--ph-portal-ring)" stroke-width={frame.ring.strokeWidth} opacity={frame.ring.opacityDark} data-testid="phone-portal-tap-ring" />{/if}
          {#if frame.leftSlit.visible}<ellipse cx={frame.leftSlit.cx} cy={frame.leftSlit.cy} rx={frame.leftSlit.haloRx} ry={frame.leftSlit.haloRy} fill="none" stroke="var(--ph-portal-halo)" stroke-width="1.5" opacity={frame.leftSlit.haloOpacity} /><ellipse cx={frame.leftSlit.cx} cy={frame.leftSlit.cy} rx={frame.leftSlit.rx} ry={frame.leftSlit.ry} fill="url(#bf-portal-obsidian)" stroke="var(--ph-portal-rim)" stroke-width="1.1" data-testid="phone-portal-slit-left" />{/if}
          {#if frame.rightSlit.visible}<ellipse cx={frame.rightSlit.cx} cy={frame.rightSlit.cy} rx={frame.rightSlit.haloRx} ry={frame.rightSlit.haloRy} fill="none" stroke="var(--ph-portal-halo)" stroke-width="1.5" opacity={frame.rightSlit.haloOpacity} /><ellipse cx={frame.rightSlit.cx} cy={frame.rightSlit.cy} rx={frame.rightSlit.rx} ry={frame.rightSlit.ry} fill="url(#bf-portal-obsidian)" stroke="var(--ph-portal-rim)" stroke-width="1.1" data-testid="phone-portal-slit-right" />{/if}
        </svg>
      {/if}
      {#if frame.outgoing.visible && outgoingBot}<span class="ph-portal-layer" data-testid="phone-portal-outgoing" style:opacity={frame.outgoing.opacity} style:transform={outStyle || undefined}><BotAvatar botId={outgoingBot.botId || undefined} avatarJson={outgoingBot.avatarJson} name={outgoingBot.name} size={52} showStatus={true} showProps={true} animated={outgoingBot.busy} /></span>{/if}
      {#if frame.incoming.visible}<span class="ph-portal-layer" data-testid="phone-portal-incoming" style:opacity={frame.incoming.opacity} style:transform={inStyle || undefined}><BotAvatar botId={mascotBotId || undefined} avatarJson={mascotAvatarJson} name={mascotName} size={52} showStatus={true} showProps={true} animated={busyBots > 0} /></span>{/if}
    </span>
  </span>
</button>

<style>
  .ph-portal-press { display: inline-flex; align-items: center; justify-content: center; transform-origin: 50% 100%; }
  .ph-portal-stage { position: relative; display: inline-flex; align-items: center; justify-content: center; overflow: visible; }
  .ph-portal-svg { position: absolute; inset: 0; width: 100%; height: 100%; overflow: visible; pointer-events: none; }
  .ph-portal-layer { position: absolute; inset: 0; display: inline-flex; align-items: center; justify-content: center; pointer-events: none; }
</style>

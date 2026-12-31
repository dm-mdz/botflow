<script lang="ts">
  import './bot_avatar.css';
  import { untrack } from 'svelte';
  import { observeAvatarVisibility } from './avatar_visibility_observer';
  import { tasksStore } from '../../bindings/tasks.svelte';
  import { isProjectDirectorBot, workspaceStore } from '../../bindings/workspace.svelte';
  import BotAvatarPropsBadge from './BotAvatarPropsBadge.svelte';
  import BotPlushEyes from './BotPlushEyes.svelte';
  import {
    loadLivePlushRig,
    loadStaticPlushImage,
    resolveBotAvatarStatusInfo,
  } from './bot_avatar_status_helper';
  import {
    pickBotComboPokeLine,
    pickBotPokeLine,
    type BotAvatarStatus as PlushAvatarStatus,
  } from './bot_poke_lines';
  import {
    ensurePlushCachePrewarmed,
    getPlushDataUrlSync,
    readPlushLookHintAsLook,
    resolvePlushBakeCssPx,
    writePlushDataUrl,
    writePlushLookHint,
  } from './plush_avatar_cache';
  import { getShapeEyeCoords } from './plush_geometry';
  import {
    attachHeroEyeTracking,
    computeBotMotionTiming,
    computePlushLayerPx,
    createBotPokeTimers,
    createInitialPokeFx,
    getCachedPlushStaticDataUrl,
    paintPlushRigTargets,
    resolveAvatarAnimState,
    resolveEyeExpression,
    triggerAvatarPokeFx,
    triggerAvatarSquishFx,
    type BotPokeFxState,
  } from './plush_motion';
  import {
    CANONICAL_DEFAULT_PLUSH_LOOK,
    ROLE_PLUSH_PRESETS,
    parsePlushLookJson,
    plushLookKey,
    resolvePlushRole,
    type BotAvatarTone as PlushAvatarTone,
    type PlushLook,
    type PlushRoleId,
  } from './plush_presets';

  export type BotAvatarTone = PlushAvatarTone;
  export type BotMascotRole = PlushRoleId;
  export type BotAvatarStatus = PlushAvatarStatus;

  interface Props {
    botId?: string | number;
    avatarJson?: string | null;
    look?: PlushLook | null;
    name?: string;
    vendor?: string;
    tone?: BotAvatarTone;
    size?: number;
    badge?: BotAvatarStatus | null;
    status?: BotAvatarStatus | null;
    showStatus?: boolean;
    paused?: boolean;
    animated?: boolean;
    showProps?: boolean;
    interactive?: boolean;
    pokePlacement?: 'bottom' | 'top';
    isProjectDirector?: boolean;
    showDirectorStar?: boolean;
  }

  let {
    botId, avatarJson = null, look = null, name = 'Bot', vendor, tone, size = 28,
    badge, status, showStatus = true, paused = false, animated = true, showProps,
    interactive = false, pokePlacement = 'bottom', isProjectDirector, showDirectorStar = false,
  }: Props = $props();

  const numBotId = $derived(typeof botId === 'number' ? botId : botId ? Number(botId) : 0);
  const botFromStore = $derived(numBotId > 0 ? workspaceStore.getBot(numBotId) : undefined);
  const resolvedName = $derived(name !== 'Bot' ? name : (botFromStore?.name ?? 'Bot'));
  const resolvedVendor = $derived(vendor ?? botFromStore?.vendor);
  const resolvedRole = $derived<BotMascotRole>(
    tone ? resolvePlushRole(resolvedName, undefined, tone) : 'director',
  );
  const effectivePaused = $derived(
    paused || (numBotId > 0 ? tasksStore.isScopePaused('bot', numBotId) : false),
  );
  const effectiveIsDirector = $derived.by(() => {
    if (isProjectDirector !== undefined) return isProjectDirector;
    if (!botFromStore) return false;
    return isProjectDirectorBot(workspaceStore.getProject(botFromStore.projId), botFromStore);
  });
  const hasDirectorStar = $derived(showDirectorStar && effectiveIsDirector);

  const statusInfo = $derived(
    resolveBotAvatarStatusInfo({
      showStatus,
      badge,
      status,
      numBotId,
      resolvedVendor,
      execDeviceId: botFromStore?.execDeviceId,
      effectivePaused,
    }),
  );
  const effectiveStatus = $derived<BotAvatarStatus | null>(statusInfo?.status ?? null);
  const statusTitle = $derived<string>(statusInfo?.title ?? '');
  const motionStatus = $derived(
    effectiveStatus === 'paused' ? 'offline'
      : effectiveStatus === 'uninstalled' || effectiveStatus === 'unauthenticated' || effectiveStatus === 'probing'
        ? 'idle' : effectiveStatus,
  );

  ensurePlushCachePrewarmed();
  const isMini = $derived(size < 24);
  const isCompact = $derived(size < 40);
  const isHero = $derived(size >= 48);
  const propsVisible = $derived(showProps ?? (showStatus && size >= 18));
  const storedLook = $derived<PlushLook | null>(
    parsePlushLookJson(avatarJson) ?? parsePlushLookJson(botFromStore?.avatarJson),
  );
  const plushLook = $derived<PlushLook>(
    look ??
      storedLook ??
      readPlushLookHintAsLook(botId) ??
      (tone ? ROLE_PLUSH_PRESETS[resolvedRole] : CANONICAL_DEFAULT_PLUSH_LOOK),
  );
  const motionTiming = $derived(computeBotMotionTiming(String(botId ?? resolvedName)));
  const eyeCoords = $derived(getShapeEyeCoords(plushLook.shape));
  const layerPx = $derived(computePlushLayerPx(size));
  const layerOffset = $derived((Math.round(size) - layerPx) / 2);

  let rootEl = $state<HTMLSpanElement | null>(null);
  let isOffscreen = $state(false);
  let bodyCanvasEl = $state<HTMLCanvasElement | null>(null);
  let neckCanvasEl = $state<HTMLCanvasElement | null>(null);
  let headCanvasEl = $state<HTMLCanvasElement | null>(null);
  let glassesCanvasEl = $state<HTMLCanvasElement | null>(null);
  const initLookKey = plushLookKey(untrack(() => plushLook));
  const initSize = untrack(() => size);
  let staticUrl = $state<string | null>(
    getPlushDataUrlSync(initLookKey, initSize) ??
      getCachedPlushStaticDataUrl(initLookKey, resolvePlushBakeCssPx(initSize), 2),
  );
  let rigVis = $state({ ready: Boolean(untrack(() => staticUrl)), neck: false, head: false, glasses: false });
  let lastPaintSig = untrack(() => staticUrl) ? `${initLookKey}|${initSize}|0` : '';
  let lastBotKey = untrack(() => staticUrl) ? String(untrack(() => botId) ?? '') : '';
  let fx = $state<BotPokeFxState>(createInitialPokeFx());
  let eyeOff = $state({ tx: 0, ty: 0 });
  let pokeSeq = 0;
  let prevWasWorking = false;
  let prevHadBusyWork = false;
  let workingStartedAt = 0;
  const comboHits: number[] = [];
  const timers = createBotPokeTimers();

  const animState = $derived(
    resolveAvatarAnimState({
      animated,
      paused: effectivePaused || effectiveStatus === 'paused',
      status: motionStatus,
      celebrating: fx.celebrating,
    }),
  );
  const propState = $derived(
    resolveAvatarAnimState({
      animated: true,
      paused: effectivePaused || effectiveStatus === 'paused',
      status: motionStatus,
      celebrating: fx.celebrating,
    }),
  );
  // ANOM-13: Mount 4-canvas + SVG live rig ONLY for finite celebration/poke bursts.
  const useLiveRig = $derived(
    animated && ((isHero && animState === 'done') || fx.poked || fx.squishing || fx.combo),
  );
  const eyeExpr = $derived(fx.smiling ? 'smile' : resolveEyeExpression(animState, plushLook.eyes));

  $effect(() => {
    const working = effectiveStatus === 'busy' || effectiveStatus === 'thinking';
    if (working) {
      if (!prevWasWorking) {
        workingStartedAt = Date.now();
        prevHadBusyWork = effectiveStatus === 'busy';
      } else if (effectiveStatus === 'busy') {
        prevHadBusyWork = true;
      }
      untrack(() => { fx.celebrating = false; });
    } else if (prevWasWorking) {
      const hadRealWork = prevHadBusyWork || Date.now() - workingStartedAt >= 800;
      if (hadRealWork && animated && !effectivePaused && effectiveStatus !== 'error' && effectiveStatus !== 'offline') {
        untrack(() => { fx.celebrating = true; });
        timers.arm('celebrate', 1550, () => (fx.celebrating = false));
      }
      prevHadBusyWork = false;
      workingStartedAt = 0;
    }
    prevWasWorking = working;
  });

  export function triggerSquish(): void {
    if (!animated) return;
    triggerAvatarSquishFx(fx, timers, interactive || isHero);
  }

  function triggerPoke(): void {
    triggerSquish();
    if (!interactive) return;
    triggerAvatarPokeFx(fx, timers, comboHits, (isCombo) =>
      isCombo
        ? pickBotComboPokeLine(pokeSeq++)
        : pickBotPokeLine(effectivePaused ? 'paused' : effectiveStatus, pokeSeq++),
    );
  }

  $effect(() => {
    const curLook = plushLook;
    const curSize = size;
    const liveRig = useLiveRig;
    const curBotKey = String(botId ?? '');
    if ((look || storedLook) && botId !== undefined && botId !== '') {
      writePlushLookHint(botId, curLook);
    }
    if (liveRig && !bodyCanvasEl) return;
    const lookKey = plushLookKey(curLook);
    const paintSig = `${lookKey}|${curSize}|${liveRig ? 1 : 0}`;
    if (paintSig === lastPaintSig && rigVis.ready && (liveRig ? Boolean(bodyCanvasEl) : Boolean(staticUrl))) {
      return;
    }
    if (!liveRig) {
      return loadStaticPlushImage(
        curLook,
        lookKey,
        curSize,
        (url, persist) => {
          staticUrl = url;
          rigVis = { ready: true, neck: false, head: false, glasses: false };
          lastPaintSig = paintSig;
          lastBotKey = curBotKey;
          if (persist) void writePlushDataUrl(lookKey, curSize, url);
        },
        () => {
          lastPaintSig = '';
          if (!(Boolean(staticUrl) && curBotKey !== '' && curBotKey === lastBotKey)) {
            rigVis = { ready: false, neck: false, head: false, glasses: false };
            staticUrl = null;
          }
        },
      );
    }
    return loadLivePlushRig(
      curLook,
      (rig) => {
        if (!bodyCanvasEl) return;
        staticUrl = null;
        rigVis = paintPlushRigTargets(
          rig,
          { body: bodyCanvasEl, neck: neckCanvasEl, head: headCanvasEl, glasses: glassesCanvasEl },
          curSize,
        );
        lastPaintSig = rigVis.ready ? paintSig : '';
      },
      () => {
        lastPaintSig = '';
        rigVis = { ready: false, neck: false, head: false, glasses: false };
        staticUrl = null;
      },
    );
  });

  $effect(() => {
    const el = rootEl;
    if (!el || !useLiveRig || !isHero) {
      untrack(() => { eyeOff = { tx: 0, ty: 0 }; });
      return;
    }
    return untrack(() => attachHeroEyeTracking(el, (tx, ty) => (eyeOff = { tx, ty })));
  });

  $effect(() => {
    const el = rootEl;
    const isActiveAnim =
      animState === 'busy' || animState === 'thinking' || propState === 'busy' || propState === 'thinking';
    if (!el || !isActiveAnim) {
      untrack(() => { isOffscreen = false; });
      return;
    }
    return untrack(() => observeAvatarVisibility(el, (visible) => { isOffscreen = !visible; }));
  });

  $effect(() => () => timers.clearAll());
</script>

<!-- svelte-ignore a11y_no_noninteractive_tabindex -->
<span
  bind:this={rootEl}
  class="bf-avatar bf-role-{resolvedRole} bf-anim-{animState}"
  class:bf-avatar-offscreen={isOffscreen}
  class:is-plush={rigVis.ready}
  class:is-mini={isMini}
  class:is-compact={isCompact}
  class:is-hero={isHero}
  class:is-interactive={interactive}
  class:is-poked={fx.poked}
  class:is-squishing={fx.squishing}
  class:is-combo={fx.combo}
  class:has-director-star={hasDirectorStar}
  data-testid="bot-avatar"
  data-role={resolvedRole}
  data-look-key={plushLookKey(plushLook)}
  data-anim={animState}
  data-eye-expr={eyeExpr}
  style:width="{size}px"
  style:height="{size}px"
  style:--bf-blink-dur="{motionTiming.blinkDurationSec}s"
  style:--bf-blink-delay="{motionTiming.blinkDelaySec}s"
  style:--bf-glance-dur="{motionTiming.glanceDurationSec}s"
  style:--bf-glance-delay="{motionTiming.glanceDelaySec}s"
  style:--bf-breathe-delay="{motionTiming.breatheDelaySec}s"
  style:--eye-tx="{eyeOff.tx}px"
  style:--eye-ty="{eyeOff.ty}px"
  role={interactive ? 'button' : undefined}
  tabindex={interactive ? 0 : undefined}
  title={interactive ? `点击与 ${resolvedName} 互动` : undefined}
  aria-hidden={interactive ? undefined : 'true'}
  onpointerdown={triggerSquish}
  onclick={triggerPoke}
  onkeydown={(e) => interactive && (e.key === 'Enter' || e.key === ' ') && triggerPoke()}
>
  {#if fx.glowing}
    <span class="bf-avatar-glow-ring" aria-hidden="true" data-testid="bot-glow-ring"></span>
  {/if}
  {#if fx.pokeText}
    <span class="bf-poke-bubble" class:is-top={pokePlacement === 'top'} class:is-combo={fx.combo} role="status" data-testid="bot-poke-bubble">
      {fx.pokeText}
    </span>
  {/if}

  <span class="bf-avatar-hover">
    <span class="bf-avatar-stage" style:--bf-layer-px="{layerPx}px" style:--bf-layer-offset="{layerOffset}px">
      {#if useLiveRig}
        <canvas bind:this={bodyCanvasEl} class="bf-avatar-plush bf-plush-layer-body"></canvas>
        <canvas bind:this={neckCanvasEl} class="bf-avatar-plush bf-plush-layer-neck" class:is-empty={!rigVis.neck}></canvas>
        <BotPlushEyes {eyeCoords} {eyeExpr} {layerPx} />
        <canvas bind:this={glassesCanvasEl} class="bf-avatar-plush bf-plush-layer-glasses" class:is-empty={!rigVis.glasses}></canvas>
        <canvas bind:this={headCanvasEl} class="bf-avatar-plush bf-plush-layer-head" class:is-empty={!rigVis.head}></canvas>
      {:else if staticUrl}
        <img
          src={staticUrl}
          alt=""
          width={layerPx}
          height={layerPx}
          decoding="async"
          class="bf-avatar-plush bf-plush-layer-body bf-plush-static"
          onerror={() => {
            lastPaintSig = '';
            staticUrl = null;
            rigVis = { ready: false, neck: false, head: false, glasses: false };
          }}
        />
      {:else}
        <span class="bf-avatar-placeholder" aria-hidden="true"></span>
      {/if}
    </span>
  </span>

  <BotAvatarPropsBadge
    isCombo={fx.combo}
    {propsVisible}
    {propState}
    {hasDirectorStar}
    {effectiveStatus}
    {statusTitle}
  />
</span>

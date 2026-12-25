<script lang="ts">
  import './bot-avatar.css';
  import { untrack } from 'svelte';
  import { observeAvatarVisibility } from './avatar-visibility-observer';
  import { resolveEffectiveHarnessDiagForBot } from '../../lib/bot-status';
  import { presenceStore } from '../../stores/presence.svelte';
  import { tasksStore } from '../../stores/tasks.svelte';
  import { isProjectDirectorBot, workspaceStore } from '../../stores/workspace.svelte';
  import BotPlushEyes from './BotPlushEyes.svelte';
  import {
    pickBotComboPokeLine,
    pickBotPokeLine,
    resolveBotAvatarStatus,
    resolveBotLiveStatus,
    type BotAvatarStatus as PlushAvatarStatus,
    type BotStatusDisplay,
  } from './bot-poke-lines';
  import {
    buildPlushSkeletonSvg,
    ensurePlushCachePrewarmed,
    getPlushDataUrlSync,
    readPlushDataUrl,
    readPlushLookHintAsLook,
    writePlushDataUrl,
    writePlushLookHint,
  } from './plush-avatar-cache';
  import {
    bakePlushLayers,
    bakePlushStaticDataUrl,
    getCachedPlushLayers,
    type PlushRigLayers,
  } from './plush-compositor';
  import { getShapeEyeCoords } from './plush-geometry';
  import {
    attachHeroEyeTracking,
    computeBotMotionTiming,
    computePlushLayerPx,
    createBotPokeTimers,
    createInitialPokeFx,
    getCachedPlushStaticDataUrl,
    getPlushStaticDataUrl,
    paintPlushRigTargets,
    resolveAvatarAnimState,
    resolveEyeExpression,
    triggerAvatarPokeFx,
    triggerAvatarSquishFx,
    type BotPokeFxState,
  } from './plush-motion';
  import {
    CANONICAL_DEFAULT_PLUSH_LOOK,
    ROLE_PLUSH_PRESETS,
    parsePlushLookJson,
    plushLookKey,
    resolvePlushRole,
    type BotAvatarTone as PlushAvatarTone,
    type PlushLook,
    type PlushRoleId,
  } from './plush-presets';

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
    const proj = workspaceStore.getProject(botFromStore.projId);
    return isProjectDirectorBot(proj, botFromStore);
  });
  const hasDirectorStar = $derived(showDirectorStar && effectiveIsDirector);

  // BF-P3-050 / P1-FE-2: Status badge links to presenceStore + execution-node harness availability.
  const statusInfo = $derived.by<BotStatusDisplay | null>(() => {
    if (!showStatus) return null;
    const explicit = badge !== undefined ? badge : status !== undefined ? status : undefined;
    if (explicit === null) return null;
    const pEntry = numBotId > 0 ? presenceStore.get(numBotId) : null;
    const effHarness = resolveEffectiveHarnessDiagForBot(resolvedVendor, botFromStore?.execDeviceId);
    const rawState = pEntry ? pEntry.state : 'IDLE';
    const baseState = rawState === 'IDLE' && effHarness.remoteOffline ? 'OFFLINE' : rawState;
    const base =
      numBotId > 0 || resolvedVendor
        ? resolveBotAvatarStatus(
            baseState,
            effectivePaused,
            effHarness.diag,
            effHarness.hasProbed,
            pEntry ? { waitKind: pEntry.waitKind, errorSummary: pEntry.errorSummary } : undefined,
          )
        : null;
    if (explicit !== undefined) {
      if ((explicit === 'idle' || explicit === 'online') && resolvedVendor) {
        if (effHarness.remoteOffline || !effHarness.diag || !effHarness.diag.ready) {
          return base;
        }
      }
      const live = resolveBotLiveStatus(numBotId || undefined, explicit);
      if (!live) return null;
      const title = base && base.status === live ? base.title : live;
      return { status: live, title };
    }
    if (!base) return null;
    const live = resolveBotLiveStatus(numBotId || undefined, base.status);
    return live ? { status: live, title: base.title } : null;
  });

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
  const skeleton = $derived(buildPlushSkeletonSvg(plushLook));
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
    getPlushDataUrlSync(initLookKey, initSize) ?? getCachedPlushStaticDataUrl(initLookKey, initSize),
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
  // Unbounded busy/thinking states render cached static <img> + crisp props/badge (0 canvas, 0 60fps SVG re-raster).
  const useLiveRig = $derived(
    animated &&
      ((isHero && animState === 'done') || fx.poked || fx.squishing || fx.combo),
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
      fx.celebrating = false;
    } else if (prevWasWorking) {
      const hadRealWork = prevHadBusyWork || Date.now() - workingStartedAt >= 800;
      if (
        hadRealWork &&
        animated &&
        !effectivePaused &&
        effectiveStatus !== 'error' &&
        effectiveStatus !== 'offline'
      ) {
        fx.celebrating = true;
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
      const commitStatic = (url: string, persist = false): void => {
        staticUrl = url;
        rigVis = { ready: true, neck: false, head: false, glasses: false };
        lastPaintSig = paintSig;
        lastBotKey = curBotKey;
        if (persist) void writePlushDataUrl(lookKey, curSize, url);
      };
      const hit = getPlushDataUrlSync(lookKey, curSize) ?? getCachedPlushStaticDataUrl(lookKey, curSize);
      if (hit) {
        commitStatic(hit);
        return;
      }
      const cachedRig = getCachedPlushLayers(curLook);
      const baked = cachedRig ? getPlushStaticDataUrl(lookKey, cachedRig.combined, curSize) : null;
      if (baked) {
        commitStatic(baked, true);
        return;
      }
      let alive = true;
      lastPaintSig = '';
      if (!(Boolean(staticUrl) && curBotKey !== '' && curBotKey === lastBotKey)) {
        rigVis = { ready: false, neck: false, head: false, glasses: false };
        staticUrl = null;
      }
      void readPlushDataUrl(lookKey, curSize)
        .then((idbUrl) => idbUrl ?? bakePlushStaticDataUrl(curLook, curSize))
        .then((url) => {
          if (alive && url) commitStatic(url, true);
        });
      return () => { alive = false; };
    }
    const apply = (rig: PlushRigLayers): void => {
      staticUrl = null;
      rigVis = paintPlushRigTargets(
        rig,
        { body: bodyCanvasEl, neck: neckCanvasEl, head: headCanvasEl, glasses: glassesCanvasEl },
        curSize,
      );
      lastPaintSig = rigVis.ready ? paintSig : '';
    };
    const cached = getCachedPlushLayers(curLook);
    if (cached) {
      apply(cached);
      return;
    }
    let alive = true;
    lastPaintSig = '';
    rigVis = { ready: false, neck: false, head: false, glasses: false };
    staticUrl = null;
    void bakePlushLayers(curLook).then((rig) => {
      if (alive && rig && bodyCanvasEl) apply(rig);
    });
    return () => {
      alive = false;
    };
  });

  $effect(() => {
    const el = rootEl;
    if (!el || !useLiveRig || !isHero) {
      eyeOff = { tx: 0, ty: 0 };
      return;
    }
    return untrack(() => attachHeroEyeTracking(el, (tx, ty) => (eyeOff = { tx, ty })));
  });

  $effect(() => {
    const el = rootEl;
    const isActiveAnim = animState === 'busy' || animState === 'thinking';
    if (!el || !isActiveAnim) {
      isOffscreen = false;
      return;
    }
    return untrack(() =>
      observeAvatarVisibility(el, (visible) => {
        isOffscreen = !visible;
      }),
    );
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
    <span
      class="bf-poke-bubble"
      class:is-top={pokePlacement === 'top'}
      class:is-combo={fx.combo}
      role="status"
      data-testid="bot-poke-bubble">{fx.pokeText}</span
    >
  {/if}

  <span class="bf-avatar-hover">
    <span
      class="bf-avatar-stage"
      style:--bf-layer-px="{layerPx}px"
      style:--bf-layer-offset="{layerOffset}px"
    >
      {#if useLiveRig}
        <canvas bind:this={bodyCanvasEl} class="bf-avatar-plush bf-plush-layer-body"></canvas>
        <canvas
          bind:this={neckCanvasEl}
          class="bf-avatar-plush bf-plush-layer-neck"
          class:is-empty={!rigVis.neck}
        ></canvas>
        <BotPlushEyes {eyeCoords} {eyeExpr} {layerPx} />
        <canvas
          bind:this={glassesCanvasEl}
          class="bf-avatar-plush bf-plush-layer-glasses"
          class:is-empty={!rigVis.glasses}
        ></canvas>
        <canvas
          bind:this={headCanvasEl}
          class="bf-avatar-plush bf-plush-layer-head"
          class:is-empty={!rigVis.head}
        ></canvas>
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
      {/if}
      <svg viewBox="0 0 {skeleton.viewBoxSize} {skeleton.viewBoxSize}" width={size} height={size}
        class="bf-avatar-svg" data-testid="bot-avatar-skeleton"
        data-shape={skeleton.shape} data-color={skeleton.color} data-eyes={skeleton.eyes}
      >
        <path d={skeleton.pathD} fill={skeleton.color} />
        {#each skeleton.eyeCoords as eye, idx (idx)}
          {#if skeleton.eyes === 'smile'}
            <path d="M {eye[0] - eye[2]} {eye[1] + eye[3] * 0.15} Q {eye[0]} {eye[1] - eye[3] * 0.6} {eye[0] + eye[2]} {eye[1] + eye[3] * 0.15}"
              fill="none" stroke="#16161B" stroke-width={Math.max(5, eye[2] * 0.7)} stroke-linecap="round" />
          {:else}
            <ellipse cx={eye[0]} cy={eye[1]} rx={eye[2]} ry={eye[3]} fill="#16161B" />
            <circle cx={eye[0] - eye[2] * 0.28} cy={eye[1] - eye[3] * 0.3} r={Math.max(2.5, eye[2] * 0.36)} fill="#FFFFFF" />
          {/if}
        {/each}
      </svg>
    </span>
  </span>

  {#if fx.combo}
    <span class="bf-prop bf-prop-sparkle" data-testid="bot-combo-sparkle">✦</span>
  {:else if propsVisible}
    {#if propState === 'busy'}
      <span class="bf-prop bf-prop-laptop" data-testid="bot-prop-laptop">
        <span class="bf-prop-laptop-line"></span>
        <span class="bf-prop-laptop-line is-short"></span>
      </span>
    {:else if propState === 'thinking'}
      <span class="bf-prop bf-prop-think" data-testid="bot-prop-think">
        <span class="bf-prop-dot"></span><span class="bf-prop-dot"></span><span class="bf-prop-dot"
        ></span>
      </span>
    {:else if propState === 'waiting'}
      <span class="bf-prop bf-prop-wait" data-testid="bot-prop-wait">!</span>
    {:else if propState === 'error'}
      <span class="bf-prop bf-prop-error" data-testid="bot-prop-error">!</span>
    {:else if propState === 'done'}
      <span class="bf-prop bf-prop-sparkle" data-testid="bot-prop-sparkle">✦</span>
    {/if}
  {/if}

  {#if hasDirectorStar}
    <span
      class="bf-avatar-director-star"
      data-testid="bot-director-star"
      aria-hidden="true"
    >
      <svg viewBox="0 0 24 24" class="bf-director-star-svg" aria-hidden="true">
        <path
          d="M12 17.27l4.15 2.51c.76.46 1.69-.22 1.49-1.08l-1.1-4.72 3.67-3.18c.67-.58.31-1.68-.57-1.75l-4.83-.41-1.89-4.46c-.34-.81-1.5-.81-1.84 0L9.19 8.63l-4.83.41c-.88.07-1.24 1.17-.57 1.75l3.67 3.18-1.1 4.72c-.2.86.73 1.54 1.49 1.08l4.15-2.51z"
        />
      </svg>
    </span>
  {/if}

  {#if effectiveStatus}
    <span
      class="bf-avatar-badge bf-badge-{effectiveStatus}"
      data-status={effectiveStatus}
      data-testid="bot-status-dot"
      title={statusTitle}
    ></span>
  {/if}
</span>

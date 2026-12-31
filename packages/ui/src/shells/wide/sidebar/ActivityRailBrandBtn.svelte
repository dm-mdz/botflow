<script lang="ts">
  import { untrack } from 'svelte';
  import appIconUrl from '../../../assets/app-icon.png';
  import { isBotBusy } from '../../../lib/bot_status';
  import { t } from '../../../lib/i18n/index.svelte';
  import { BotAvatar } from '../../../components/common';
  import type { RailLeadSlide } from './rail_items';

  const BRAND_PORTAL_CLEAR_MS = 720;

  interface Props {
    leadSlides: readonly RailLeadSlide[];
    effectiveProjId: number | null;
    isHomeActive: boolean;
    onBrandClick: () => void;
  }

  let { leadSlides, effectiveProjId, isHomeActive, onBrandClick }: Props = $props();

  let carouselIdx = $state(0);
  let transitionTick = $state(0);
  let prevSlide = $state<RailLeadSlide | null>(null);
  let brandHovered = $state(false);
  let clearPrevTimer: ReturnType<typeof setTimeout> | null = null;
  let lastSyncedProjId: number | null = null;

  const activeLeadSlide = $derived<RailLeadSlide | null>(
    leadSlides.length > 0 ? (leadSlides[carouselIdx % leadSlides.length] ?? leadSlides[0] ?? null) : null,
  );
  const busyLeadCount = $derived(leadSlides.filter((s) => isBotBusy(s.bot)).length);
  const brandTitle = $derived.by(() => {
    if (!activeLeadSlide) return t('BotFlow · 全部项目总览');
    return t('主页总览 · {proj} · {bot}（{status}）', {
      proj: activeLeadSlide.projName,
      bot: activeLeadSlide.bot.name,
      status: activeLeadSlide.statusLabel,
    });
  });

  function switchBrandSlide(nextIdx: number): void {
    const count = leadSlides.length;
    if (count <= 1) return;
    const curIdx = untrack(() => carouselIdx) % count;
    const target = ((nextIdx % count) + count) % count;
    if (target === curIdx) return;
    prevSlide = leadSlides[curIdx] ?? null;
    carouselIdx = target;
    transitionTick += 1;
    if (clearPrevTimer) clearTimeout(clearPrevTimer);
    clearPrevTimer = setTimeout(() => {
      prevSlide = null;
      clearPrevTimer = null;
    }, BRAND_PORTAL_CLEAR_MS);
  }

  $effect(() => {
    const slides = leadSlides;
    const activeId = effectiveProjId;
    if (slides.length === 0) {
      untrack(() => { carouselIdx = 0; });
      untrack(() => { prevSlide = null; });
      lastSyncedProjId = null;
      return;
    }
    const found = activeId ? slides.findIndex((s) => s.projId === activeId) : -1;
    const resolvedIdx = found >= 0 ? found : 0;
    if (lastSyncedProjId === null) {
      untrack(() => { carouselIdx = resolvedIdx; });
      untrack(() => { prevSlide = null; });
      lastSyncedProjId = activeId;
    } else if (lastSyncedProjId !== activeId) {
      lastSyncedProjId = activeId;
      switchBrandSlide(resolvedIdx);
    } else if (untrack(() => carouselIdx) >= slides.length) {
      untrack(() => { carouselIdx = resolvedIdx; });
    }
  });

  $effect(() => {
    return () => {
      if (clearPrevTimer) {
        clearTimeout(clearPrevTimer);
        clearPrevTimer = null;
      }
      prevSlide = null;
    };
  });
</script>

<div
  class="bf-brand-wrap"
  role="presentation"
  onmouseenter={() => {
    brandHovered = true;
  }}
  onmouseleave={() => {
    brandHovered = false;
  }}
>
  <button
    type="button"
    class="bf-brand"
    class:is-active={isHomeActive}
    title={brandTitle}
    aria-label={t('BotFlow 首页')}
    data-testid="rail-project-avatar-btn"
    onclick={onBrandClick}
  >
    <span class="bf-brand-stage" class:is-switching={Boolean(prevSlide)}>
      {#if activeLeadSlide}
        {#if prevSlide}
          {#key `portal-${transitionTick}`}
            <span class="bf-brand-portal is-left" aria-hidden="true"></span>
            <span class="bf-brand-portal is-right" aria-hidden="true"></span>
          {/key}
        {/if}
        <span class="bf-brand-clip">
          {#if prevSlide}
            {#key `out-${prevSlide.bot.id}-${transitionTick}`}
              <span class="bf-brand-slide is-out" aria-hidden="true">
                <BotAvatar
                  botId={prevSlide.bot.id}
                  name={prevSlide.bot.name}
                  vendor={prevSlide.bot.vendor}
                  status={prevSlide.status}
                  showStatus={true}
                  animated={false}
                  size={28}
                />
              </span>
            {/key}
          {/if}
          {#key `in-${activeLeadSlide.bot.id}-${transitionTick}`}
            <span class="bf-brand-slide" class:is-in={transitionTick > 0}>
              <BotAvatar
                botId={activeLeadSlide.bot.id}
                name={activeLeadSlide.bot.name}
                vendor={activeLeadSlide.bot.vendor}
                status={activeLeadSlide.status}
                showStatus={true}
                size={28}
              />
            </span>
          {/key}
        </span>
      {:else}
        <img src={appIconUrl} alt="BotFlow" class="bf-brand-img" />
      {/if}
    </span>
    {#if busyLeadCount > 0}
      <span class="bf-brand-count" data-testid="rail-brand-busy-badge">{busyLeadCount}</span>
    {/if}
  </button>

  {#if brandHovered && activeLeadSlide}
    <div class="bf-brand-tip" role="tooltip" data-testid="rail-brand-tooltip">
      <div class="bf-brand-tip-head">
        <span class="bf-brand-tip-proj">{activeLeadSlide.projName}</span>
        {#if leadSlides.length > 1}
          <span class="bf-brand-tip-idx">
            {(carouselIdx % leadSlides.length) + 1}/{leadSlides.length}
          </span>
        {/if}
      </div>
      <div class="bf-brand-tip-meta">
        <span>{activeLeadSlide.bot.name}</span>
        <span class="bf-brand-tip-st is-{activeLeadSlide.status}">
          {activeLeadSlide.statusLabel}
        </span>
      </div>
    </div>
  {/if}
</div>

<script lang="ts">
  import './composer_telemetry_pill.css';
  import { untrack } from 'svelte';
  import type { VendorId } from '@botflow/core/protocol';
  import { formatCompactTokens } from '../../lib/format';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { resolveCleanModelLabel } from '../../lib/model_display';
  import { catalogStore } from '../../bindings/catalog.svelte';
  import { chatStore } from '../../bindings/chat.svelte';
  import { streamStore } from '../../bindings/stream.svelte';
  import { workspaceStore } from '../../bindings/workspace.svelte';
  import { SegmentedBar, type SegmentTone } from '../common';
  import { attachPopoverDismiss } from '../common';
  import {
    computeContextWindowUsage,
    resolveModelContextWindow,
  } from './context_window';

  interface Props {
    convId: number;
    vendor?: VendorId | null;
    model?: string | null;
    execDeviceId?: string | null;
    onCompact?: () => void;
    closeSignal?: number;
    onOpenChange?: (open: boolean) => void;
  }

  let {
    convId,
    vendor = null,
    model = null,
    execDeviceId = null,
    onCompact,
    closeSignal = 0,
    onOpenChange,
  }: Props = $props();

  let wrapEl: HTMLDivElement | undefined = $state();
  let popEl: HTMLDivElement | undefined = $state();
  let detailOpen = $state(false);
  let shiftX = $state(0);
  const effectiveShiftX = $derived(detailOpen ? shiftX : 0);

  const streamState = $derived(streamStore.get(convId));
  const isLive = $derived(Boolean(streamState?.active));

  const inferredBot = $derived.by(() => {
    const streamBotId = streamState?.botId;
    if (streamBotId && streamBotId > 0) {
      const byStream = workspaceStore.getBot(streamBotId);
      if (byStream) return byStream;
    }
    const conv = chatStore.getConversation(convId);
    const botId = conv?.memberBotIds[0];
    return botId ? (workspaceStore.getBot(botId) ?? null) : null;
  });

  const effectiveVendor = $derived(vendor || inferredBot?.vendor || null);
  const effectiveModel = $derived((model || inferredBot?.model || '').trim());
  const effectiveExecDeviceId = $derived((execDeviceId || inferredBot?.execDeviceId || '').trim());
  const activeModelKey = $derived(
    effectiveModel ? `${effectiveVendor ?? ''}:${effectiveModel.toLowerCase()}` : '',
  );
  const liveModelLabels = $derived.by<Record<string, string>>(() => {
    if (!effectiveVendor) return {};
    const out: Record<string, string> = {};
    for (const item of catalogStore.getLiveModels(effectiveVendor, effectiveExecDeviceId)) {
      if (item.display_name) out[item.id] = item.display_name;
    }
    return out;
  });
  const activeModelTitle = $derived.by(() => {
    if (!effectiveModel) return t('当前模型');
    return (
      resolveCleanModelLabel({
        modelId: effectiveModel,
        vendorId: effectiveVendor,
        modelLabels: liveModelLabels,
        fallbackLabel: t('当前模型'),
      }) || t('当前模型')
    );
  });
  const fallbackContextLimit = $derived(
    resolveModelContextWindow(effectiveModel, effectiveVendor),
  );
  const effectiveStreamState = $derived.by(() => {
    if (!streamState) return null;
    const sm = (streamState.contextModel ?? '').trim().toLowerCase();
    const am = effectiveModel.toLowerCase();
    if (sm && am && sm !== am && sm !== activeModelKey) {
      const smBare = sm.includes(':') ? sm.slice(sm.indexOf(':') + 1) : sm;
      if (smBare !== am) {
        return { ...streamState, contextSize: 0 };
      }
    }
    return streamState;
  });
  const contextUsage = $derived(
    computeContextWindowUsage(effectiveStreamState, fallbackContextLimit),
  );
  const isEstimated = $derived(streamState?.contextSource === 'estimated');
  const segTone = $derived<SegmentTone>(
    contextUsage.tone === 'danger' ? 'danger' : contextUsage.tone === 'warn' ? 'warn' : 'accent',
  );

  const tps = $derived<number | null>(streamState && streamState.tps > 0 ? streamState.tps : null);
  const cachePct = $derived<number | null>(
    streamState && streamState.cacheHitRate > 0 ? Math.round(streamState.cacheHitRate * 100) : null,
  );
  const ttftMs = $derived<number | null>(
    streamState && streamState.ttftMs > 0 ? streamState.ttftMs : null,
  );
  const elapsedMs = $derived<number | null>(
    streamState && (streamState.elapsedMs ?? 0) > 0 ? (streamState.elapsedMs ?? 0) : null,
  );
  const hasTelemetry = $derived(
    tps !== null ||
      cachePct !== null ||
      ttftMs !== null ||
      elapsedMs !== null ||
      contextUsage.usedTokens !== null ||
      Boolean(streamState && streamState.contextSize > 0),
  );
  const ctxPctBarValue = $derived(contextUsage.percent ?? 0);
  const ctxPctLabel = $derived(contextUsage.percentLabel);
  const ctxTokenCompact = $derived(
    contextUsage.usedTokens !== null
      ? `${formatCompactTokens(contextUsage.usedTokens)} / ${formatCompactTokens(contextUsage.maxTokens)}`
      : `— / ${formatCompactTokens(contextUsage.maxTokens)}`,
  );

  const ringCircumference = 47.124;
  const ringRatio = $derived(
    contextUsage.ratio === null
      ? 0
      : contextUsage.ratio > 0
        ? Math.max(0.06, contextUsage.ratio)
        : 0,
  );
  const ringOffset = $derived(ringCircumference * (1 - ringRatio));

  function formatDuration(ms: number): string {
    if (ms >= 1000) return `${(ms / 1000).toFixed(1)} s`;
    return `${Math.round(ms)} ms`;
  }

  const tooltip = $derived.by(() => {
    const parts: string[] = [];
    if (contextUsage.percent !== null && contextUsage.usedTokens !== null) {
      const estSuffix = isEstimated ? (isEn() ? ' (est.)' : '（估算）') : '';
      parts.push(
        isEn()
          ? `Context ${contextUsage.percentLabel} (${formatCompactTokens(contextUsage.usedTokens)}/${formatCompactTokens(contextUsage.maxTokens)})${estSuffix}`
          : `上下文窗口 ${contextUsage.percentLabel}（${formatCompactTokens(contextUsage.usedTokens)} / ${formatCompactTokens(contextUsage.maxTokens)}）${estSuffix}`,
      );
    } else if (effectiveStreamState && effectiveStreamState.contextSize > 0) {
      parts.push(
        isEn()
          ? `Context window ${formatCompactTokens(effectiveStreamState.contextSize)}`
          : `上下文窗口 ${effectiveStreamState.contextSize.toLocaleString()}`,
      );
    }
    if (tps !== null) parts.push(`${tps.toFixed(1)} tok/s`);
    if (ttftMs !== null) parts.push(`TTFT ${Math.round(ttftMs)}ms`);
    if (cachePct !== null) parts.push(`${t('缓存命中率')} ${cachePct}%`);
    return parts.join(' · ') || (isEn() ? 'Waiting for response metrics' : '等待模型响应统计');
  });

  let trackedConvId = untrack(() => convId);
  let trackedModelKey = untrack(() => activeModelKey);
  $effect(() => {
    const cid = convId;
    const mKey = activeModelKey;
    if (cid !== trackedConvId) {
      trackedConvId = cid;
      trackedModelKey = mKey;
      return;
    }
    if (mKey && trackedModelKey && mKey !== trackedModelKey) {
      trackedModelKey = mKey;
      untrack(() => streamStore.onModelChanged(cid, mKey));
    } else if (mKey && !trackedModelKey) {
      trackedModelKey = mKey;
    }
  });

  function setDetailOpen(next: boolean): void {
    if (detailOpen === next) return;
    detailOpen = next;
    onOpenChange?.(next);
  }

  let lastCloseSignal = untrack(() => closeSignal);
  $effect(() => {
    const sig = closeSignal;
    if (sig !== lastCloseSignal) {
      lastCloseSignal = sig;
      if (untrack(() => detailOpen)) untrack(() => setDetailOpen(false));
    }
  });

  function handleCompactClick(): void {
    setDetailOpen(false);
    onCompact?.();
  }

  function syncPopoverHorizontalBounds(): void {
    if (!wrapEl || !popEl) return;
    const popRect = popEl.getBoundingClientRect();
    if (!popRect.width) return;
    const hostRect =
      wrapEl.closest('.bf-cp-box')?.getBoundingClientRect() ??
      wrapEl.closest('.ph-composer-wrap')?.getBoundingClientRect() ??
      wrapEl.closest('.bf-chat-pane')?.getBoundingClientRect();
    const minLeft = (hostRect ? hostRect.left : 0) + 8;
    const maxRight = (hostRect ? hostRect.right : window.innerWidth) - 8;
    const baseLeft = popRect.left - shiftX;
    const baseRight = popRect.right - shiftX;
    let next = 0;
    if (baseRight > maxRight) next = maxRight - baseRight;
    if (baseLeft + next < minLeft) next += minLeft - (baseLeft + next);
    shiftX = Math.round(next);
  }

  $effect(() => {
    if (!detailOpen) return;
    queueMicrotask(syncPopoverHorizontalBounds);
    return attachPopoverDismiss({
      id: `composer-telemetry-${convId}`,
      getInsideElements: () => [wrapEl],
      onClose: () => setDetailOpen(false),
    });
  });

  $effect(() => () => {
    if (untrack(() => detailOpen)) onOpenChange?.(false);
  });
</script>

<div class="bf-cp-tel-wrap" bind:this={wrapEl}>
  <button
    type="button"
    class="bf-cp-tel is-compact"
    class:is-live={isLive}
    class:is-active={hasTelemetry}
    class:is-open={detailOpen}
    aria-label={tooltip}
    aria-expanded={detailOpen}
    data-compact="true"
    data-has-telemetry={hasTelemetry ? 'true' : 'false'}
    data-context-used={contextUsage.usedTokens ?? 0}
    data-context-size={contextUsage.maxTokens}
    data-context-tone={contextUsage.tone}
    data-context-source={streamState?.contextSource ?? ''}
    data-testid="composer-telemetry-pill"
    onclick={() => setDetailOpen(!detailOpen)}
  >
    <span class="bf-cp-tel-ring" aria-hidden="true" data-testid="composer-telemetry-ring">
      <svg viewBox="0 0 20 20" width="18" height="18">
        <circle class="bf-tel-bg" cx="10" cy="10" r="7.5" />
        <circle
          class="bf-tel-fg"
          class:is-idle={contextUsage.tone === 'idle'}
          class:is-ok={contextUsage.tone === 'ok'}
          class:is-warn={contextUsage.tone === 'warn'}
          class:is-danger={contextUsage.tone === 'danger'}
          data-testid="composer-context-ring-arc"
          cx="10"
          cy="10"
          r="7.5"
          stroke-dasharray={ringCircumference}
          stroke-dashoffset={ringOffset}
        />
        {#if isLive}
          <circle class="bf-tel-dot" cx="10" cy="10" r="2.2" />
        {/if}
      </svg>
    </span>
  </button>

  <div
    bind:this={popEl}
    class="bf-cp-tel-tip"
    class:is-open={detailOpen}
    style:--tel-shift="{effectiveShiftX}px"
    role="dialog"
    aria-hidden={!detailOpen ? 'true' : undefined}
    aria-label={t('上下文与遥测详情')}
    data-testid="composer-telemetry-popover"
  >
    <div class="bf-tel-ctx" data-testid="composer-context-window">
      <div class="bf-tel-ctx-head" aria-label={activeModelTitle}>
        <span class="bf-tel-ctx-pct">
          {isEn() ? `Context ${ctxPctLabel}` : `上下文 ${ctxPctLabel}`}
        </span>
        <span
          class="bf-tel-ctx-tok"
          aria-label={contextUsage.usedTokens !== null
            ? `${contextUsage.usedTokens.toLocaleString()} / ${contextUsage.maxTokens.toLocaleString()}`
            : `— / ${contextUsage.maxTokens.toLocaleString()}`}
        >
          {ctxTokenCompact}
        </span>
      </div>

      <SegmentedBar
        percent={ctxPctBarValue}
        segments={4}
        tone={segTone}
        height={6}
        gap={4}
        ariaLabel={t('上下文窗口用量')}
      />
    </div>

    {#if hasTelemetry}
      <div class="bf-tel-grid" data-testid="composer-telemetry-metrics">
        <div class="bf-tel-m">
          <span class="bf-tel-k">{isEn() ? 'Speed' : '速度'}</span>
          <strong class="bf-tel-v">{tps !== null ? `${tps.toFixed(1)} tok/s` : '—'}</strong>
        </div>
        <div class="bf-tel-m">
          <span class="bf-tel-k">{isEn() ? 'TTFT' : '首字'}</span>
          <strong class="bf-tel-v">{ttftMs !== null ? `${Math.round(ttftMs)} ms` : '—'}</strong>
        </div>
        <div class="bf-tel-m">
          <span class="bf-tel-k">{isEn() ? 'Time' : '耗时'}</span>
          <strong class="bf-tel-v">{elapsedMs !== null ? formatDuration(elapsedMs) : '—'}</strong>
        </div>
        <div class="bf-tel-m">
          <span class="bf-tel-k">{isEn() ? 'Cache' : '缓存'}</span>
          <strong class="bf-tel-v" class:is-good={(cachePct ?? 0) >= 50}>
            {cachePct !== null ? `${cachePct}%` : '—'}
          </strong>
        </div>
      </div>
    {:else}
      <span class="bf-tel-empty">
        {isEn() ? 'Waiting for metrics' : '等待响应统计'}
      </span>
    {/if}

    {#if onCompact}
      <div class="bf-tel-foot">
        <button
          type="button"
          class="bf-tel-compact-btn"
          data-testid="composer-compact-btn"
          onclick={handleCompactClick}
        >
          {t('压缩上下文')}
        </button>
      </div>
    {/if}
  </div>
</div>

<script module lang="ts">
  import { SvelteMap } from 'svelte/reactivity';
  import { registerAccountPurgeHook } from '../../bindings/account_switch_purge';

  interface ProcessManualOverride { mode: string; value: boolean; }
  const processManualOverrides = new SvelteMap<string, ProcessManualOverride>();

  export function clearTurnProcessManualOverrides(): void { processManualOverrides.clear(); }
  registerAccountPurgeHook('turn-process-overrides', clearTurnProcessManualOverrides);
</script>

<script lang="ts">
  import './turn_process_panel.css';
  import { SvelteSet } from 'svelte/reactivity';
  import { computeMonotonicElapsedMs } from '../../lib/server_clock';
  import { chatStore } from '../../bindings/chat.svelte';
  import { mediaPreviewStore } from '../../bindings/media_preview.svelte';
  import { prefsStore } from '../../bindings/prefs.svelte';
  import { secondClock } from '../../bindings/second_clock.svelte';
  import { workspaceStore } from '../../bindings/workspace.svelte';
  import { UiIcon, isCrossDeviceOrAmbiguousOrigin } from '../common';
  import { parseThoughtParagraphs } from './thought_format';
  import { formatToolStepDisplayTitle, resolveToolImageTarget, type ResolvedToolImage } from './tool_media_path';
  import {
    buildStyleBBlocks, formatProcessHeaderLabel, resolveActiveStepSummary, resolveHeaderIconName,
    type ClassifiedStep, type ProcessMsgStatus, type TurnTimelineEntry, type TurnToolStep,
  } from './turn_process_model';

  interface Props {
    msgKey?: string;
    status?: ProcessMsgStatus;
    reasoning?: string;
    toolSteps?: readonly TurnToolStep[];
    timeline?: readonly TurnTimelineEntry[];
    phase?: string;
    phaseLabel?: string;
    hasContent?: boolean;
    keepExpandedWhileStreaming?: boolean;
    startedAt?: number;
    updatedAt?: number;
    elapsedMs?: number;
    projId?: number;
    convId?: number;
    botId?: number;
    workspacePath?: string;
  }

  let {
    msgKey, status = 'done', reasoning = '', toolSteps = [], timeline, phase = '', phaseLabel = '',
    hasContent = false, keepExpandedWhileStreaming: _keepExpandedWhileStreaming = false,
    startedAt, updatedAt, elapsedMs, projId, convId, botId, workspacePath,
  }: Props = $props();

  let localToggleState = $state<ProcessManualOverride | null>(null);
  let wasStreaming = false;
  let frozenElapsedCache = 0;
  let lastStreamDisplayedMs = 0;
  let lastAnchorMs = 0;
  const openGroups = new SvelteSet<string>();
  const failedImages = new SvelteSet<string>();

  const persistKey = $derived(
    msgKey || (convId || botId || startedAt || updatedAt ? `${convId ?? 0}:${botId ?? 0}:${startedAt ?? 0}:${updatedAt ?? 0}` : ''),
  );
  const activeToggleState = $derived(
    persistKey ? (processManualOverrides.get(persistKey) ?? null) : localToggleState,
  );
  const userToggled = $derived(
    activeToggleState?.mode === prefsStore.processFoldMode ? activeToggleState.value : null,
  );
  function toggleExpanded(ev: MouseEvent): void {
    ev.stopPropagation();
    const next: ProcessManualOverride = { mode: prefsStore.processFoldMode, value: !expanded };
    if (!persistKey) {
      localToggleState = next;
      return;
    }
    if (!processManualOverrides.has(persistKey) && processManualOverrides.size >= 500) {
      const oldest = processManualOverrides.keys().next().value;
      if (oldest !== undefined) processManualOverrides.delete(oldest);
    }
    processManualOverrides.set(persistKey, next);
  }

  const effectiveWorkspacePath = $derived.by(() => {
    if (workspacePath && workspacePath.trim()) return workspacePath.trim();
    const convProjId = convId ? chatStore.getConversation(convId)?.projId : undefined;
    const proj = convProjId ? workspaceStore.getProject(convProjId) : workspaceStore.activeProject;
    return proj?.workspacePath ?? '';
  });

  const isStreaming = $derived(status === 'streaming');
  const blocks = $derived(buildStyleBBlocks(timeline, reasoning, toolSteps));
  const toolCount = $derived(
    blocks.reduce((sum, b) => sum + (b.kind === 'group' ? b.items.length : 0), 0),
  );
  const isPreOutputPhase = $derived(
    isStreaming && !hasContent && blocks.length === 0 && Boolean(phase || phaseLabel),
  );
  const showPanel = $derived(isStreaming || blocks.length > 0 || (elapsedMs ?? 0) >= 1000);
  // BF-828: default-collapsed during & after streaming; only manual user click or explicit always_expand opens.
  const defaultExpanded = $derived(prefsStore.processFoldMode === 'always_expand');
  const expanded = $derived(userToggled !== null ? userToggled : defaultExpanded);
  const displayMs = $derived.by(() => {
    if (!isStreaming) {
      if (wasStreaming) {
        wasStreaming = false;
        const base = startedAt ?? updatedAt;
        if (elapsedMs && elapsedMs > 0) {
          frozenElapsedCache = elapsedMs;
        } else if (lastStreamDisplayedMs > 0) {
          frozenElapsedCache = lastStreamDisplayedMs;
        } else if (base && base > 0) {
          frozenElapsedCache = Math.max(0, Date.now() - base);
        }
      }
      lastStreamDisplayedMs = 0;
      lastAnchorMs = 0;
      return elapsedMs && elapsedMs > 0 ? elapsedMs : frozenElapsedCache;
    }
    wasStreaming = true;
    const tickNowMs = secondClock.nowMs;
    const anchor = startedAt ?? updatedAt ?? tickNowMs;
    if (lastAnchorMs > 0 && Math.abs(anchor - lastAnchorMs) >= 2_000) {
      lastStreamDisplayedMs = 0;
    }
    lastAnchorMs = anchor;
    const nextMs = computeMonotonicElapsedMs(anchor, tickNowMs, lastStreamDisplayedMs);
    lastStreamDisplayedMs = nextMs;
    return nextMs;
  });
  const activeStepSummary = $derived(resolveActiveStepSummary(blocks));
  const headerIcon = $derived(
    resolveHeaderIconName({ isStreaming, isPreOutputPhase, phase, blocks }),
  );
  const headerLabel = $derived(
    formatProcessHeaderLabel({
      isStreaming,
      isPreOutputPhase,
      phase,
      phaseLabel,
      toolCount,
      displayMs,
      activeStepSummary,
    }),
  );

  $effect(() => {
    if (!isStreaming || !showPanel) return;
    return secondClock.subscribe();
  });

  function toggleGroup(id: string): void {
    if (openGroups.has(id)) openGroups.delete(id);
    else openGroups.add(id);
  }

  function resolveStepImage(item: ClassifiedStep): ResolvedToolImage | null {
    if (!item.imagePath || failedImages.has(item.id)) return null;
    return resolveToolImageTarget(item.imagePath, effectiveWorkspacePath);
  }

  function resolveGroupImages(
    items: readonly ClassifiedStep[],
  ): Array<{ id: string; img: ResolvedToolImage }> {
    const out: Array<{ id: string; img: ResolvedToolImage }> = [];
    for (const item of items) {
      const img = resolveStepImage(item);
      if (img) out.push({ id: item.id, img });
    }
    return out;
  }

  function openImagePreview(img: ResolvedToolImage): void {
    const resolvedProjId =
      (projId && projId > 0 ? projId : undefined) ??
      (convId ? chatStore.getConversation(convId)?.projId : undefined) ??
      workspaceStore.activeProject?.id;
    const ctx = {
      ...(resolvedProjId && resolvedProjId > 0 ? { projId: resolvedProjId } : {}),
      ...(convId && convId > 0 ? { convId } : {}),
      ...(botId && botId > 0 ? { botId } : {}),
    };
    const crossOrigin = isCrossDeviceOrAmbiguousOrigin(img.absPath, ctx);
    mediaPreviewStore.openLightbox({
      path: img.absPath,
      url: crossOrigin ? '' : img.fileUri,
      name: img.name,
      kind: 'image',
      ...ctx,
    });
  }
</script>

{#if showPanel}
  <div class="bf-proc" data-testid="turn-process-panel">
    <button
      type="button"
      class="bf-proc-head"
      aria-expanded={expanded}
      data-testid="turn-process-toggle"
      onclick={toggleExpanded}
    >
      <span class="bf-proc-ico" class:is-pulse={isPreOutputPhase}
        ><UiIcon name={headerIcon} size={13.5} /></span
      >
      <span
        class="bf-proc-label"
        class:bf-proc-shimmer={isStreaming}
        title={headerLabel}
        data-testid={isPreOutputPhase ? 'turn-phase-indicator' : undefined}>{headerLabel}</span
      >
      {#if blocks.length > 0}
        <span class="bf-proc-caret">
          <UiIcon name={expanded ? 'chevron-down' : 'chevron-right'} size={13} />
        </span>
      {/if}
    </button>

    {#if expanded && blocks.length > 0}
      <div class="bf-proc-stream" data-testid="turn-tool-steps">
        {#each blocks as block (block.id)}
          {#if block.kind === 'thought'}
            {@const paragraphs = parseThoughtParagraphs(block.text)}
            <div class="bf-proc-thought" data-testid="turn-thought-plain">
              {#each paragraphs as para, pIdx (pIdx)}
                <p class="bf-proc-thought-p" class:is-heading={para.heading}>
                  {#each para.tokens as tok, tIdx (tIdx)}
                    {#if tok.kind === 'strong'}
                      <strong>{tok.text}</strong>
                    {:else if tok.kind === 'code'}
                      <code>{tok.text}</code>
                    {:else}
                      {tok.text}
                    {/if}
                  {/each}
                </p>
              {/each}
            </div>
          {:else}
            {@const detailOpen = openGroups.has(block.id)}
            {@const inlineImages = block.isImageGroup && !detailOpen ? resolveGroupImages(block.items) : []}
            <div class="bf-proc-grp">
              <button
                type="button"
                class="bf-proc-row bf-proc-step"
                class:is-running={isStreaming && block.status === 'running'}
                class:is-failed={block.status === 'failed'}
                aria-expanded={detailOpen}
                onclick={() => toggleGroup(block.id)}
              >
                <span class="bf-proc-ico"><UiIcon name={block.icon} size={14} /></span>
                <span class="bf-proc-sum">{block.summary}</span>
                {#if isStreaming && block.status === 'running'}
                  <span class="bf-proc-spin" aria-hidden="true"></span>
                {:else if block.status === 'failed'}
                  <span class="bf-proc-st is-failed"><UiIcon name="alert-circle" size={13} /></span>
                {/if}
                <span class="bf-proc-caret">
                  <UiIcon name={detailOpen ? 'chevron-down' : 'chevron-right'} size={12} />
                </span>
              </button>

              {#if inlineImages.length > 0}
                <div class="bf-proc-img-strip" data-testid="turn-image-inline-strip">
                  {#each inlineImages as entry (entry.id)}
                    <button
                      type="button"
                      class="bf-proc-img-card"
                      data-testid="turn-image-thumb-card"
                      title={entry.img.absPath}
                      onclick={() => openImagePreview(entry.img)}
                    >
                      <img
                        class="bf-proc-img-thumb"
                        src={entry.img.fileUri}
                        alt={entry.img.name}
                        loading="lazy"
                        onerror={() => failedImages.add(entry.id)}
                      />
                      <span class="bf-proc-img-cap">{entry.img.name}</span>
                    </button>
                  {/each}
                </div>
              {/if}

              {#if detailOpen}
                <div class="bf-proc-detail">
                  {#each block.items as item (item.id)}
                    {@const itemImg = resolveStepImage(item)}
                    {@const display = formatToolStepDisplayTitle(item.title, effectiveWorkspacePath)}
                    <div class="bf-proc-item-wrap">
                      <div class="bf-proc-item">
                        <UiIcon name={item.icon} size={12} />
                        <span class="bf-proc-item-txt" title={itemImg?.absPath ?? display.tooltip}>{display.label}</span>
                        <span class="bf-proc-st is-{!isStreaming && item.status === 'running' ? 'completed' : item.status}">
                          {#if isStreaming && item.status === 'running'}
                            <span class="bf-proc-spin"></span>
                          {:else if item.status === 'completed' || (!isStreaming && item.status === 'running')}
                            <UiIcon name="check" size={11} />
                          {:else}
                            <UiIcon name="x" size={11} />
                          {/if}
                        </span>
                      </div>
                      {#if itemImg}
                        <button
                          type="button"
                          class="bf-proc-img-card"
                          data-testid="turn-image-thumb-card"
                          title={itemImg.absPath}
                          onclick={() => openImagePreview(itemImg)}
                        >
                          <img
                            class="bf-proc-img-thumb"
                            src={itemImg.fileUri}
                            alt={itemImg.name}
                            loading="lazy"
                            onerror={() => failedImages.add(item.id)}
                          />
                          <span class="bf-proc-img-cap">{itemImg.name}</span>
                        </button>
                      {/if}
                    </div>
                  {/each}
                </div>
              {/if}
            </div>
          {/if}
        {/each}
      </div>
    {/if}
  </div>
{/if}

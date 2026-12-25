<script lang="ts">
  import './turn-process-panel.css';
  import { SvelteSet } from 'svelte/reactivity';
  import { computeMonotonicElapsedMs } from '../../lib/server-clock';
  import { chatStore } from '../../stores/chat.svelte';
  import { mediaPreviewStore } from '../../stores/media_preview.svelte';
  import { prefsStore } from '../../stores/prefs.svelte';
  import { secondClock } from '../../stores/second_clock.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { isCrossDeviceOrAmbiguousOrigin } from '../common/local-media';
  import { parseThoughtParagraphs } from './thought-format';
  import {
    formatToolStepDisplayTitle,
    resolveToolImageTarget,
    type ResolvedToolImage,
  } from './tool-media-path';
  import {
    buildStyleBBlocks,
    formatProcessHeaderLabel,
    resolveActiveStepSummary,
    resolveHeaderIconName,
    type ClassifiedStep,
    type ProcessMsgStatus,
    type TurnTimelineEntry,
    type TurnToolStep,
  } from './turn-process-model';

  interface Props {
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
    status = 'done',
    reasoning = '',
    toolSteps = [],
    timeline,
    phase = '',
    phaseLabel = '',
    hasContent = false,
    keepExpandedWhileStreaming = false,
    startedAt,
    updatedAt,
    elapsedMs,
    projId,
    convId,
    botId,
    workspacePath,
  }: Props = $props();

  let userToggled = $state<boolean | null>(null);
  let autoOpenedDuringStream = $state(false);
  let wasStreaming = false;
  let lastFoldMode = prefsStore.processFoldMode;
  let frozenElapsedMs = $state(0);
  let lastStreamDisplayedMs = 0;
  let lastAnchorMs = 0;
  const openGroups = new SvelteSet<string>();
  const failedImages = new SvelteSet<string>();

  const effectiveWorkspacePath = $derived.by(() => {
    if (workspacePath && workspacePath.trim()) return workspacePath.trim();
    const convProjId = convId ? chatStore.getConversation(convId)?.projId : undefined;
    const proj = convProjId ? workspaceStore.getProject(convProjId) : workspaceStore.activeProject;
    return proj?.workspacePath ?? '';
  });

  const isStreaming = $derived(status === 'streaming');
  const holdOpenForStream = $derived(isStreaming || Boolean(keepExpandedWhileStreaming));
  const blocks = $derived(buildStyleBBlocks(timeline, reasoning, toolSteps));
  const toolCount = $derived(
    blocks.reduce((sum, b) => sum + (b.kind === 'group' ? b.items.length : 0), 0),
  );
  const isPreOutputPhase = $derived(
    isStreaming && !hasContent && blocks.length === 0 && Boolean(phase || phaseLabel),
  );
  const showPanel = $derived(isStreaming || blocks.length > 0 || (elapsedMs ?? 0) >= 1000);
  const defaultExpanded = $derived(
    prefsStore.processFoldMode === 'always_expand'
      ? true
      : prefsStore.processFoldMode === 'always_fold'
        ? false
        : holdOpenForStream
          ? ((!hasContent && isStreaming) || autoOpenedDuringStream)
          : false,
  );
  const expanded = $derived(userToggled !== null ? userToggled : defaultExpanded);
  const displayMs = $derived.by(() => {
    if (!isStreaming) {
      lastStreamDisplayedMs = 0;
      lastAnchorMs = 0;
      return elapsedMs && elapsedMs > 0 ? elapsedMs : frozenElapsedMs;
    }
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
    const mode = prefsStore.processFoldMode;
    if (mode !== lastFoldMode) {
      lastFoldMode = mode;
      userToggled = null;
    }
  });

  $effect(() => {
    if (!holdOpenForStream) {
      autoOpenedDuringStream = false;
    } else if (isStreaming && prefsStore.processFoldMode === 'auto' && !hasContent && (blocks.length > 0 || isPreOutputPhase)) {
      autoOpenedDuringStream = true;
    }
  });

  $effect(() => {
    if (!isStreaming) {
      if (wasStreaming) {
        wasStreaming = false;
        const base = startedAt ?? updatedAt;
        if (elapsedMs && elapsedMs > 0) {
          frozenElapsedMs = elapsedMs;
        } else if (base && base > 0) {
          frozenElapsedMs = Math.max(0, Date.now() - base);
        }
      }
      return;
    }
    wasStreaming = true;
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
      onclick={() => (userToggled = !expanded)}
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
